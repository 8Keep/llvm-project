// REQUIRES: native, system-linux || system-darwin

// Check the system calls of the Darwin runtime
// (bolt/runtime/sys_darwin_aarch64.h) on any host. The expected Darwin arm64
// syscall numbers come from the macOS 27.0 SDK's <sys/syscall.h>. A scripted
// kernel checks the numbers and per-request EINTR retry bounds; it does not
// issue Darwin syscalls or emulate pthread_cancel.
// MachO/instrument-pthread-cancel.c tests pending cancellation on a Mac.

// RUN: %clangxx %cxxflags -std=c++17 -I %S/../../runtime %s -o %t.exe
// RUN: %t.exe | FileCheck %s
// CHECK: PASS

#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The Darwin values of bolt/runtime/common.h.
#define O_WRONLY 1
#define O_CREAT 0x200
#define O_CLOEXEC 0x1000000
#define MAP_FAILED ((void *)-1)

enum : uint64_t {
  SysWrite = 4,
  SysOpen = 5,
  SysClose = 6,
  SysMunmap = 73,
  SysMmap = 197,
  SysWriteNoCancel = 397,
  SysOpenNoCancel = 398,
  SysCloseNoCancel = 399,
  SysOpenAt = 463,
  SysOpenAtNoCancel = 464,
  SysRenameAt = 465,
  SysUnlinkAt = 472,
  NumSyscalls = 600
};
constexpr int64_t EINTR = 4, EFBIG = 27;

// Each call takes the next scripted result, then Forever.
static int64_t Script[512];
static unsigned ScriptSize, ScriptNext;
static int64_t Forever;
static unsigned Calls[NumSyscalls];
static unsigned TotalCalls;
static unsigned CancellableCalls; // never reset
static uint64_t LastArgs[6];
static char Written[1024];
static size_t WrittenSize;
static jmp_buf Recovery;

static void reset(int64_t Rest) {
  ScriptSize = ScriptNext = TotalCalls = 0;
  Forever = Rest;
  WrittenSize = 0;
  memset(Calls, 0, sizeof(Calls));
}

static void then(int64_t Result, unsigned Times = 1) {
  while (Times--)
    Script[ScriptSize++] = Result;
}

