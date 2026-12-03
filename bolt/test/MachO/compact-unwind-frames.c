// Check that the system unwinder walks through new copies of functions.
// Each function uses a volatile value after its call, so none can tail-call
// the next. Check the actual call sites and their compact-unwind ranges
// before comparing them to the instruction pointers from _Unwind_Backtrace.
// RUN: %clang %macho_cflags -O2 -fno-omit-frame-pointer -funwind-tables -c %s -o %t.o
// RUN: %macho_lld %S/Inputs/unwind.tbd %t.o -o %t.exe
// RUN: %macho_bolt %t.exe --funcs=_walk_inner,_walk_middle,_walk_outer -o %t.bolt
// RUN: %python %S/Inputs/check-unwind-frames.py layout input %t.exe %t.input.json
// RUN: %python %S/Inputs/check-unwind-frames.py layout moved %t.bolt %t.moved.json
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe > %t.input.trace && %python %S/Inputs/check-unwind-frames.py trace %t.input.json %t.input.trace %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt > %t.moved.trace && %python %S/Inputs/check-unwind-frames.py trace %t.moved.json %t.moved.trace %}

typedef __UINTPTR_TYPE__ uintptr_t;
struct _Unwind_Context;
int _Unwind_Backtrace(int (*)(struct _Unwind_Context *, void *), void *);
uintptr_t _Unwind_GetIP(struct _Unwind_Context *);
uintptr_t _Unwind_GetRegionStart(struct _Unwind_Context *);
int printf(const char *, ...);

volatile unsigned trace_anchor[3] = {7, 3, 11};

static int record_frame(struct _Unwind_Context *context, void *arg) {
  uintptr_t ip = _Unwind_GetIP(context);
  uintptr_t region = _Unwind_GetRegionStart(context);
  printf("frame %lx %lx\n", (unsigned long)ip, (unsigned long)region);
  return 0;
}

__attribute__((noinline)) unsigned walk_inner(volatile unsigned *value) {
  _Unwind_Backtrace(record_frame, 0);
  return *value;
}

__attribute__((noinline)) unsigned walk_middle(volatile unsigned *value,
                                               volatile unsigned *second,
                                               volatile unsigned *third) {
  unsigned result = walk_inner(value);
  return result + *value + *second + *third;
}

__attribute__((noinline)) unsigned walk_outer(volatile unsigned *value) {
  unsigned result = walk_middle(value, value + 1, value + 2);
  return result + *value;
}

int main(void) {
  printf("anchor %lx\n", (unsigned long)(uintptr_t)trace_anchor);
  return walk_outer(trace_anchor) != 35;
}
