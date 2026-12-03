// Calls the functions of jump-tables.s with every index of their jump tables.

int byte_entries(int);
int half_entries(int);
int word_entries(int);
int text_table(int);
int hoisted(const unsigned char *, long);
int masked(int);
int limit_in_register(const unsigned char *, unsigned);
int unchecked(long);
int ends_at_code(long);
int two_tables(int, int);
int split(int);

int main(void) {
  for (int I = 0; I < 4; ++I)
    if (byte_entries(I) != 10 + I)
      return 1;
  if (byte_entries(4) != -1 || byte_entries(-1) != -1)
    return 2;

  static const int Half[] = {20, 21, 22, -1, 24};
  for (int I = 0; I < 5; ++I)
    if (half_entries(100 + I) != Half[I])
      return 3;
  if (half_entries(99) != -1 || half_entries(105) != -1)
    return 4;

  for (int I = 0; I < 3; ++I)
    if (word_entries(I) != 30 + I)
      return 5;
  if (word_entries(3) != -1)
    return 6;

  for (int I = 0; I < 3; ++I)
    if (text_table(I) != 40 + I)
      return 7;
  if (text_table(3) != -1)
    return 8;

  static const unsigned char Bytes[] = {0, 1, 2, 3, 2, 2, 1, 200};
  if (hoisted(Bytes, sizeof(Bytes)) != 1 + 10 + 100 + 100 + 100 + 10)
    return 9;
  if (hoisted(Bytes, 0) != 0)
    return 10;

  for (int I = 0; I < 16; ++I)
    if (masked(I) != 50 + (I & 3))
      return 11;

  for (unsigned char I = 0; I < 4; ++I)
    if (limit_in_register(&I, 0) != 100 + I ||
        limit_in_register(&I, 1) != 100 + I || limit_in_register(&I, 2) != -1)
      return 18;
  if (limit_in_register(&Bytes[7], 0) != -1)
    return 19;

  for (int I = 0; I < 3; ++I)
    if (unchecked(I) != 60 + I)
      return 12;

  for (int I = 0; I < 3; ++I)
    if (ends_at_code(I) != 70 + I)
      return 13;

  for (int A = 0; A < 3; ++A)
    for (int B = 0; B < 2; ++B)
      if (two_tables(A, B) != 100 * (A + 1) + B + 1)
        return 14;
  if (two_tables(3, 0) != -1 || two_tables(0, 2) != -1)
    return 15;

  for (int I = 0; I < 4; ++I)
    if (split(I) != 80 + I)
      return 16;
  if (split(4) != -1)
    return 17;
  return 0;
}
