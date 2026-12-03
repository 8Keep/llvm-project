extern "C" int printf(const char *, ...);
extern "C" int signed_types(int), unsigned_types(int), partial_range(int);

extern "C" __attribute__((noinline)) void thrower(int k) {
  if (k)
    throw 5;
}

int main() {
  printf("%d%d%d\n", signed_types(1), unsigned_types(1), partial_range(0));
  return 0;
}
