#ifdef CALLER
typedef int (*Function)(void);
Function setter(void);
int getter(const int *);

int main(void) {
  Function saved = setter();
  const int data = 42;
  return getter(&data) != 42 || saved() != 7;
}
#else
int victim(void) { return 7; }
int (*setter(void))(void) { return victim; }
int getter(const int *data) { return *data; }
#endif
