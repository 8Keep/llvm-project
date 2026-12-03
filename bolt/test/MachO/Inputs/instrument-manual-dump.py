"""Drive instrument-manual-dump-daemon.c over pipes and read its profile while
the process is still running.

Every step is a request and a reply, so nothing here depends on timing: the
daemon has returned from the dump function before the file is examined. Only
the reader threads run concurrently with dumps, and they must never see
anything but a complete profile.

  instrument-manual-dump.py <image> <profile> --mode=... --scenario=...

<profile> is the path given to --instrumentation-file. It must be the only
thing in its directory: anything else that appears there is a failure.
"""

import argparse
import json
import os
import re
import select
import shutil
import subprocess
import sys
import threading
import time

ROW = re.compile(rb"([01]) (\S+) ([0-9a-f]+) ([01]) (\S+) ([0-9a-f]+) (\d+) (\d+)")
TIMEOUT = 60


def check(condition, *what):
    if not condition:
        raise AssertionError(" ".join(str(w) for w in what))


def parse(data, where):
    """Every byte belongs to a canonical branch record."""
    check(data, where, "empty profile")
    check(data.endswith(b"\n"), where, "last record is cut:", data[-80:])
    rows = []
    for line in data[:-1].split(b"\n"):
        row = ROW.fullmatch(line)
        check(row, where, "not a branch record:", line)
        rows.append(row.groups())
    return rows


def ticks(rows, where):
    """Weight of the only indirect call site of _work: calls to _tick so far.

    Indirect calls are written after all functions, so a profile cut at a
    record boundary loses this row before any other.
    """
    weights = [
        int(row[7])
        for row in rows
        if row[0] == row[3] == b"1"
        and row[1] == b"_work"
        and row[4] == b"_tick"
        and int(row[5], 16) == 0
    ]
    check(len(weights) == 1, where, "rows from _work to _tick:", weights)
    dead = [row for row in rows if b"_never_called" in (row[1], row[4]) and int(row[7])]
    check(not dead, where, "counts in a function that never runs:", dead)
    return weights[0]


class Gone(Exception):
    pass


class Channel:
    def __init__(self, write_fd, read_fd):
        self.write_fd, self.read_fd, self.pending = write_fd, read_fd, b""

    def line(self):
        deadline = time.monotonic() + TIMEOUT
        while b"\n" not in self.pending:
            left = deadline - time.monotonic()
            check(left > 0, "no reply within", TIMEOUT, "seconds")
            if select.select([self.read_fd], [], [], left)[0]:
                chunk = os.read(self.read_fd, 4096)
                if not chunk:
                    raise Gone()
                self.pending += chunk
        line, self.pending = self.pending.split(b"\n", 1)
        words = line.decode().split()
        return words[0], {k: int(v) for k, v in (w.split("=") for w in words[1:])}

    def send(self, text):
        os.write(self.write_fd, text.encode() + b"\n")

    def ask(self, text):
        self.send(text)
        name, fields = self.line()
        check(name == text.split()[0], "reply to", repr(text), "was", name, fields)
        return fields

    def gone(self):
        """The other end has no process left."""
        try:
            reply = self.line()
        except Gone:
            return
        check(False, "expected end of stream, got", reply)


