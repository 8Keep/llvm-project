// REQUIRES: native, system-linux || system-darwin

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

// Two recorders saw the same empty list. One published before the other
// tried its CAS. Model the interleaving without depending on scheduling.
extern "C" void recordCompetingTargets(uint64_t Target) {
  auto *Head = Sites[0];
  __bolt_instr_record_indirect(Target, 0);
  recordIndirectTarget(Target, 0, Head);
}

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
// tables of one function, main, with two blocks, a counter on the edge
// between them and a call through a register at main+8. The table of the
// targets of such calls, which is also the table of the functions that can
// be entered from code without counters, has main, at address 0x10, and
// leaf, at address 0x40.
struct __attribute__((packed)) InstrumentationTables {
  uint32_t IndirectCallsSize;
  struct {
    uint32_t Name, Offset;
  } IndirectCall;
  uint32_t IndirectTargetsSize;
  struct {
    uint32_t Name, Offset;
    uint64_t Address;
  } MainTarget, LeafTarget;
  uint32_t FunctionsSize;
  uint32_t NumLeafNodes, NumEdges;
  struct {
    uint32_t FromName, FromOffset, FromNode, ToName, ToOffset, ToNode, Counter;
  } Edge;
  uint32_t NumCalls, NumEntryNodes;
  struct {
    uint64_t Node, Address;
  } Entry;
  char Names[10];
};
extern "C" {
uint64_t __bolt_instr_locations[1] = {7};
uint32_t __bolt_num_counters = 1;
uint32_t __bolt_instr_num_funcs = 1;
uint32_t __bolt_instr_num_ind_calls = 1, __bolt_instr_num_ind_targets = 2;
uint32_t __bolt_instr_max_size = 1 << 20;
uint32_t __bolt_instr_sleep_time;
bool __bolt_instr_no_counters_clear, __bolt_instr_wait_forks;
bool __bolt_instr_use_pid, __bolt_instr_conservative;
char __bolt_instr_filename[64] = "dir/prof";
char __bolt_instr_binpath[64];
extern const InstrumentationTables __bolt_instr_tables = {
    8,                     // the size of the descriptions of indirect calls
    {0, 8},                // main+8
    32,                    // the size of the table of targets:
    {0, 0, 0x10},          // main+0, at address 0x10
    {5, 0, 0x40},          // leaf+0, at address 0x40
    60,                    // the size of the description of main
    0,                     // no leaf node
    1,                     // one edge:
    {0, 0, 0, 0, 4, 1, 0}, // main+0, node 0, to main+4, node 1; counter 0
    0,                     // no call
    1,                     // one entry:
    {0, 0x10},             // node 0, at address 0x10
    "main\0leaf"};
// The word that BOLT fills with its own address in the file: the image of
// this test is loaded 0x1000 above that address.
uint64_t __bolt_instr_linktime_address;
constexpr uint64_t Slide = 0x1000;
void (*__bolt_ind_call_counter_func_pointer)();
void (*__bolt_ind_tailcall_counter_func_pointer)();
// The two entries from instrumented code are code of the target machine.
void __bolt_instr_indirect_call() {}
void __bolt_instr_indirect_tailcall() {}
void __bolt_instr_record_indirect(uint64_t Target, uint64_t Site);
void recordCompetingTargets(uint64_t Target);
void __bolt_instr_registration_failed();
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
                                    "same-thread",
                                    "no-load-address",
                                    "no-target-storage",
                                    "targets",
                                    "target-race",
                                    "target-storage-full",
                                    "registration-failed"};

