//===- bolt/runtime/darwin/instr.cpp --------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
// The instrumentation runtime for arm64 macOS. Runtime references must resolve
// within a single ELF object or to data emitted by
// InstrumentationRuntimeLibrary. There are no initializers, chained fixups,
// executable-file reads or libSystem callbacks.
//===----------------------------------------------------------------------===//

#include "../instr_common.h"

// The interface of this runtime to BOLT.
extern "C" {

// Defined by BOLT, in addition to the symbols that instr_common.h declares.
extern const uint8_t __bolt_instr_tables[];

// Looked up by BOLT. The code it places at the entry of the image calls the
// setup function before the program starts.
void __bolt_instr_setup();
// Publishes the final profile.
void __bolt_instr_fini();
}

namespace {

enum DarwinState : uint8_t { Cold, Starting, Collecting };
DarwinState State;
struct ProcessWriter {
  uint64_t PID;
  alignas(8) uint64_t DumpThread;
  bool Finalizing;
};
ProcessWriter InitialWriter;
ProcessWriter *Writer;

ProcessWriter *getProcessWriter() {
  if (__atomic_load_n(&State, __ATOMIC_ACQUIRE) != Collecting)
    return nullptr;
  uint64_t PID = __getpid();
  auto *W = __atomic_load_n(&Writer, __ATOMIC_ACQUIRE);
  if (W->PID == PID)
    return W;
  return nullptr;
}

// Only the DumpThread owner enters the recovery point. Keep the arenas in its
// caller's frame: a recovered error still releases both mappings, and the
// next request starts with fresh allocators (never an unmapped StackBase).
bool dumpDarwinProfile(int FD, BumpPtrAllocator &HashAlloc,
                       BumpPtrAllocator &Scratch) {
  if (saveDumpContext(&DumpRecovery))
    return false;
  ProfileWriterContext Ctx = readDescriptions(__bolt_instr_tables);
  HashAlloc.setMaxSize(__bolt_instr_max_size);
  Scratch.setMaxSize(__bolt_instr_max_size);
  Ctx.CallFlowTable = new (HashAlloc, 0) CallFlowHashTable(HashAlloc);
  // A snapshot, not a stop-the-world barrier. Sample each machine counter
  // once; leave all counters live.
  auto *Counters = new (HashAlloc) uint64_t[__bolt_num_counters];
  for (uint32_t I = 0; I < __bolt_num_counters; ++I)
    Counters[I] = __atomic_load_n(&__bolt_instr_locations[I], __ATOMIC_RELAXED);
  const uint8_t *Func = Ctx.FuncDescriptions;
  for (uint32_t I = 0; I < __bolt_instr_num_funcs; ++I) {
    Func = writeFunctionProfile(FD, Ctx, Func, Scratch, Counters);
    Scratch.clear();
  }
  assert(Func == reinterpret_cast<const uint8_t *>(Ctx.Strings),
         "invalid instrumentation function table size");
  Ctx.CallFlowTable->forEachElement(visitCallFlowEntry, FD, &Ctx);
  return true;
}

// Open the same destination as the exit-time writer, including its optional
// <name>.<pid>.fdata suffix. A directory fd also pins a relative destination
// if a different thread changes the daemon's working directory during a dump.
int openProfileDirectory(char *Path, size_t Size, uint64_t PID,
                         const char *&Name) {
  const size_t Length = strLen(__bolt_instr_filename);
  // Decimal uint64_t (20 digits), two dots, "fdata", and terminating NUL.
  const size_t SuffixSpace = __bolt_instr_use_pid ? 28 : 1;
  if (!Length || __bolt_instr_filename[Length - 1] == '/' ||
      Length > Size - SuffixSpace)
    return -1;
  char *End = strCopy(Path, __bolt_instr_filename, Length);
  if (__bolt_instr_use_pid) {
    *End++ = '.';
    End = intToStr(End, PID, 10);
    End = strCopy(End, ".fdata");
  }
  *End = '\0';
  char *Base = End;
  while (Base != Path && Base[-1] != '/')
    --Base;
  Name = Base;
  const char *Directory = ".";
  if (Base != Path) {
    Base[-1] = '\0';
    Directory = *Path ? Path : "/";
  }
  return __open(Directory, O_RDONLY | DarwinODirectory | O_CLOEXEC, 0);
}

// The size limit of the process is not handled. For a write beyond
// RLIMIT_FSIZE the kernel sends SIGXFSZ, whose default action ends the
// process; only a program that ignores, blocks or handles SIGXFSZ gets EFBIG
// and the failure path below. The runtime installs no handler and changes no
// signal mask: either would change what the program itself observes.
bool publishProfile(uint64_t PID) {
  char Path[1024]; // Darwin MAXPATHLEN, including the NUL.
  const char *Name;
  const int Dir = openProfileDirectory(Path, sizeof(Path), PID, Name);
  if (Dir < 0)
    return false;

  // Exactly one writer per process. A stale temp (e.g. after SIGKILL or PID
  // reuse) must neither block the next dump nor be mistaken for our own file.
  static uint64_t Sequence;
  char Temp[64]; // prefix + two 16-digit hex numbers and separators
  char *Token = strCopy(Temp, ".bolt-fdata-");
  Token = intToStr(Token, PID, 16);
  // Make it impossible to choose the final name as the temp, even on a
  // case-insensitive volume. No other part of the temp contains '+'.
  char Separator = '+';
  for (const char *C = Name; *C; ++C)
    if (*C == '+')
      Separator = '-';
  *Token++ = Separator;
  int FD = -1;
  for (unsigned I = 0; I != 32; ++I) {
    *intToStr(Token, ++Sequence, 16) = '\0';
    FD = darwinCreateAt(Dir, Temp);
    if (FD != -DarwinEEXIST)
      break;
  }
  bool Published = false;
  if (FD >= 0) {
    BumpPtrAllocator HashAlloc, Scratch;
    bool Written = dumpDarwinProfile(FD, HashAlloc, Scratch);
    Scratch.destroy();
    HashAlloc.destroy();
    // Never truncate or overwrite the previous complete snapshot on failure.
    // A failed close counts as a failed write. Neither it nor the rename is
    // retried, and only a file this call created is ever removed.
    if (__close(FD) == 0 && Written)
      Published = darwinRenameAt(Dir, Temp, Name) == 0;
    if (!Published && darwinUnlinkAt(Dir, Temp) != 0)
      report("BOLT: could not remove temporary profile\n");
  }
  __close(Dir);
  return Published;
}

} // namespace