class Daemon:
    def __init__(self, image, dylib=None):
        child_in_r, child_in_w = os.pipe()
        child_out_r, child_out_w = os.pipe()
        self.process = subprocess.Popen(
            [os.path.abspath(image), "0", "1", "0", str(child_in_r), str(child_out_w)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
            pass_fds=(child_in_r, child_out_w),
            env=dict(os.environ, MANUAL_DUMP_DYLIB=os.path.abspath(dylib))
            if dylib
            else None,
        )
        os.close(child_in_r)
        os.close(child_out_w)
        self.main = Channel(self.process.stdin.fileno(), self.process.stdout.fileno())
        self.child = Channel(child_in_w, child_out_r)
        self.child_fds = (child_in_w, child_out_r)
        self.stderr = b""
        name, self.hello = self.main.line()
        check(name == "hello" and self.hello["pid"] == self.process.pid, self.hello)
        self.pid = self.process.pid
        self.counted = bool(self.hello["counted"])

    def finish(self, command, status, quiet=True):
        """Send the last command; the process must end with this status and,
        unless a failure was provoked, must have written nothing to stderr."""
        self.main.send(f"{command} {status}")
        self.main.gone()
        self.stderr = self.process.stderr.read()
        check(
            self.process.wait(TIMEOUT) == status, "exit status", self.process.returncode
        )
        check(not quiet or self.stderr == b"", "stderr:", self.stderr)

    def kill(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        for stream in (self.process.stdin, self.process.stdout, self.process.stderr):
            stream.close()
        for fd in self.child_fds:
            os.close(fd)


class Reader(threading.Thread):
    """Open and read the published path as fast as possible.

    From the first sample on (the path exists before this starts) the path
    always names a complete profile, whose count never falls below `floor`.
    """

    def __init__(self, path, floor, increasing):
        super().__init__()
        self.path, self.floor, self.increasing = path, floor, increasing
        self.stop = threading.Event()
        self.errors, self.reads, self.inodes, self.values = [], 0, set(), set()

    def run(self):
        last = self.floor
        while not self.stop.is_set():
            self.reads += 1
            try:
                with open(self.path, "rb") as file:
                    data = file.read()
                    after = os.fstat(file.fileno())
                check(
                    after.st_size == len(data),
                    "size changed while open:",
                    len(data),
                    after.st_size,
                )
                count = ticks(parse(data, self.path), self.path)
                check(count >= self.floor, "count", count, "below", self.floor)
                if self.increasing:
                    check(count >= last, "count went back from", last, "to", count)
                last = count
                self.inodes.add(after.st_ino)
                self.values.add(count)
            except (AssertionError, OSError) as error:
                if len(self.errors) < 5:
                    self.errors.append(f"read {self.reads}: {error!r}")

    def finish(self):
        self.stop.set()
        self.join()
        check(not self.errors, "concurrent reader:", self.errors)
        check(self.values, "concurrent reader never ran")
        return {
            "reads": self.reads,
            "versions": len(self.inodes),
            "counts": len(self.values),
            "low": min(self.values),
            "high": max(self.values),
        }


class Run:
    def __init__(self, args):
        self.args = args
        self.directory = os.path.dirname(os.path.abspath(args.profile))
        self.styles = args.styles.split(",")
        self.evidence = {}

    def path(self, pid):
        if self.args.append_pid:
            return f"{os.path.abspath(self.args.profile)}.{pid}.fdata"
        return os.path.abspath(self.args.profile)

    def fresh_directory(self):
        if os.path.isdir(self.directory):
            os.chmod(self.directory, 0o755)
            shutil.rmtree(self.directory)
        os.mkdir(self.directory)

    def listing(self, *pids):
        """Nothing but the profiles of these processes: no temporary file."""
        want = sorted({os.path.basename(self.path(pid)) for pid in pids})
        have = sorted(os.listdir(self.directory))
        check(have == want, "profile directory holds", have, "expected", want)

    def read(self, pid):
        path = self.path(pid)
        check(
            os.path.isfile(path),
            "no profile at",
            path,
            "directory holds",
            os.listdir(self.directory),
        )
        with open(path, "rb") as file:
            data = file.read()
        return data, ticks(parse(data, path), path)

    def dump(self, channel, style, pid, count, effects=0):
        """A completed snapshot: 0, no trace of the original body, and a
        published profile with exactly `count` calls."""
        reply = channel.ask(f"dump {style}")
        check(reply["result"] == 0, style, "returned", reply["result"])
        check(reply["effects"] == effects, style, "ran the original body:", reply)
        check(reply["pid"] == pid, reply)
        data, have = self.read(pid)
        check(have == count, style, "snapshot holds", have, "expected", count)
        return data

    def rejected(self, channel, style, effects=0):
        reply = channel.ask(f"dump {style}")
        check(
            reply["result"] == self.args.failure_result,
            "a failed snapshot returned",
            reply["result"],
        )
        check(
            reply["effects"] == effects,
            "a failed snapshot ran the original body:",
            reply,
        )

    def final(self, daemon, count, pending):
        """End the process with `pending` calls made after the last snapshot.
        Return the count found afterwards."""
        command = self.args.final
        daemon.finish(command, 37)
        at_exit = (
            self.args.exit_dump if command != "_exit" else self.args.posix_exit_dump
        )
        _, have = self.read(daemon.pid)
        allowed = {
            "yes": [count + pending],
            "no": [count],
            "any": [count, count + pending],
        }[at_exit]
        check(
            have in allowed,
            "after",
            command,
            "the profile holds",
            have,
            "expected",
            allowed,
        )
        return have

    # -- scenarios ----------------------------------------------------------

    def original(self, daemon):
        """Not opted in: every caller gets the original -1 and its side
        effect, and no profile exists while the process runs."""
        effects = 0
        for style in self.styles:
            daemon.main.ask("work 2")
            reply = daemon.main.ask(f"dump {style}")
            check(reply["result"] == -1, style, "returned", reply["result"])
            effects += daemon.counted
            check(reply["effects"] == effects, style, reply)
        reply = daemon.main.ask("threads 2 3 1")
        effects += 6 * daemon.counted
        check(
            (
                reply["started"],
                reply["zero"],
                reply["other"],
                reply["first"],
                reply["effects"],
            )
            == (2, 0, 6, -1, effects),
            reply,
        )
        self.listing()
        total = 2 * len(self.styles) + 6
        child = None
        if self.args.fork:
            # A child that keeps running is not a second profile by default.
            child = daemon.main.ask("fork")["child"]
            name, hello = daemon.child.line()
            check(name == "hello" and hello["pid"] == child != daemon.pid, hello)
            daemon.child.ask("work 4")
            reply = daemon.child.ask(f"dump {self.styles[0]}")
            check(reply["result"] == -1 and reply["pid"] == child, reply)
            daemon.child.send("exit 5")
            daemon.child.gone()
            check(daemon.main.ask("wait") == {"child": child, "status": 5 << 8})
            self.listing()
        daemon.main.ask("work 5")
        total += 5
        command = self.args.final
        daemon.finish(command, 37)
        written = self.args.mode == "disabled" and (
            command != "_exit" or self.args.posix_exit_dump == "yes"
        )
        if written:
            self.listing(daemon.pid)
            _, have = self.read(daemon.pid)
            check(have == total, "exit profile holds", have, "expected", total)
        else:
            self.listing()
        self.evidence.update(calls=total, effects=effects, child=child, written=written)

    def snapshots(self, daemon):
        main, pid, styles = daemon.main, daemon.pid, self.styles
        self.listing()
        main.ask("work 3")
        first = self.dump(main, styles[0], pid, 3)
        old = os.open(self.path(pid), os.O_RDONLY)
        before = os.fstat(old)
        main.ask("work 4")
        second = self.dump(main, styles[1 % len(styles)], pid, 7)
        # A reader that opened the first snapshot still has all of it.
        after = os.fstat(old)
        check(
            os.pread(old, len(first) + 4096, 0) == first
            and after.st_size == len(first),
            "the open first snapshot changed",
        )
        check(
            after.st_ino == before.st_ino != os.stat(self.path(pid)).st_ino
            and after.st_nlink == 0,
            "the second snapshot was not published as a new file",
        )
        os.close(old)
        self.listing(pid)
        count = 7
        for style in styles:
            main.ask("work 1")
            count += 1
            self.dump(main, style, pid, count)
        # Nothing ran in between: the same counts again.
        self.dump(main, styles[0], pid, count)
        self.listing(pid)

        reader = Reader(self.path(pid), count, increasing=True)
        reader.start()
        threads, rounds, work = self.args.threads, self.args.rounds, 3
        reply = main.ask(f"threads {threads} {rounds} {work}")
        seen = reader.finish()
        check(
            (reply["started"], reply["zero"], reply["other"], reply["effects"])
            == (threads, threads * rounds, 0, 0),
            "threads:",
            reply,
        )
        count += threads * rounds * work
        check(seen["high"] <= count, seen)
        self.dump(main, styles[-1], pid, count)
        self.listing(pid)

        main.ask("work 5")
        have = self.final(daemon, count, 5)
        self.listing(pid)
        self.evidence.update(
            first=3,
            second=7,
            before_threads=count - threads * rounds * work,
            after_threads=count,
            after_exit=have,
            reader=seen,
            bytes=[len(first), len(second)],
        )

    def idle(self, daemon):
        """Opted in, but the function is never called: one profile, at the end."""
        daemon.main.ask("work 9")
        daemon.main.ask("threads 2 0 0")
        self.listing()
        command = self.args.final
        daemon.finish(command, 37)
        if command == "_exit" and self.args.posix_exit_dump == "no":
            self.listing()
        else:
            self.listing(daemon.pid)
            check(self.read(daemon.pid)[1] == 9)
        self.evidence.update(calls=9)

    def fork(self, daemon):
        main, child, pid = daemon.main, daemon.child, daemon.pid
        shared = not self.args.append_pid
        main.ask("work 3")
        parent_file = self.dump(main, self.styles[0], pid, 3)
        parent_inode = os.stat(self.path(pid)).st_ino
        cpid = main.ask("fork")["child"]
        name, hello = child.line()
        check(
            name == "hello"
            and hello["pid"] == cpid != pid
            and hello["generation"] == 0,
            hello,
        )
        self.listing(pid)

        # The child starts from the counts it inherited.
        child.ask("work 4")
        child_file = self.dump(child, self.styles[0], cpid, 7)
        self.listing(pid, cpid)
        if not shared:
            check(
                self.read(pid)[0] == parent_file
                and os.stat(self.path(pid)).st_ino == parent_inode,
                "the child's snapshot touched the parent's profile",
            )
        main.ask("work 10")
        self.dump(main, self.styles[-1], pid, 13)
        if not shared:
            check(
                self.read(cpid)[0] == child_file,
                "the parent's snapshot touched the child's profile",
            )
        child.ask("work 1")
        self.dump(child, self.styles[-1], cpid, 8)
        check(main.ask("status")["pid"] == pid and child.ask("status")["pid"] == cpid)

        # Both processes dump from two threads each at the same time.
        readers = [Reader(self.path(pid), 3, increasing=not shared)]
        if not shared:
            readers.append(Reader(self.path(cpid), 8, increasing=True))
        for reader in readers:
            reader.start()
        main.send("threads 2 10 1")
        child.send("threads 2 10 1")
        replies = [main.line()[1], child.line()[1]]
        seen = [reader.finish() for reader in readers]
        for reply in replies:
            check(
                (reply["started"], reply["zero"], reply["other"], reply["effects"])
                == (2, 20, 0, 0),
                reply,
            )
        self.dump(main, self.styles[0], pid, 33)
        self.dump(child, self.styles[0], cpid, 28)
        self.listing(pid, cpid)

        # The child leaves through C exit with calls it has not dumped.
        child.ask("work 6")
        child.send("exit 6")
        child.gone()
        check(main.ask("wait") == {"child": cpid, "status": 6 << 8})
        _, child_final = self.read(cpid)
        allowed = {"yes": [34], "no": [28], "any": [28, 34]}[self.args.child_exit_dump]
        check(
            child_final in allowed,
            "after the child's exit its profile holds",
            child_final,
            allowed,
        )
        self.dump(main, self.styles[0], pid, 33)
        main.ask("work 5")
        have = self.final(daemon, 33, 5)
        self.listing(pid, cpid)
        self.evidence.update(
            parent=pid,
            child=cpid,
            shared=shared,
            child_final=child_final,
            parent_final=have,
            readers=seen,
        )

    def exec(self, daemon):
        """A forked child that runs the program again is a new profile under
        the same process id."""
        main, child, pid = daemon.main, daemon.child, daemon.pid
        main.ask("work 3")
        self.dump(main, self.styles[0], pid, 3)
        cpid = main.ask("fork")["child"]
        child.line()
        child.ask("work 4")
        self.dump(child, self.styles[0], cpid, 7)
        child.send("exec")
        name, hello = child.line()
        check(
            name == "hello"
            and hello
            == {
                "pid": cpid,
                "generation": 1,
                "effects": 0,
                "counted": int(daemon.counted),
            },
            hello,
        )
        child.ask("work 2")
        self.dump(child, self.styles[0], cpid, 2)
        child.send("_exit 0")
        child.gone()
        check(main.ask("wait") == {"child": cpid, "status": 0})
        self.dump(main, self.styles[0], pid, 3)
        self.listing(pid, cpid)
        daemon.finish("_exit", 37)
        self.evidence.update(parent=pid, child=cpid)

    def failure(self, daemon):
        """A snapshot that cannot be written reports it, leaves the published
        profile exactly as it was and leaves nothing behind."""
        main, pid, style = daemon.main, daemon.pid, self.styles[0]
        path = self.path(pid)
        main.ask("work 3")
        kept = self.dump(main, style, pid, 3)
        inode = os.stat(path).st_ino

        def unchanged(why):
            check(
                self.read(pid)[0] == kept and os.stat(path).st_ino == inode,
                why,
                "changed the profile",
            )
            self.listing(pid)

        # 1. Nothing can be created in the directory.
        os.chmod(self.directory, 0o555)
        try:
            main.ask("work 4")
            self.rejected(main, style)
            unchanged("a read-only directory")
        finally:
            os.chmod(self.directory, 0o755)
        kept = self.dump(main, style, pid, 7)
        inode = os.stat(path).st_ino

        # 2. The file can be created, but not written to the end.
        check(len(kept) > 64, "profile too small for the size limit:", len(kept))
        check(main.ask("filesize 64") == {"failed": 0})
        main.ask("work 1")
        self.rejected(main, style)
        unchanged("a failed write")
        check(main.ask("filesize 0") == {"failed": 0})
        kept = self.dump(main, style, pid, 8)

        # 3. The published name cannot be replaced: it is a directory in use.
        os.unlink(path)
        os.mkdir(path)
        with open(os.path.join(path, "keep"), "w") as file:
            file.write("x")
        self.rejected(main, style)
        check(os.listdir(path) == ["keep"], "the blocking directory changed")
        self.listing(pid)
        shutil.rmtree(path)

        # 4. The profile was deleted by someone else: it comes back.
        self.dump(main, style, pid, 8)
        os.unlink(path)
        self.dump(main, style, pid, 8)
        self.listing(pid)
        daemon.finish("_exit", 37, quiet=False)
        check(self.read(pid)[1] == 8)
        self.evidence.update(
            rejected=["read-only directory", "file size limit", "name is a directory"]
        )

    def run(self, scenario):
        self.fresh_directory()
        daemon = Daemon(self.args.image, self.args.dylib)
        self.evidence = {
            "scenario": scenario,
            "image": os.path.basename(self.args.image),
            "mode": self.args.mode,
            "append_pid": self.args.append_pid,
            "final": self.args.final,
            "styles": self.styles,
        }
        try:
            getattr(self, scenario)(daemon)
            self.evidence["result"] = "pass"
        except (AssertionError, Gone, OSError) as error:
            self.evidence["result"] = f"FAIL: {error!r}"
        finally:
            daemon.kill()
            if daemon.stderr:
                self.evidence["stderr"] = daemon.stderr.decode(errors="replace")[:400]
        return self.evidence


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("image")
    parser.add_argument("profile")
    parser.add_argument(
        "--mode", choices=["native", "disabled", "enabled"], required=True
    )
    parser.add_argument(
        "--scenario", default=None, help="comma-separated; default depends on the mode"
    )
    parser.add_argument("--styles", default="direct,tail,pointer,address,skipped")
    parser.add_argument("--append-pid", action="store_true")
    parser.add_argument(
        "--fork", action="store_true", help="original: also fork a child"
    )
    parser.add_argument("--final", choices=["exit", "_exit", "return"], default="exit")
    parser.add_argument(
        "--exit-dump",
        choices=["yes", "no", "any"],
        default="yes",
        help="a profile is written when the process leaves through exit or main",
    )
    parser.add_argument("--posix-exit-dump", choices=["yes", "no", "any"], default="no")
    parser.add_argument(
        "--child-exit-dump", choices=["yes", "no", "any"], default="yes"
    )
    parser.add_argument("--failure-result", type=int, default=1)
    parser.add_argument("--dylib", help="library for the style 'dylib'")
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--rounds", type=int, default=25)
    parser.add_argument("--evidence", help="append one JSON line per scenario")
    args = parser.parse_args()

    scenarios = args.scenario or (
        "snapshots,fork" if args.mode == "enabled" else "original"
    )
    failed = False
    for scenario in scenarios.split(","):
        check(
            (scenario == "original") == (args.mode != "enabled"),
            scenario,
            "does not fit",
            args.mode,
        )
        evidence = Run(args).run(scenario)
        line = json.dumps(evidence, sort_keys=True)
        print(line)
        if args.evidence:
            with open(args.evidence, "a") as file:
                file.write(line + "\n")
        failed |= evidence["result"] != "pass"
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
