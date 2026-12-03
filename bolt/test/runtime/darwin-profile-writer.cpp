// The profile writer of the arm64 Darwin runtime, built for the host and run
// on a scripted kernel: where the profile goes, the temporary file and its
// rename, what a failure leaves, and what a thread does that finds another
// one writing. The kernel is a model: it checks the numbers, flags and
// arguments of the system calls, not what Darwin does with them.

// RUN: %clangxx %cxxflags -std=c++17 -ffreestanding -fno-builtin \
// RUN:   -fno-exceptions -fno-rtti -DRUNTIME -I %S/../../runtime -c %s \
// RUN:   -o %t.rt.o
// RUN: %clangxx %cxxflags -std=c++17 -c %s -o %t.o
// RUN: %clangxx %cxxflags %t.rt.o %t.o -o %t.exe
// RUN: %t.exe | FileCheck %s
// CHECK: PASS

#ifdef RUNTIME

// The runtime itself. Its header takes the integer types of the host, the
// trap and the nonlocal exit of the writer from this file.
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>

#define BOLT_RT_DARWIN_ELF
#define BOLT_DARWIN_SYSCALL_TEST

static jmp_buf Recovery;
#define saveDumpContext(Point) setjmp(Recovery)

#include "darwin/instr.cpp"

[[noreturn]] void abortDump(DarwinRecoveryPoint *) { longjmp(Recovery, 1); }

#else

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

// The data that BOLT defines for the runtime: the options, the counters and the
// tables of one function, main, with two blocks and a counter on the edge
// between them. The table of the functions that can be entered from code
// without counters has main, at address 0x10.
struct __attribute__((packed)) InstrumentationTables {
  uint32_t IndirectCallsSize, IndirectTargetsSize;
  struct {
    uint32_t Name, Offset;
    uint64_t Address;
  } IndirectTarget;
  uint32_t FunctionsSize;
  uint32_t NumLeafNodes, NumEdges;
  struct {
    uint32_t FromName, FromOffset, FromNode, ToName, ToOffset, ToNode, Counter;
  } Edge;
  uint32_t NumCalls, NumEntryNodes;
  struct {
    uint64_t Node, Address;
  } Entry;
  char Names[5];
};
extern "C" {
uint64_t __bolt_instr_locations[1] = {7};
uint32_t __bolt_num_counters = 1;
uint32_t __bolt_instr_num_funcs = 1;
uint32_t __bolt_instr_num_ind_calls, __bolt_instr_num_ind_targets = 1;
uint32_t __bolt_instr_max_size = 1 << 20;
uint32_t __bolt_instr_sleep_time;
bool __bolt_instr_no_counters_clear, __bolt_instr_wait_forks;
bool __bolt_instr_use_pid, __bolt_instr_conservative;
char __bolt_instr_filename[64] = "dir/prof";
char __bolt_instr_binpath[64];
extern const InstrumentationTables __bolt_instr_tables = {
    0,                     // no descriptions of indirect calls
    16,                    // the size of the table of targets:
    {0, 0, 0x10},          // main+0, at address 0x10
    60,                    // the size of the description of main
    0,                     // no leaf node
    1,                     // one edge:
    {0, 0, 0, 0, 4, 1, 0}, // main+0, node 0, to main+4, node 1; counter 0
    0,                     // no call
    1,                     // one entry:
    {0, 0x10},             // node 0, at address 0x10
    "main"};
void __bolt_instr_setup();
void __bolt_instr_fini();
}

enum : uint64_t {
  SysGetPID = 20,
  SysMunmap = 73,
  SysMmap = 197,
  SysThreadSelfID = 372,
  SysWriteNoCancel = 397,
  SysOpenNoCancel = 398,
  SysCloseNoCancel = 399,
  SysOpenAtNoCancel = 464,
  SysRenameAt = 465,
  SysUnlinkAt = 472,
  SysUlockWait = 515,
  SysUlockWake = 516,
  NumSyscalls = 600
};
// The error numbers of Darwin's <sys/errno.h>.
constexpr int64_t DarwinEINTR = 4, DarwinEIO = 5, DarwinEACCES = 13;
constexpr int64_t DarwinEEXIST = 17, DarwinEINVAL = 22, DarwinEFBIG = 27;
constexpr int64_t DarwinETIMEDOUT = 60;
constexpr int DirFD = 40, TempFD = 41;

