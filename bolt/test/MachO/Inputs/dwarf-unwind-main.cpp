extern "C" int printf(const char *, ...);
extern "C" int with_cleanup(int);
extern "C" int cleanups;

extern "C" void thrower(int x) {
  if (x % 5 == 1)
    throw x;
}

int main() {
  int sum = 0;
  for (int i = 0; i < 200; ++i) {
    try {
      sum += with_cleanup(i);
    } catch (int e) {
      sum -= 2 * e;
    }
  }
  printf("sum=%d cleanups=%d\n", sum, cleanups);
  return 0;
}
