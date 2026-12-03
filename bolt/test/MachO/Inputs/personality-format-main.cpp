// The callers of the functions of verify-personality-format.s and the
// personality routine of the program.

extern "C" int printf(const char *, ...);
extern "C" void *_Unwind_GetLanguageSpecificData(void *Context);
extern "C" void own_format();
extern "C" void local_rust();
extern "C" void cxx();
extern "C" void no_table();
extern "C" void fourth();

extern "C" void thrower() { throw 42; }

// Counts the frames that it is called for in the search phase, reads the word
// that follows the first four bytes of the exception table of the frame, and
// lets the exception pass.
static int Calls;
static unsigned Word;
extern "C" int personality(int Version, int Actions, unsigned long long Class,
                           void *Exception, void *Context) {
  if (Actions & 1) {
    ++Calls;
    if (const void *Table = _Unwind_GetLanguageSpecificData(Context))
      __builtin_memcpy(&Word, (const char *)Table + 4, 4);
  }
  return 8; // _URC_CONTINUE_UNWIND
}

int main() {
  int Caught = 0;
  void (*Functions[])() = {own_format, local_rust, cxx, no_table, fourth};
  for (void (*Function)() : Functions) {
    try {
      Function();
    } catch (int) {
      ++Caught;
    }
  }
  printf("caught=%d calls=%d word=0x%x\n", Caught, Calls, Word);
  return Caught == 5 && Calls == 3 && Word == 0x12345678 ? 0 : 1;
}
