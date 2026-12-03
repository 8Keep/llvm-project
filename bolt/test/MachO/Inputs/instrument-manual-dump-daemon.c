// A long-lived process that is driven over pipes, one line per command and one
// line per reply, by instrument-manual-dump.py. It reaches the dump function in
// every way a real program can: a direct call, a direct tail branch, a pointer
// stored in data, an address formed in code, a caller that BOLT skips at the
// user's request, a run-time symbol lookup, and a call from another image. With
// -DNO_DIRECT nothing in the program refers to the function at all: only the
// last two remain.
//
// There are no system headers: the same source is cross-compiled on any host.

typedef struct _opaque_pthread_t *pthread_t;
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
long read(int, void *, unsigned long);
long write(int, const void *, unsigned long);
int fork(void);
int waitpid(int, int *, int);
int close(int);
int getpid(void);
int execv(const char *, char *const *);
void exit(int) __attribute__((noreturn));
void _exit(int) __attribute__((noreturn));
void *dlsym(void *, const char *);
void *dlopen(const char *, int);
char *getenv(const char *);
int snprintf(char *, unsigned long, const char *, ...);
struct rlimit {
  unsigned long long Cur, Max;
};
int getrlimit(int, struct rlimit *);
int setrlimit(int, const struct rlimit *);
void (*signal(int, void (*)(int)))(int);

#define NOINLINE __attribute__((noinline))

// Defined in instrument-manual-dump-hook.c or instrument-manual-dump-stub.S.
extern int __llvm_profile_write_file(void);
extern unsigned manual_dump_effects;
extern const unsigned manual_dump_has_effects;

#ifdef FAR_GAP
// Zero-fill between the input code and anything BOLT adds after the data.
static char FarGap[200u << 20] __attribute__((used));
static char *volatile FarGapEnd = FarGap + sizeof(FarGap) - 1;
#endif

static unsigned Ticks;
static int In, Out = 1, Generation, ChildIn = -1, ChildOut = -1;
static const char *Self;

NOINLINE void tick(void) { __atomic_fetch_add(&Ticks, 1, __ATOMIC_RELAXED); }

static void (*volatile Target)(void) = tick;

// One indirect call instruction: its row in the profile is the exact number
// of iterations, on every thread, since the process (or its ancestor) began.
NOINLINE void work(unsigned N) {
  for (unsigned I = 0; I < N; ++I)
    Target();
}

// Reachable for the linker, never executed.
__attribute__((used)) NOINLINE void never_called(void) { Target(); }

NOINLINE int dump_lookup(void) {
  // RTLD_MAIN_ONLY
  int (*Hook)(void) =
      (int (*)(void))dlsym((void *)-5, "__llvm_profile_write_file");
  return Hook ? Hook() : -100;
}

// A library that calls the function by name; it may carry a copy of its own.
NOINLINE int dump_dylib(void) {
  static int (*Call)(void);
  if (!Call) {
    const char *Path = getenv("MANUAL_DUMP_DYLIB");
    void *Library = Path ? dlopen(Path, 2) : 0;
    if (Library)
      Call = (int (*)(void))dlsym(Library, "manual_dump_from_dylib");
  }
  return Call ? Call() : -102;
}

#ifndef NO_DIRECT
static int (*volatile HookPointer)(void) = __llvm_profile_write_file;

NOINLINE int dump_direct(void) {
  int Result = __llvm_profile_write_file();
  return Result;
}

NOINLINE int dump_tail(void) {
  __attribute__((musttail)) return __llvm_profile_write_file();
}

NOINLINE int dump_pointer(void) { return HookPointer(); }

NOINLINE int dump_address(void) {
  int (*Hook)(void) = __llvm_profile_write_file;
  __asm__ volatile("" : "+r"(Hook));
  return Hook();
}

// The driver passes this name to -skip-funcs.
NOINLINE int skipped_caller(void) {
  int Result = __llvm_profile_write_file();
  return Result;
}

#endif

static int same(const char *A, const char *B) {
  while (*A && *A == *B)
    ++A, ++B;
  return *A == *B;
}

static NOINLINE int dump(const char *Style) {
  if (same(Style, "lookup"))
    return dump_lookup();
  if (same(Style, "dylib"))
    return dump_dylib();
#ifndef NO_DIRECT
  if (same(Style, "direct"))
    return dump_direct();
  if (same(Style, "tail"))
    return dump_tail();
  if (same(Style, "pointer"))
    return dump_pointer();
  if (same(Style, "address"))
    return dump_address();
  if (same(Style, "skipped"))
    return skipped_caller();
#endif
  return -101;
}

#define SAY(...)                                                               \
  do {                                                                         \
    char Reply[256];                                                           \
    int Size = snprintf(Reply, sizeof(Reply), __VA_ARGS__);                    \
    write(Out, Reply, Size);                                                   \
  } while (0)

static unsigned effects(void) {
  return __atomic_load_n(&manual_dump_effects, __ATOMIC_RELAXED);
}

struct Job {
  pthread_t Thread;
  const char *Style;
  unsigned Rounds, Work, Zero, Other;
  int FirstOther;
};

static void *runner(void *Arg) {
  struct Job *J = Arg;
  for (unsigned I = 0; I < J->Rounds; ++I) {
    work(J->Work);
    int Result = dump(J->Style);
    if (Result == 0)
      ++J->Zero;
    else if (!J->Other++)
      J->FirstOther = Result;
  }
  return 0;
}