static int run() {
  if (is("registration-failed")) {
    // The startup code calls this if it could not register the exit
    // routine. The routine then runs when main returns.
    __bolt_instr_registration_failed();
    CHECK(Messages == "BOLT: exit callback registration failed; the profile "
                      "will be written only if main returns\n");
    return Failures;
  }
  const std::string Earlier = Profile;
  const char *const NotPublished =
      "BOLT: could not publish instrumentation profile\n";
  __bolt_instr_use_pid = is("name-with-pid");
  if (is("name-without-directory"))
    strcpy(__bolt_instr_filename, "prof");
  __bolt_instr_sleep_time = is("unsupported-option");
  if (!is("no-load-address"))
    __bolt_instr_linktime_address =
        reinterpret_cast<uint64_t>(&__bolt_instr_linktime_address) - Slide;
  // Room for the list of the one call and for no target, or for two.
  if (is("no-target-storage"))
    __bolt_instr_max_size = 8;
  if (is("target-storage-full") || is("target-race"))
    __bolt_instr_max_size = 8 + 2 * 24;

  // Before the setup nothing is recorded, and code of the program does not
  // reach the recorder.
  __bolt_instr_record_indirect(Slide + 0x40, 0);
  CHECK(!__bolt_ind_call_counter_func_pointer);
  __bolt_instr_setup();
  // A second call has no effect.
  __bolt_instr_setup();
  const bool SetupFails = is("unsupported-option") || is("no-load-address") ||
                          is("no-target-storage");
  CHECK(Calls[SysGetPID] == !SetupFails);
  CHECK(!__bolt_ind_call_counter_func_pointer == SetupFails);
  CHECK(!__bolt_ind_tailcall_counter_func_pointer == SetupFails);
  __bolt_instr_max_size = 1 << 20;
  if (is("target-race")) {
    // Two slots must accommodate two distinct targets, even after a race.
    recordCompetingTargets(Slide + 0x40);
    __bolt_instr_record_indirect(Slide + 0x44, 0);
  }
  if (is("targets") || is("target-storage-full")) {
    // The call reaches leaf four times and two other addresses, one of them
    // twice. A call from a site that the tables do not have is not recorded.
    for (unsigned I = 0; I != 4; ++I)
      __bolt_instr_record_indirect(Slide + 0x40, 0);
    for (unsigned I = 0; I != 2; ++I)
      __bolt_instr_record_indirect(Slide + 0x44, 0);
    __bolt_instr_record_indirect(Slide + 0x80, 0);
    __bolt_instr_record_indirect(Slide + 0x40, 1);
  }
  if (is("fork-child"))
    ++PID;
  __bolt_instr_fini();

  // The lists of the targets stay mapped. The writer unmaps what it mapped.
  CHECK(NumMapped == !SetupFails &&
        Calls[SysMmap] == Calls[SysMunmap] + !SetupFails);
  if (SetupFails || is("fork-child")) {
    // The runtime writes nothing and creates nothing.
    if (is("unsupported-option"))
      CHECK(Messages == "BOLT: Darwin supports in-memory tables and "
                        "exit-time profiling only\n");
    else if (SetupFails)
      CHECK(Messages == "BOLT: missing slide anchor or insufficient "
                        "indirect-counter storage\n");
    else
      CHECK(Messages.empty());
    CHECK(!Calls[SysOpenNoCancel] && Profile == Earlier);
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
    // A target that the tables do not have is written as unknown, each
    // address in a line of its own. Without room for the third address the
    // profile has the first two and the runtime says that it is incomplete.
    // No call with a counter enters main: the seven executions of its entry
    // are entries from unknown callers.
    if (is("target-race"))
      CHECK(Profile == "1 main 0 1 main 4 0 7\n"
                       "1 main 8 0 [unknown] 0 0 1\n"
                       "1 main 8 1 leaf 0 0 2\n"
                       "0 [unknown] 0 1 main 0 0 7\n");
    else if (is("targets"))
      CHECK(Profile == "1 main 0 1 main 4 0 7\n"
                       "1 main 8 0 [unknown] 0 0 1\n"
                       "1 main 8 0 [unknown] 0 0 2\n"
                       "1 main 8 1 leaf 0 0 4\n"
                       "0 [unknown] 0 1 main 0 0 7\n");
    else if (is("target-storage-full"))
      CHECK(Profile == "1 main 0 1 main 4 0 7\n"
                       "1 main 8 0 [unknown] 0 0 2\n"
                       "1 main 8 1 leaf 0 0 4\n"
                       "0 [unknown] 0 1 main 0 0 7\n");
    else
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
  else if (is("target-storage-full"))
    CHECK(Messages ==
          "BOLT: indirect-counter storage exhausted; profile is incomplete\n");
  else if (Profile != Earlier)
    CHECK(Messages.empty());

  // The profile is written once: a later request does nothing.
  const unsigned Opened = Calls[SysOpenNoCancel];
  __bolt_instr_fini();
  CHECK(Calls[SysOpenNoCancel] == Opened && NumMapped == 1);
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
