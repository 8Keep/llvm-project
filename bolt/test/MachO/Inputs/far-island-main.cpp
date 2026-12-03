// Exercise a data pointer to a one-instruction function, a tail transfer with
// live scratch registers and red-zone data, and unwinding through recursion.

extern "C" int far_tiny(int);
extern "C" int far_probe();
extern "C" int far_seed(int (*)());
extern "C" int far_recurse(int);

extern "C" {
int (*volatile tiny_ptr)(int) = far_tiny;
int (*volatile probe_ptr)() = far_probe;
int (*volatile recur_ptr)(int) = far_recurse;
}

static int Cleanups;

extern "C" __attribute__((noinline)) int far_recurse(int N) {
  struct Guard {
    ~Guard() { ++Cleanups; }
  } G;
  if (!N)
    throw 17;
  return recur_ptr(N - 1) + N;
}

int main() {
  if (tiny_ptr != far_tiny || probe_ptr != far_probe ||
      recur_ptr != far_recurse)
    return 1;
  if (tiny_ptr(37) != 37 || far_seed(probe_ptr) != 42)
    return 2;
  try {
    recur_ptr(3);
  } catch (int V) {
    return V != 17 || Cleanups != 4;
  }
  return 3;
}
