// Check that the instrumentation runtime writes a profile from a thread with a
// pending cancellation. XNU's cancellable file syscalls can return EINTR
// indefinitely to such a thread. The test publishes a profile from that thread
// at exit, then with an explicit dump before pthread_testcancel. POSIX _exit in
// the second run rules out an ordinary finalizer publishing the profile in
// main's place.
// REQUIRES: system-darwin, bolt-runtime-darwin-arm64
// REQUIRES: host={{(aarch64|arm64)-.*}}
// RUN: xcrun --sdk macosx cc -arch arm64 -mmacosx-version-min=13.0 -O1 -fno-optimize-sibling-calls \
// RUN:   -Wl,-headerpad,0x8000 %s %S/Inputs/instrument-manual-dump-hook.c -o %t.exe
// RUN: %macho_bolt %t.exe -instrument --conservative-instrumentation --instrumentation-file=%t.fdata \
// RUN:   --instrumentation-dump-function=___llvm_profile_write_file -o %t.instr
// RUN: %python %S/Inputs/instrument-verify.py %t.instr
// DEFINE: %{check} = %python %S/Inputs/instrument-exit-stub-check.py
// RUN: rm -f %t.fdata && %{check} run 7 %t.exit.out %t.instr
// RUN: %{check} profile %t.fdata _worker:_tick=1 && mv %t.fdata %t.exit.fdata
// RUN: %{check} run 0 %t.manual.out %t.instr manual
// RUN: %{check} profile %t.fdata _worker:_tick=1

#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

extern int __llvm_profile_write_file(void);
static volatile unsigned Events;

__attribute__((noinline)) void tick(void) { ++Events; }

static void *worker(void *Manual) {
  if (pthread_cancel(pthread_self()))
    _exit(1);
  tick();
  if (!Manual)
    exit(7);
  if (__llvm_profile_write_file() != 0)
    _exit(2);
  pthread_testcancel();
  return NULL;
}

int main(int Argc, char **Argv) {
  pthread_t Thread;
  void *Result = NULL;
  alarm(15);
  if (atexit(tick) ||
      pthread_create(&Thread, NULL, worker, Argc > 1 ? Argv : NULL) ||
      pthread_join(Thread, &Result))
    return 3;
  _exit(Result == PTHREAD_CANCELED ? 0 : 4);
}
