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
// Not a pointer or dyld fixup. BOLT patches this word with its own unslid VA.
extern const uint64_t __bolt_instr_linktime_address;

// Looked up by BOLT. The code it places at the entry of the image calls one
// of the two setup functions before the program starts: the second one if
// the descendants of a fork are to write profiles of their own.
void __bolt_instr_setup();
void __bolt_instr_setup_for_forks();
// Called if no exit callback could be registered.
void __bolt_instr_registration_failed();
// Publishes a snapshot of the profile. Returns 0 if it wrote a complete file.
int __bolt_instr_dump();
// Publishes the final profile.
void __bolt_instr_fini();

// Reached from instrumented indirect calls through
// __bolt_ind_call_counter_func_pointer and
// __bolt_ind_tailcall_counter_func_pointer.
void __bolt_instr_indirect_call();
void __bolt_instr_indirect_tailcall();
}

namespace {

enum DarwinState : uint8_t { Cold, Starting, Collecting };
DarwinState State;
bool ProfileForks;
struct ProcessWriter {
  uint64_t PID;
  alignas(8) uint64_t DumpThread;
  bool Finalizing;
};
ProcessWriter InitialWriter;
ProcessWriter *Writer;

// A fork child inherits counters and immutable, fully-published target nodes,
// not ownership of a write in progress on a possibly vanished thread. Publish
// an initialized replacement in one CAS, with no transient reset-owner lock.
ProcessWriter *getProcessWriter() {
  if (__atomic_load_n(&State, __ATOMIC_ACQUIRE) != Collecting)
    return nullptr;
  uint64_t PID = __getpid();
  auto *W = __atomic_load_n(&Writer, __ATOMIC_ACQUIRE);
  if (W->PID == PID)
    return W;
  if (!ProfileForks)
    return nullptr;
  // A first-time fork adopter may be interrupted inside mmap. Its mapping
  // stays private until CAS; do not retain a pointer to another writer's
  // request-local recovery/allocator state.
  auto *Fresh = static_cast<ProcessWriter *>(
      __mmap(0, sizeof(ProcessWriter), PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (Fresh == MAP_FAILED)
    return nullptr;
  Fresh->PID = PID; // anonymous mapping has an unclaimed (zero) DumpThread
  if (__atomic_compare_exchange_n(&Writer, &W, Fresh, false, __ATOMIC_ACQ_REL,
                                  __ATOMIC_ACQUIRE))
    return Fresh;
  __munmap(Fresh, sizeof(ProcessWriter));
  return W; // another caller adopted this process
}

// Every indirect call site has an append-only list, with its head stored in
// mmap'd (initially zero) memory. A CAS publishes a fully initialized node;
// count increments and allocation need neither locks nor signal masking. A
// signal handler on a thread recording an edge cannot deadlock on that thread.
struct IndirectTarget {
  uint64_t Target;
  uint64_t Count;
  IndirectTarget *Next;
};
IndirectTarget **Sites;
IndirectTarget *Targets;
uint32_t Capacity;
uint32_t NumAllocated;
bool LostTargets;

bool allocateIndirectCounters() {
  if (!__bolt_instr_num_ind_calls)
    return true;
  size_t HeadBytes = sizeof(*Sites) * size_t(__bolt_instr_num_ind_calls);
  if (HeadBytes + sizeof(IndirectTarget) > __bolt_instr_max_size)
    return false;
  auto *Mem = static_cast<uint8_t *>(
      __mmap(0, __bolt_instr_max_size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (Mem == MAP_FAILED)
    return false;
  Sites = reinterpret_cast<IndirectTarget **>(Mem);
  Targets = reinterpret_cast<IndirectTarget *>(Mem + HeadBytes);
  Capacity = (__bolt_instr_max_size - HeadBytes) / sizeof(IndirectTarget);
  return true;
}

void writeDarwinIndirectCalls(int FD, ProfileWriterContext &Ctx) {
  for (uint32_t I = 0; I < __bolt_instr_num_ind_calls; ++I) {
    for (auto *N = __atomic_load_n(&Sites[I], __ATOMIC_ACQUIRE); N;
         N = N->Next) {
      SimpleHashTableEntryBase Entry{
          N->Target, __atomic_load_n(&N->Count, __ATOMIC_RELAXED)};
      visitIndCallCounter(Entry, FD, I, &Ctx);
    }
  }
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
  // once; leave all counters (including the append-only indirect lists) live.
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
  writeDarwinIndirectCalls(FD, Ctx);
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

// A recorder that loses a race to publish the same target has a spare
// node. It was never visible to a reader of Sites. Only these unpublished
// nodes can be recycled, and later reservations can be in use above them.
IndirectTarget *SpareTargets;

void recycleTargets(IndirectTarget *First) {
  IndirectTarget *Last = First;
  while (Last->Next)
    Last = Last->Next;
  auto *Head = __atomic_load_n(&SpareTargets, __ATOMIC_RELAXED);
  do {
    Last->Next = Head;
  } while (!__atomic_compare_exchange_n(&SpareTargets, &Head, First, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

IndirectTarget *reserveTarget() {
  // Take ownership before reading Next. A concurrent recorder (including
  // a signal handler) can otherwise take a node and change its link while
  // we are trying to pop it. Return the rest of the chain immediately.
  if (__atomic_load_n(&SpareTargets, __ATOMIC_RELAXED)) {
    if (auto *First =
            __atomic_exchange_n(&SpareTargets, nullptr, __ATOMIC_ACQUIRE)) {
      if (First->Next)
        recycleTargets(First->Next);
      return First;
    }
  }
  uint32_t Index = __atomic_load_n(&NumAllocated, __ATOMIC_RELAXED);
  while (Index < Capacity) {
    if (__atomic_compare_exchange_n(&NumAllocated, &Index, Index + 1, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return Targets + Index;
  }
  return nullptr;
}

void recordIndirectTarget(uint64_t Target, uint64_t Site,
                          IndirectTarget *Head) {
  IndirectTarget *Fresh = nullptr;
  for (;;) {
    for (auto *N = Head; N; N = N->Next) {
      if (N->Target == Target) {
        __atomic_fetch_add(&N->Count, uint64_t(1), __ATOMIC_RELAXED);
        if (Fresh) {
          Fresh->Next = nullptr;
          recycleTargets(Fresh);
        }
        return;
      }
    }
    if (!Fresh) {
      Fresh = reserveTarget();
      if (!Fresh) {
        // The last available node may have just been published here.
        auto *Current = __atomic_load_n(&Sites[Site], __ATOMIC_ACQUIRE);
        if (Current != Head) {
          Head = Current;
          continue;
        }
        __atomic_store_n(&LostTargets, true, __ATOMIC_RELAXED);
        return;
      }
      Fresh->Target = Target;
      Fresh->Count = 1;
    }
    Fresh->Next = Head;
    if (__atomic_compare_exchange_n(&Sites[Site], &Head, Fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return;
    // Recheck the winner's target before trying to publish again.
  }
}

} // namespace

// The caller reserves its red zone, saves its original registers, and passes
// the slid target and site ID at [entry SP + 16] and [+24]. x18 is reserved.
// The C++ helper obeys Darwin PCS for x19-x29 and cannot use SIMD/FP registers.
extern "C" __attribute__((used)) void
__bolt_instr_record_indirect(uint64_t Target, uint64_t Site) {
  if (__atomic_load_n(&State, __ATOMIC_ACQUIRE) != Collecting ||
      Site >= __bolt_instr_num_ind_calls)
    return;
  recordIndirectTarget(Target, Site,
                       __atomic_load_n(&Sites[Site], __ATOMIC_ACQUIRE));
}

// The scripted host test supplies these two target-specific functions.
#if !defined(BOLT_DARWIN_SYSCALL_TEST)
extern "C" __attribute__((naked)) void __bolt_instr_indirect_call() {
  asm volatile("stp x29, x30, [sp, #-16]!\n"
               "mov x29, sp\n"
               "stp x0, x1, [sp, #-16]!\n"
               "stp x2, x3, [sp, #-16]!\n"
               "stp x4, x5, [sp, #-16]!\n"
               "stp x6, x7, [sp, #-16]!\n"
               "stp x8, x9, [sp, #-16]!\n"
               "stp x10, x11, [sp, #-16]!\n"
               "stp x12, x13, [sp, #-16]!\n"
               "stp x14, x15, [sp, #-16]!\n"
               "stp x16, x17, [sp, #-16]!\n"
               "mrs x0, nzcv\n"
               "str x0, [sp, #-16]!\n"
               "ldp x0, x1, [x29, #32]\n"
               "bl __bolt_instr_record_indirect\n"
               "ldr x0, [sp], #16\n"
               "msr nzcv, x0\n"
               "ldp x16, x17, [sp], #16\n"
               "ldp x14, x15, [sp], #16\n"
               "ldp x12, x13, [sp], #16\n"
               "ldp x10, x11, [sp], #16\n"
               "ldp x8, x9, [sp], #16\n"
               "ldp x6, x7, [sp], #16\n"
               "ldp x4, x5, [sp], #16\n"
               "ldp x2, x3, [sp], #16\n"
               "ldp x0, x1, [sp], #16\n"
               "ldp x29, x30, [sp], #16\n"
               "ret");
}

extern "C" __attribute__((naked)) void __bolt_instr_indirect_tailcall() {
  asm volatile("b __bolt_instr_indirect_call");
}
#endif

static void setupDarwin(bool Forks) {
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
  if (!__bolt_instr_linktime_address || !allocateIndirectCounters()) {
    report("BOLT: missing slide anchor or insufficient indirect-counter "
           "storage\n");
    return;
  }
  InitialWriter.PID = __getpid();
  ProfileForks = Forks;
  __atomic_store_n(&Writer, &InitialWriter, __ATOMIC_RELEASE);
  TextBaseAddress = reinterpret_cast<uint64_t>(&__bolt_instr_linktime_address) -
                    __bolt_instr_linktime_address;
  // Static counters are in the writable image. Never zero or remap them:
  // dyld has already run constructors (which can even have started threads).
  __atomic_store_n(&State, Collecting, __ATOMIC_RELEASE);
  __atomic_store_n(&__bolt_ind_call_counter_func_pointer,
                   &__bolt_instr_indirect_call, __ATOMIC_RELEASE);
  __atomic_store_n(&__bolt_ind_tailcall_counter_func_pointer,
                   &__bolt_instr_indirect_tailcall, __ATOMIC_RELEASE);
}

extern "C" void __bolt_instr_setup() { setupDarwin(false); }
extern "C" void __bolt_instr_setup_for_forks() { setupDarwin(true); }

extern "C" void __bolt_instr_registration_failed() {
  report("BOLT: exit callback registration failed; the profile will be "
         "written only if main returns\n");
}

namespace {

// A finalizer announces itself before waiting: queued snapshots cannot starve
// it. A request already holding the claim may finish and atomically publish;
// the finalizer then writes its own last snapshot. Done closes the CAS gate
// even to callers descheduled between checking State and claiming DumpThread.
int requestProfile(bool Final) {
  ProcessWriter *W = getProcessWriter();
  if (!W || (!Final && __atomic_load_n(&W->Finalizing, __ATOMIC_ACQUIRE)))
    return 1;
  uint64_t &DumpThread = W->DumpThread;
  const int64_t TID = darwinThreadID();
  if (TID <= 0)
    return 1;
  constexpr uint64_t Done = ~uint64_t(0);
  if (__atomic_load_n(&DumpThread, __ATOMIC_ACQUIRE) == uint64_t(TID))
    return 1; // Never wait on a snapshot interrupted on this thread.
  if (Final)
    __atomic_store_n(&W->Finalizing, true, __ATOMIC_RELEASE);

  // Budget twenty *expired* 250-ms waits. A profiler's periodic signal must
  // not consume an entire timeout. Separately bound signal/spurious wakes.
  unsigned Timeouts = 0;
  unsigned OtherWakes = 0;
  for (;;) {
    if (!Final && __atomic_load_n(&W->Finalizing, __ATOMIC_ACQUIRE))
      return 1;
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
    if (__atomic_load_n(&LostTargets, __ATOMIC_RELAXED))
      report(
          "BOLT: indirect-counter storage exhausted; profile is incomplete\n");
  }
  __atomic_store_n(&DumpThread, Final ? Done : 0, __ATOMIC_RELEASE);
  darwinWakeDumpWaiters(&DumpThread);
  return Published ? 0 : 1;
}

} // namespace

// Zero means this call published a complete cumulative fdata file. No counter
// is cleared and no callback registration is required for these snapshots.
extern "C" int __bolt_instr_dump() { return requestProfile(false); }

extern "C" void __bolt_instr_fini() { requestProfile(true); }
