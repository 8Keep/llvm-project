// The callers of the functions of verify-exception-tables.s.

extern "C" int printf(const char *, ...);
extern "C" void empty_table();
extern "C" void partial_table();
extern "C" void no_table();
extern "C" void first();
extern "C" void second();

extern "C" int covered;
int covered = 1;

extern "C" void thrower() { throw 42; }

// A personality routine that counts the frames that it is called for in the
// search phase and lets the exception pass.
static int Searches;
extern "C" int personality(int Version, int Actions, unsigned long long Class,
                           void *Exception, void *Context) {
  if (Actions & 1)
    ++Searches;
  return 8; // _URC_CONTINUE_UNWIND
}

int main(int argc, char **argv) {
  void (*Functions[])() = {no_table, first, second, partial_table};
  int Caught = 0;
  // One argument: an exception reaches a function whose exception table has
  // no call sites. Two arguments: an exception reaches a call that the
  // exception table of its function does not cover. Both end the program.
  if (argc == 2)
    Functions[0] = empty_table;
  if (argc == 3)
    covered = 0;
  for (void (*Function)() : Functions) {
    try {
      Function();
    } catch (int) {
      ++Caught;
    }
  }
  printf("caught=%d searches=%d\n", Caught, Searches);
  return Caught == 4 && Searches == 3 ? 0 : 1;
}
