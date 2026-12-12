//===- bolt/runtime/sys_darwin_aarch64.h ------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
// XNU's arm64 BSD syscall ABI: x16 is the syscall number; on return carry
// indicates an errno in x0. x1 can be used for a second return value. This
// runtime is linked into a local MH_EXECUTE without any libSystem imports.
//===----------------------------------------------------------------------===//

#ifndef BOLT_RUNTIME_SYS_DARWIN_AARCH64_H
#define BOLT_RUNTIME_SYS_DARWIN_AARCH64_H

#define PROT_READ 0x1
#define PROT_WRITE 0x2

#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_ANONYMOUS 0x1000

#define MAP_FAILED ((void *)-1)

#define O_RDONLY 0
#define O_WRONLY 1
#define O_CREAT 0x200
#define O_CLOEXEC 0x1000000

// The host test brings the integer types of its own C library and defines
// the trap and the nonlocal exit as ordinary functions.
#if !defined(BOLT_DARWIN_SYSCALL_TEST)

typedef __SIZE_TYPE__ size_t;

typedef unsigned long long uint64_t;
typedef unsigned uint32_t;
typedef unsigned char uint8_t;

typedef long long int64_t;
typedef int int32_t;

namespace {

#endif

// A host test (bolt/test/RuntimeHost/darwin-syscalls.cpp) supplies the trap and
// the dump writer's nonlocal exit, the two machine-dependent parts.
#if defined(BOLT_DARWIN_SYSCALL_TEST)
int64_t darwinSyscall(uint64_t Number, uint64_t A0 = 0, uint64_t A1 = 0,
                      uint64_t A2 = 0, uint64_t A3 = 0, uint64_t A4 = 0,
                      uint64_t A5 = 0);
#else
inline int64_t darwinSyscall(uint64_t Number, uint64_t A0 = 0, uint64_t A1 = 0,
                             uint64_t A2 = 0, uint64_t A3 = 0, uint64_t A4 = 0,
                             uint64_t A5 = 0) {
  register uint64_t X16 asm("x16") = Number;
  register uint64_t X0 asm("x0") = A0;
  register uint64_t X1 asm("x1") = A1;
  register uint64_t X2 asm("x2") = A2;
  register uint64_t X3 asm("x3") = A3;
  register uint64_t X4 asm("x4") = A4;
  register uint64_t X5 asm("x5") = A5;
  asm volatile("svc #0x80\n\tcneg %0, %0, cs"
               : "+r"(X0), "+r"(X1)
               : "r"(X16), "r"(X2), "r"(X3), "r"(X4), "r"(X5)
               : "cc", "memory");
  return static_cast<int64_t>(X0);
}
#endif

constexpr int DarwinEINTR = 4;

// write, open, close and openat are pthread cancellation points. XNU fails
// them with EINTR before doing any work for as long as the calling thread has
// a pending pthread_cancel, and there is no libc here to act on it. The
// _nocancel variants are the same calls without that check.
constexpr uint64_t DarwinSysWriteNoCancel = 397;
constexpr uint64_t DarwinSysOpenNoCancel = 398;
constexpr uint64_t DarwinSysCloseNoCancel = 399;
constexpr uint64_t DarwinSysOpenAtNoCancel = 464;

// A signal handler installed without SA_RESTART can still interrupt them.
// Retry, but never without bound: the profile writer runs in exit().
constexpr unsigned DarwinMaxInterrupts = 128;

// The budget covers the whole request; a partial write does not renew it.
bool darwinWriteAll(int FD, const void *Buf, size_t Size) {
  auto *Data = static_cast<const uint8_t *>(Buf);
  unsigned Interrupts = 0;
  while (Size) {
    int64_t N = darwinSyscall(DarwinSysWriteNoCancel, FD,
                              reinterpret_cast<uint64_t>(Data), Size);
    if (N == -DarwinEINTR) {
      if (++Interrupts > DarwinMaxInterrupts)
        return false;
      continue;
    }
    if (N <= 0 || static_cast<uint64_t>(N) > Size)
      return false;
    Data += N;
    Size -= N;
  }
  return true;
}

int __open(const char *Path, int Flags, int Mode) {
  int FD;
  unsigned Interrupts = 0;
  do {
    FD = darwinSyscall(DarwinSysOpenNoCancel, reinterpret_cast<uint64_t>(Path),
                       Flags, Mode);
  } while (FD == -DarwinEINTR && ++Interrupts <= DarwinMaxInterrupts);
  return FD;
}

// Never retried: XNU has released the descriptor even if close fails with
// EINTR, and another thread may already have received the same number.
int __close(int FD) { return darwinSyscall(DarwinSysCloseNoCancel, FD); }
uint64_t __getpid() { return darwinSyscall(20); }

// Pin the output directory across open/write/rename. Even for a relative
// profile path, a concurrent chdir cannot redirect publication or cleanup.
constexpr int DarwinODirectory = 0x100000;
constexpr int DarwinOExcl = 0x800;
constexpr int DarwinEEXIST = 17;
inline int darwinCreateAt(int Dir, const char *Name) {
  int FD;
  unsigned Interrupts = 0;
  do {
    FD = darwinSyscall(DarwinSysOpenAtNoCancel, Dir,
                       reinterpret_cast<uint64_t>(Name),
                       O_WRONLY | O_CREAT | DarwinOExcl | O_CLOEXEC, 0600);
  } while (FD == -DarwinEINTR && ++Interrupts <= DarwinMaxInterrupts);
  return FD;
}

inline int darwinRenameAt(int Dir, const char *Old, const char *New) {
  return darwinSyscall(465, Dir, reinterpret_cast<uint64_t>(Old), Dir,
                       reinterpret_cast<uint64_t>(New));
}

inline int darwinUnlinkAt(int Dir, const char *Name) {
  int Result;
  unsigned Interrupts = 0;
  do {
    Result = darwinSyscall(472, Dir, reinterpret_cast<uint64_t>(Name), 0);
  } while (Result == -DarwinEINTR && ++Interrupts <= DarwinMaxInterrupts);
  return Result;
}

inline int64_t darwinThreadID() { return darwinSyscall(372); } // thread_selfid

// The same address-based waits Darwin libc++ uses. Bound a wait to 250 ms:
// on a stalled writer the caller can eventually give up rather than prevent
// process termination, without spinning or depending on a libSystem import.
constexpr int DarwinETIMEDOUT = 60;
constexpr uint32_t DarwinCompareAndWait64 = 5;
inline int64_t darwinWaitForDump(uint64_t *Owner, uint64_t Value) {
  return darwinSyscall(515, DarwinCompareAndWait64,
                       reinterpret_cast<uint64_t>(Owner), Value, 250000);
}

inline void darwinWakeDumpWaiters(uint64_t *Owner) {
  constexpr uint32_t WakeAll = 0x100;
  darwinSyscall(516, DarwinCompareAndWait64 | WakeAll,
                reinterpret_cast<uint64_t>(Owner));
}

void *__mmap(uint64_t Addr, size_t Size, int Prot, int Flags, int FD,
             uint64_t Offset) {
  int64_t Ret = darwinSyscall(197, Addr, Size, Prot, Flags, FD, Offset);
  return Ret < 0 ? MAP_FAILED : reinterpret_cast<void *>(Ret);
}

void __munmap(void *Addr, size_t Size) {
  darwinSyscall(73, reinterpret_cast<uint64_t>(Addr), Size);
}

// The only nonlocal error exit on Darwin is from the single-threaded profile
// writer, which owns both of its arenas. Clang's builtin is unavailable for
// this target. No FP registers can be live in this freestanding translation
// unit. Save all Darwin integer callee-saves, the frame chain, LR and SP.
struct DarwinRecoveryPoint {
  uint64_t Regs[13];
};
DarwinRecoveryPoint DumpRecovery;

#if defined(BOLT_DARWIN_SYSCALL_TEST)
[[noreturn]] void abortDump(DarwinRecoveryPoint *);
#else
__attribute__((naked,
               returns_twice)) int saveDumpContext(DarwinRecoveryPoint *) {
  asm volatile("stp x19, x20, [x0]\n"
               "stp x21, x22, [x0, #16]\n"
               "stp x23, x24, [x0, #32]\n"
               "stp x25, x26, [x0, #48]\n"
               "stp x27, x28, [x0, #64]\n"
               "stp x29, x30, [x0, #80]\n"
               "mov x1, sp\n"
               "str x1, [x0, #96]\n"
               "mov w0, #0\n"
               "ret");
}

__attribute__((naked, noreturn)) void abortDump(DarwinRecoveryPoint *) {
  asm volatile("ldp x19, x20, [x0]\n"
               "ldp x21, x22, [x0, #16]\n"
               "ldp x23, x24, [x0, #32]\n"
               "ldp x25, x26, [x0, #48]\n"
               "ldp x27, x28, [x0, #64]\n"
               "ldp x29, x30, [x0, #80]\n"
               "ldr x1, [x0, #96]\n"
               "mov sp, x1\n"
               "mov w0, #1\n"
               "ret");
}
#endif

// Errors writing a profile unwind to the writer's recovery point. This also
// stops a huge profile from issuing a failing syscall for every remaining edge.
void __write(int FD, const void *Buf, size_t Size) {
  if (!darwinWriteAll(FD, Buf, Size))
    abortDump(&DumpRecovery);
}

// Write a diagnostic to the standard error. A failure is ignored.
#define __write_stderr(Buf, Size) darwinWriteAll(2, Buf, Size)

// Leave after an error the runtime cannot continue from: only the profile
// writer gets here, and it returns to its recovery point.
#define __abort_runtime() abortDump(&DumpRecovery)

// The process continues after a failed assertion, so nothing may be written out
// of bounds before one is reported.
#define BOLT_RT_ASSERT_RETURNS

// A daemon may write its profile on a thread with a small stack.
#define BOLT_RT_UNBUFFERED_ASSERT

// Only the serialized dump writer formats records. Give it one private line
// buffer rather than nesting 32 KiB frames on a daemon's calling thread.
#define BOLT_RT_LINE_BUFFER DarwinLineBuffer

// The indirect-call collector is lock-free, and the profile writer and its
// allocators are private to the single thread that wins finalization.
#define BOLT_RT_SINGLE_WRITER

#if !defined(BOLT_DARWIN_SYSCALL_TEST)
} // anonymous namespace
#endif

#endif // BOLT_RUNTIME_SYS_DARWIN_AARCH64_H