static int Failures;
#define CHECK(Cond)                                                            \
  do {                                                                         \
    if (!(Cond)) {                                                             \
      printf("%s:%d: FAILED: %s\n", __FILE__, __LINE__, #Cond);                \
      ++Failures;                                                              \
    }                                                                          \
  } while (0)

#define BOLT_DARWIN_SYSCALL_TEST
int64_t darwinSyscall(uint64_t Number, uint64_t A0, uint64_t A1, uint64_t A2,
                      uint64_t A3, uint64_t A4, uint64_t A5);
#include "sys_darwin_aarch64.h"

int64_t darwinSyscall(uint64_t Number, uint64_t A0, uint64_t A1, uint64_t A2,
                      uint64_t A3, uint64_t A4, uint64_t A5) {
  // Fail instead of hanging the test if a retry has no bound.
  if (++TotalCalls > 100 * (DarwinMaxInterrupts + 1)) {
    printf("FAILED: unbounded retry of system call %llu\n",
           static_cast<unsigned long long>(Number));
    exit(1);
  }
  if (Number < NumSyscalls)
    ++Calls[Number];
  if (Number == SysWrite || Number == SysOpen || Number == SysClose ||
      Number == SysOpenAt)
    ++CancellableCalls;
  LastArgs[0] = A0, LastArgs[1] = A1, LastArgs[2] = A2;
  LastArgs[3] = A3, LastArgs[4] = A4, LastArgs[5] = A5;
  int64_t Result = ScriptNext < ScriptSize ? Script[ScriptNext++] : Forever;
  if (Number == SysWriteNoCancel && Result > 0 &&
      static_cast<uint64_t>(Result) <= A2 &&
      WrittenSize + Result <= sizeof(Written)) {
    memcpy(Written + WrittenSize, reinterpret_cast<const void *>(A1), Result);
    WrittenSize += Result;
  }
  return Result;
}

[[noreturn]] void abortDump(DarwinRecoveryPoint *) { longjmp(Recovery, 1); }

// One first attempt and the whole budget.
constexpr unsigned MaxAttempts = DarwinMaxInterrupts + 1;

static void testWrite() {
  const char Data[] = "0123456789abcdef";
  const size_t Size = sizeof(Data) - 1;

  // A pending cancel: EINTR for as long as the runtime retries.
  reset(-EINTR);
  CHECK(!darwinWriteAll(3, Data, Size));
  CHECK(Calls[SysWriteNoCancel] == MaxAttempts);
  CHECK(TotalCalls == MaxAttempts);

  // Interruptions within the budget, then short writes.
  reset(-EINTR);
  then(-EINTR, DarwinMaxInterrupts - 1);
  then(1);
  then(-EINTR);
  then(5);
  then(Size - 6);
  CHECK(darwinWriteAll(3, Data, Size));
  CHECK(WrittenSize == Size && !memcmp(Written, Data, Size));
  CHECK(TotalCalls == DarwinMaxInterrupts + 3);
  CHECK(LastArgs[0] == 3 && LastArgs[2] == Size - 6);

  // Progress does not renew the budget: one byte per interruption.
  char Long[2 * MaxAttempts];
  memset(Long, 'x', sizeof(Long));
  reset(1);
  for (unsigned I = 0; I != MaxAttempts; ++I) {
    then(-EINTR);
    then(1);
  }
  CHECK(!darwinWriteAll(3, Long, sizeof(Long)));
  CHECK(WrittenSize == DarwinMaxInterrupts);
  CHECK(TotalCalls == 2 * DarwinMaxInterrupts + 1);

  // Any other error, end of medium and a count the kernel cannot return end
  // the request at once.
  reset(-EINTR);
  then(4);
  then(-EFBIG);
  CHECK(!darwinWriteAll(3, Data, Size));
  CHECK(TotalCalls == 2);
  reset(0);
  CHECK(!darwinWriteAll(3, Data, Size));
  CHECK(TotalCalls == 1);
  reset(Size + 1);
  CHECK(!darwinWriteAll(3, Data, Size));
  CHECK(TotalCalls == 1);

  // Nothing to write is no call.
  reset(-EINTR);
  CHECK(darwinWriteAll(3, Data, 0));
  CHECK(TotalCalls == 0);

  // The profile writer leaves through its recovery point.
  reset(Size);
  volatile int Recovered = 0;
  if (!setjmp(Recovery))
    __write(3, Data, Size);
  else
    Recovered = 1;
  CHECK(!Recovered && WrittenSize == Size);
  reset(-EINTR);
  if (!setjmp(Recovery))
    __write(3, Data, Size);
  else
    Recovered = 1;
  CHECK(Recovered && TotalCalls == MaxAttempts);
}

static void testOpenAndClose() {
  reset(-EINTR);
  CHECK(__open("dir", O_CLOEXEC, 0) == -EINTR);
  CHECK(Calls[SysOpenNoCancel] == MaxAttempts && TotalCalls == MaxAttempts);

  reset(-EINTR);
  then(-EINTR, DarwinMaxInterrupts);
  then(7);
  CHECK(__open("dir", O_CLOEXEC, 0) == 7);
  CHECK(TotalCalls == MaxAttempts);
  CHECK(LastArgs[1] == O_CLOEXEC);

  reset(-EINTR);
  then(-13);
  CHECK(__open("dir", O_CLOEXEC, 0) == -13);
  CHECK(TotalCalls == 1);

  // The directory of the profile: O_DIRECTORY | O_CLOEXEC of <sys/fcntl.h>.
  reset(7);
  CHECK(__open("dir", O_RDONLY | DarwinODirectory | O_CLOEXEC, 0) == 7);
  CHECK(LastArgs[1] == 0x1100000);

  // The kernel has released the descriptor: one call whatever the result.
  reset(-EINTR);
  CHECK(__close(7) == -EINTR);
  CHECK(Calls[SysCloseNoCancel] == 1 && TotalCalls == 1);
  reset(0);
  CHECK(__close(7) == 0);
  CHECK(TotalCalls == 1 && LastArgs[0] == 7);
}

static void testCreateAndUnlink() {
  // An interrupted create removes nothing: only openat calls.
  reset(-EINTR);
  CHECK(darwinCreateAt(5, "temp") == -EINTR);
  CHECK(Calls[SysOpenAtNoCancel] == MaxAttempts && TotalCalls == MaxAttempts);

  reset(-EINTR);
  then(-EINTR, 2);
  then(9);
  CHECK(darwinCreateAt(5, "temp") == 9);
  CHECK(TotalCalls == 3);
  // O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC and mode 0600 of <sys/fcntl.h>.
  CHECK(LastArgs[0] == 5 && LastArgs[2] == 0x1000a01 && LastArgs[3] == 0600);

  reset(-EINTR);
  then(-DarwinEEXIST);
  CHECK(darwinCreateAt(5, "temp") == -DarwinEEXIST);
  CHECK(TotalCalls == 1);

  reset(-EINTR);
  CHECK(darwinUnlinkAt(5, "temp") == -EINTR);
  CHECK(Calls[SysUnlinkAt] == MaxAttempts && TotalCalls == MaxAttempts);
  reset(-EINTR);
  then(-EINTR);
  then(0);
  CHECK(darwinUnlinkAt(5, "temp") == 0);
  CHECK(TotalCalls == 2);
}

static void testRename() {
  // renameat(fromfd, from, tofd, to): the name that exists comes first, and
  // both names are in one directory.
  const char Old[] = "temp", New[] = "profile";
  reset(0);
  CHECK(darwinRenameAt(5, Old, New) == 0);
  CHECK(Calls[SysRenameAt] == 1 && TotalCalls == 1);
  CHECK(LastArgs[0] == 5 && LastArgs[2] == 5);
  CHECK(LastArgs[1] == reinterpret_cast<uint64_t>(Old));
  CHECK(LastArgs[3] == reinterpret_cast<uint64_t>(New));

  // Not retried: the kernel may have renamed the file.
  reset(-EINTR);
  CHECK(darwinRenameAt(5, Old, New) == -EINTR);
  CHECK(TotalCalls == 1);
}

static void testMap() {
  // PROT_READ | PROT_WRITE and MAP_PRIVATE | MAP_ANON of <sys/mman.h>.
  constexpr int Prot = PROT_READ | PROT_WRITE;
  constexpr int Flags = MAP_PRIVATE | MAP_ANONYMOUS;
  reset(0x7000);
  CHECK(__mmap(0, 0x4000, Prot, Flags, -1, 0) ==
        reinterpret_cast<void *>(0x7000));
  CHECK(Calls[SysMmap] == 1 && TotalCalls == 1);
  CHECK(LastArgs[0] == 0 && LastArgs[1] == 0x4000 && LastArgs[2] == 3);
  CHECK(LastArgs[3] == 0x1002 && LastArgs[4] == ~uint64_t(0) && !LastArgs[5]);

  reset(-12);
  CHECK(__mmap(0, 0x4000, Prot, Flags, -1, 0) == MAP_FAILED);
  CHECK(TotalCalls == 1);

  reset(0);
  __munmap(reinterpret_cast<void *>(0x7000), 0x4000);
  CHECK(Calls[SysMunmap] == 1 && TotalCalls == 1);
  CHECK(LastArgs[0] == 0x7000 && LastArgs[1] == 0x4000);
}

int main() {
  testMap();
  testWrite();
  testOpenAndClose();
  testCreateAndUnlink();
  testRename();
  CHECK(CancellableCalls == 0);
  if (!Failures)
    puts("PASS");
  return Failures != 0;
}