// One byte at a time: nothing read ahead can be lost by fork or exec.
static int readLine(char *Line, unsigned Size) {
  unsigned N = 0;
  for (;;) {
    char C;
    if (read(In, &C, 1) != 1)
      return 0;
    if (C == '\n')
      break;
    if (N + 1 < Size)
      Line[N++] = C;
  }
  Line[N] = 0;
  return 1;
}

static unsigned number(const char *Text) {
  unsigned Value = 0;
  while (*Text >= '0' && *Text <= '9')
    Value = Value * 10 + (*Text++ - '0');
  return Value;
}

static void hello(void) {
  SAY("hello pid=%d generation=%d effects=%u counted=%u\n", getpid(),
      Generation, effects(), manual_dump_has_effects);
}

int main(int Argc, char **Argv) {
  Self = Argv[0];
  if (Argc > 2) {
    In = number(Argv[1]);
    Out = number(Argv[2]);
  }
  if (Argc > 3)
    Generation = number(Argv[3]);
  if (Argc > 5) {
    ChildIn = number(Argv[4]);
    ChildOut = number(Argv[5]);
  }
#ifdef FAR_GAP
  *FarGapEnd = 1;
#endif
  hello();

  char Line[128];
  while (readLine(Line, sizeof(Line))) {
    // Split in place: command and up to three arguments.
    char *Word[4] = {Line, "", "", ""};
    unsigned Words = 1;
    for (char *P = Line; *P; ++P) {
      if (*P != ' ')
        continue;
      *P = 0;
      if (Words < 4)
        Word[Words++] = P + 1;
    }
    const char *Command = Word[0];

    if (same(Command, "work")) {
      work(number(Word[1]));
      SAY("work ticks=%u\n", __atomic_load_n(&Ticks, __ATOMIC_RELAXED));
    } else if (same(Command, "dump")) {
      int Result = dump(Word[1]);
      SAY("dump result=%d effects=%u pid=%d\n", Result, effects(), getpid());
    } else if (same(Command, "threads")) {
      // threads <count> <rounds> <work per round>; styles rotate per thread.
#ifdef NO_DIRECT
      static const char *const Styles[] = {"lookup", "lookup", "lookup",
                                           "lookup", "lookup"};
#else
      static const char *const Styles[] = {"direct", "pointer", "skipped",
                                           "tail", "address"};
#endif
      struct Job Jobs[16];
      unsigned Count = number(Word[1]);
      if (Count > 16)
        Count = 16;
      unsigned Started = 0;
      for (; Started < Count; ++Started) {
        struct Job *J = &Jobs[Started];
        J->Style = Styles[Started % 5];
        J->Rounds = number(Word[2]);
        J->Work = number(Word[3]);
        J->Zero = J->Other = 0;
        J->FirstOther = 0;
        if (pthread_create(&J->Thread, 0, runner, J))
          break;
      }
      unsigned Zero = 0, Other = 0;
      int FirstOther = 0;
      for (unsigned I = 0; I < Started; ++I) {
        pthread_join(Jobs[I].Thread, 0);
        Zero += Jobs[I].Zero;
        if (Jobs[I].Other && !Other)
          FirstOther = Jobs[I].FirstOther;
        Other += Jobs[I].Other;
      }
      SAY("threads started=%u zero=%u other=%u first=%d effects=%u ticks=%u\n",
          Started, Zero, Other, FirstOther, effects(),
          __atomic_load_n(&Ticks, __ATOMIC_RELAXED));
    } else if (same(Command, "fork")) {
      // The child keeps running this loop on its own pair of pipes.
      int Child = fork();
      if (Child == 0) {
        In = ChildIn;
        Out = ChildOut;
        ChildIn = ChildOut = -1;
        hello();
      } else {
        // Only the child may hold its pipes: their end signals to the driver
        // that the child is gone.
        close(ChildIn);
        close(ChildOut);
        ChildIn = ChildOut = -1;
        SAY("fork child=%d\n", Child);
      }
    } else if (same(Command, "wait")) {
      int Status = -1;
      int Child = waitpid(-1, &Status, 0);
      SAY("wait child=%d status=%d\n", Child, Status);
    } else if (same(Command, "exec")) {
      char A[3][16];
      snprintf(A[0], sizeof(A[0]), "%d", In);
      snprintf(A[1], sizeof(A[1]), "%d", Out);
      snprintf(A[2], sizeof(A[2]), "%d", Generation + 1);
      char *Args[] = {(char *)Self, A[0], A[1], A[2], 0};
      execv(Self, Args);
      SAY("exec failed\n");
    } else if (same(Command, "filesize")) {
      // A regular file cannot grow past this many bytes; 0 lifts the limit.
      // RLIMIT_FSIZE is 1, SIGXFSZ is 25 and SIG_IGN is 1.
      struct rlimit Limit;
      signal(25, (void (*)(int))1);
      int Failed = getrlimit(1, &Limit);
      Limit.Cur = number(Word[1]) ? number(Word[1]) : Limit.Max;
      Failed |= setrlimit(1, &Limit);
      SAY("filesize failed=%d\n", Failed);
    } else if (same(Command, "status")) {
      SAY("status pid=%d generation=%d effects=%u ticks=%u\n", getpid(),
          Generation, effects(), __atomic_load_n(&Ticks, __ATOMIC_RELAXED));
    } else if (same(Command, "exit")) {
      exit(number(Word[1]));
    } else if (same(Command, "_exit")) {
      _exit(number(Word[1]));
    } else if (same(Command, "return")) {
      return number(Word[1]);
    } else {
      SAY("unknown\n");
    }
  }
  // The driver went away without a final command.
  _exit(99);
}