// The case that runs, and what its kernel does.
static std::string Case;
static uint64_t PID = 83, TID = 219;
static unsigned Calls[NumSyscalls];
static std::string Directory, Temp, Data, Messages;
static std::string Profile = "the profile of an earlier run";
static std::string ProfileName;
static unsigned NumMapped;
static bool Reentered;

static int Failures;
#define CHECK(Cond)                                                            \
  do {                                                                         \
    if (!(Cond)) {                                                             \
      printf("%s:%d: %s: FAILED: %s\n", __FILE__, __LINE__, Case.c_str(),      \
             #Cond);                                                           \
      ++Failures;                                                              \
    }                                                                          \
  } while (0)

static bool is(const char *Name) { return Case == Name; }
static const char *str(uint64_t Address) {
  return reinterpret_cast<const char *>(Address);
}

int64_t darwinSyscall(uint64_t Number, uint64_t A0, uint64_t A1, uint64_t A2,
                      uint64_t A3, uint64_t A4, uint64_t A5) {
  CHECK(Number < NumSyscalls);
  const unsigned Nth = ++Calls[Number];
  switch (Number) {
  case SysGetPID:
    return PID;
  case SysThreadSelfID:
    return TID;
  case SysOpenNoCancel:
    // O_RDONLY | O_DIRECTORY | O_CLOEXEC of <sys/fcntl.h>.
    CHECK(A1 == 0x1100000);
    Directory = str(A0);
    return DirFD;
  case SysOpenAtNoCancel:
    // O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, and a file for its owner.
    CHECK(A0 == DirFD && A2 == 0x1000a01 && A3 == 0600);
    if (is("temporary-names-taken") && Nth <= 2)
      return -DarwinEEXIST;
    CHECK(Temp != str(A1));
    Temp = str(A1);
    return TempFD;
  case SysWriteNoCancel:
    if (A0 == 2) {
      Messages.append(str(A1), A2);
      return A2;
    }
    CHECK(A0 == TempFD);
    // Another request arrives while this one writes: from a second thread,
    // or from a signal handler on the same thread.
    if ((is("other-thread") || is("other-thread-interrupted") ||
         is("wait-fails") || is("same-thread")) &&
        !Reentered) {
      Reentered = true;
      if (!is("same-thread"))
        ++TID;
      __bolt_instr_fini();
      TID = 219;
    }
    if (is("write-fails") || is("removal-fails"))
      return -DarwinEFBIG;
    Data.append(str(A1), A2);
    return A2;
  case SysCloseNoCancel:
    CHECK(A0 == DirFD || A0 == TempFD);
    return A0 == TempFD && is("close-fails") ? -DarwinEIO : 0;
  case SysRenameAt:
    // The temporary file gets the name of the profile, in one directory.
    CHECK(A0 == DirFD && A2 == DirFD && Temp == str(A1));
    if (is("rename-fails"))
      return -DarwinEACCES;
    ProfileName = str(A3);
    Profile = Data;
    return 0;
  case SysUnlinkAt:
    CHECK(A0 == DirFD && Temp == str(A1) && A2 == 0);
    return is("removal-fails") ? -DarwinEACCES : 0;
  case SysMmap:
    // PROT_READ | PROT_WRITE and MAP_PRIVATE | MAP_ANON of <sys/mman.h>.
    CHECK(A0 == 0 && A2 == 3 && A3 == 0x1002 && A4 == ~uint64_t(0) && !A5);
    ++NumMapped;
    return reinterpret_cast<int64_t>(calloc(1, A1));
  case SysMunmap:
    --NumMapped;
    free(reinterpret_cast<void *>(A0));
    return 0;
  case SysUlockWait:
    // UL_COMPARE_AND_WAIT64 on the claim of the thread that writes, for at
    // most 250 ms.
    CHECK(A0 == 5 && A2 == 219 && A3 == 250000);
    CHECK(*reinterpret_cast<uint64_t *>(A1) == 219);
    if (is("wait-fails"))
      return -DarwinEINVAL;
    // A signal ends a wait early. It does not use up a timeout.
    if (is("other-thread-interrupted") && Nth <= 100)
      return -DarwinEINTR;
    return -DarwinETIMEDOUT;
  case SysUlockWake:
    // UL_COMPARE_AND_WAIT64 | ULF_WAKE_ALL.
    CHECK(A0 == 0x105);
    return 0;
  default:
    CHECK(!"a system call that the writer does not make");
    return -DarwinEINVAL;
  }
}

static const char *const Cases[] = {"publishes",
                                    "name-with-pid",
                                    "name-without-directory",
                                    "temporary-names-taken",
                                    "write-fails",
                                    "close-fails",
                                    "rename-fails",
                                    "removal-fails",
                                    "unsupported-option",
                                    "fork-child",
                                    "other-thread",
                                    "other-thread-interrupted",
                                    "wait-fails",
                                    "same-thread"};

static int run() {
  const std::string Earlier = Profile;
  const char *const NotPublished =
      "BOLT: could not publish instrumentation profile\n";
  __bolt_instr_use_pid = is("name-with-pid");
  if (is("name-without-directory"))
    strcpy(__bolt_instr_filename, "prof");
  __bolt_instr_sleep_time = is("unsupported-option");

  __bolt_instr_setup();
  // A second call has no effect.
  __bolt_instr_setup();
  CHECK(Calls[SysGetPID] == !is("unsupported-option"));
  if (is("fork-child"))
    ++PID;
  __bolt_instr_fini();

  CHECK(!NumMapped && Calls[SysMmap] == Calls[SysMunmap]);
  if (is("unsupported-option") || is("fork-child")) {
    // The runtime writes nothing and creates nothing.
    CHECK(Messages == (is("fork-child")
                           ? ""
                           : "BOLT: Darwin supports in-memory tables and "
                             "exit-time profiling only\n"));
    CHECK(!Calls[SysOpenNoCancel] && !Calls[SysMmap] && Profile == Earlier);
    return Failures;
  }

  // The directory is opened once and closed, the temporary file as well.
  // A name without a directory is a file of the current directory.
  CHECK(Directory == (is("name-without-directory") ? "." : "dir"));
  CHECK(Calls[SysOpenNoCancel] == 1);
  CHECK(Calls[SysCloseNoCancel] == 2);
  CHECK(Temp.rfind(".bolt-fdata-53+", 0) == 0);
  CHECK(Calls[SysOpenAtNoCancel] == (is("temporary-names-taken") ? 3 : 1));
  CHECK(Calls[SysUlockWake] == 1);

  if (is("write-fails") || is("close-fails") || is("rename-fails") ||
      is("removal-fails")) {
    // The name keeps the earlier profile, and the temporary file is removed.
    CHECK(Profile == Earlier && Calls[SysUnlinkAt] == 1);
    CHECK(Calls[SysRenameAt] == is("rename-fails"));
    CHECK(Messages ==
          std::string(is("removal-fails")
                          ? "BOLT: could not remove temporary profile\n"
                          : "") +
              NotPublished);
  } else {
    CHECK(Calls[SysRenameAt] == 1 && !Calls[SysUnlinkAt]);
    CHECK(ProfileName == (is("name-with-pid") ? "prof.83.fdata" : "prof"));
    // No call with a counter enters main: the seven executions of its entry
    // are entries from unknown callers.
    CHECK(Profile == "1 main 0 1 main 4 0 7\n"
                     "0 [unknown] 0 1 main 0 0 7\n");
  }

  // A thread that finds another one writing waits for it: for twenty waits
  // that run out, however many a signal ends, and not at all for a claim of
  // its own. The profile is the writer's either way.
  if (is("other-thread"))
    CHECK(Calls[SysUlockWait] == 20);
  else if (is("other-thread-interrupted"))
    CHECK(Calls[SysUlockWait] == 120);
  else if (is("wait-fails"))
    CHECK(Calls[SysUlockWait] == 1);
  else
    CHECK(!Calls[SysUlockWait]);
  if (is("other-thread") || is("other-thread-interrupted"))
    CHECK(Messages == "BOLT: timed out waiting for another profile writer\n");
  else if (is("wait-fails"))
    CHECK(Messages == "BOLT: failed to wait for another profile writer\n");
  else if (Profile != Earlier)
    CHECK(Messages.empty());

  // The profile is written once: a later request does nothing.
  const unsigned Opened = Calls[SysOpenNoCancel];
  __bolt_instr_fini();
  CHECK(Calls[SysOpenNoCancel] == Opened && !NumMapped);
  return Failures;
}

int main() {
  // The runtime keeps its state: every case gets a process of its own.
  bool Failed = false;
  for (const char *Name : Cases) {
    fflush(stdout);
    const pid_t Child = fork();
    if (!Child) {
      Case = Name;
      const int Result = run();
      fflush(stdout);
      _exit(Result != 0);
    }
    int Status = 0;
    if (Child < 0 || waitpid(Child, &Status, 0) != Child || Status) {
      printf("FAILED: %s\n", Name);
      Failed = true;
    }
  }
  if (!Failed)
    puts("PASS");
  return Failed;
}

#endif