static void setupDarwin() {
  DarwinState Expected = Cold;
  if (!__atomic_compare_exchange_n(&State, &Expected, Starting, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;
  if (__bolt_instr_sleep_time || __bolt_instr_wait_forks ||
      __bolt_instr_no_counters_clear || __bolt_instr_binpath[0]) {
    report("BOLT: Darwin supports in-memory tables and exit-time profiling "
           "only\n");
    return;
  }
  InitialWriter.PID = __getpid();
  __atomic_store_n(&Writer, &InitialWriter, __ATOMIC_RELEASE);
  // Static counters are in the writable image. Never zero or remap them:
  // dyld has already run constructors (which can even have started threads).
  __atomic_store_n(&State, Collecting, __ATOMIC_RELEASE);
}

extern "C" void __bolt_instr_setup() { setupDarwin(); }

namespace {

int requestProfile(bool Final) {
  ProcessWriter *W = getProcessWriter();
  if (!W)
    return 1;
  uint64_t &DumpThread = W->DumpThread;
  const int64_t TID = darwinThreadID();
  if (TID <= 0)
    return 1;
  constexpr uint64_t Done = ~uint64_t(0);
  if (Final)
    __atomic_store_n(&W->Finalizing, true, __ATOMIC_RELEASE);

  // Budget twenty *expired* 250-ms waits. A profiler's periodic signal must
  // not consume an entire timeout. Separately bound signal/spurious wakes.
  unsigned Timeouts = 0;
  unsigned OtherWakes = 0;
  for (;;) {
    uint64_t Owner = 0;
    if (__atomic_compare_exchange_n(&DumpThread, &Owner, uint64_t(TID), false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      break;
    if (Owner == Done || Owner == uint64_t(TID))
      return 1;
    if (Timeouts >= 20 || OtherWakes >= 4096) {
      if (Final)
        report("BOLT: timed out waiting for another profile writer\n");
      return 1;
    }
    const int64_t Res = darwinWaitForDump(&DumpThread, Owner);
    if (Res == -DarwinETIMEDOUT)
      ++Timeouts;
    else if (Res >= 0 || Res == -DarwinEINTR)
      ++OtherWakes;
    else {
      if (Final)
        report("BOLT: failed to wait for another profile writer\n");
      return 1;
    }
  }

  bool Published = false;
  if (Final || !__atomic_load_n(&W->Finalizing, __ATOMIC_ACQUIRE)) {
    Published = publishProfile(W->PID);
    if (!Published)
      report("BOLT: could not publish instrumentation profile\n");
  }
  __atomic_store_n(&DumpThread, Final ? Done : 0, __ATOMIC_RELEASE);
  darwinWakeDumpWaiters(&DumpThread);
  return Published ? 0 : 1;
}

} // namespace

extern "C" void __bolt_instr_fini() { requestProfile(true); }
