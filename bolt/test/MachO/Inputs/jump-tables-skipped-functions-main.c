// Calls the functions of jump-tables-skipped-functions.s.

int unknown_table(int, const void **);
int shared_table(int, int);
int scratch_used(int);
int entry_returned(int, int);
int entry_passed(int);
int unchecked_path(int, int);
int entry_into_branch(int);
int writable_table(int);
int unknown_size(long);
int same_unwind(int);
int entry_to_end(int);
int limit_past_table(int);
int hardened(int);
int call_at_end(int);
int argument_used(int);
int supervisor_call(int, int);
int address_on_one_path(int, int, const void *);
int zero_entry(int);
int ends_at_unknown_table(int);
int ends_in_entry(int);
int odd_table(int);
int ends_at_unconfirmed_table(int);
int entry_after_call(int);
int entry_in_callee(int);
int entry_in_tail_callee(int);
int entry_after_pointer_call(int, void (*)(void));
int entry_overwritten(int);
int saved_register_in_callee(int);
int entry_after_set_branch(int);
int entry_in_callee_table(int, int);
int entry_in_unknown_table(int);
int entry_in_other_table(int, int);
int entry_in_set_callee(int);
int entry_in_set_callee_short(int);
int entry_after_debugger_trap(int);
int entry_in_shared_call(int);
int returns_into_input(int);
int enters_middle(int);
int entry_as_result_address(int);
int entry_as_context(int);
int return_address_changed(int);
int saved_register_pushed(int);
int saved_register_as_argument(int);
int entry_after_far_set_branch(int);
int saved_register_as_index(int);
int saved_register_stored(int);
int saved_register_saved(int);
int chain_a(int);
int chain_b(int);
int chain_c(int);
void keeps_registers(void);

extern const char unknown_table_entries[];

int main(void) {
  const void *Table = unknown_table_entries;
  for (int I = 0; I < 2; ++I)
    if (unknown_table(I, &Table) != 1 + I)
      return 1;
  for (int I = 0; I < 2; ++I)
    if (shared_table(I, 0) != 11 + I || shared_table(I, 1) != 11 + I)
      return 2;
  if (scratch_used(0) != 20 || scratch_used(1) != 23)
    return 3;
  if (entry_returned(7, 0) != 0 || entry_returned(7, 1) != 1 ||
      entry_returned(7, 2) != -1)
    return 11;
  if (entry_passed(0) != 2 || entry_passed(1) != 3 || entry_passed(2) != -1)
    return 12;
  if (unchecked_path(0, 0) != 31 || unchecked_path(0, 1) != 32 ||
      unchecked_path(1, 1) != 32 || unchecked_path(0, 2) != -1)
    return 4;
  for (int I = 0; I < 2; ++I)
    if (entry_into_branch(I) != 41 + I)
      return 5;
  for (int I = 0; I < 2; ++I)
    if (writable_table(I) != 51 + I)
      return 6;
  for (int I = 0; I < 2; ++I)
    if (unknown_size(I) != 61 + I)
      return 7;
  if (same_unwind(1) != 3)
    return 8;
  if (entry_to_end(0) != 81 || entry_to_end(1) != 82 || entry_to_end(3) != -1)
    return 13;
  if (limit_past_table(0) != 91 || limit_past_table(1) != 92 ||
      limit_past_table(4) != -1)
    return 14;
  if (call_at_end(0) != 10 || call_at_end(1) != 11 || call_at_end(2) != -1)
    return 15;
  if (argument_used(0) != 2 || argument_used(1) != 4 || argument_used(2) != -1)
    return 17;
  if (supervisor_call(0, 0) != 101 || supervisor_call(1, 0) != 102 ||
      supervisor_call(2, 0) != -1)
    return 18;
  if (address_on_one_path(0, 1, 0) != 111 ||
      address_on_one_path(1, 1, 0) != 112 || address_on_one_path(2, 1, 0) != -1)
    return 19;
  if (zero_entry(0) != 121 || zero_entry(1) != 122 || zero_entry(3) != -1)
    return 20;
  if (ends_at_unknown_table(0) != 131 || ends_at_unknown_table(1) != 132)
    return 21;
  if (ends_in_entry(0) != 141 || ends_in_entry(1) != 142)
    return 22;
  if (odd_table(0) != 151 || odd_table(1) != 152 || odd_table(2) != -1)
    return 23;
  if (ends_at_unconfirmed_table(0) != 161 ||
      ends_at_unconfirmed_table(1) != 162)
    return 24;
  if (entry_after_call(0) != 170 || entry_after_call(1) != 171 ||
      entry_after_call(2) != -1)
    return 25;
  if (entry_in_callee(0) != 180 || entry_in_callee(1) != 182 ||
      entry_in_callee(2) != -1)
    return 26;
  if (entry_in_tail_callee(0) != 180 || entry_in_tail_callee(1) != 183 ||
      entry_in_tail_callee(2) != -1)
    return 27;
  if (entry_after_pointer_call(0, keeps_registers) != 190 ||
      entry_after_pointer_call(1, keeps_registers) != 191 ||
      entry_after_pointer_call(2, keeps_registers) != -1)
    return 28;
  if (saved_register_in_callee(0) != 220 ||
      saved_register_in_callee(1) != 221 || saved_register_in_callee(2) != -1)
    return 31;
  if (entry_after_set_branch(0) != 180 || entry_after_set_branch(1) != 231 ||
      entry_after_set_branch(2) != -1)
    return 32;
  if (entry_in_callee_table(0, 0) != 240 ||
      entry_in_callee_table(0, 1) != 242 ||
      entry_in_callee_table(1, 0) != 241 || entry_in_callee_table(2, 0) != -1)
    return 33;
  if (entry_in_unknown_table(0) != 285 || entry_in_unknown_table(1) != 291 ||
      entry_in_unknown_table(2) != -1)
    return 38;
  if (entry_in_other_table(0, 0) != 300 || entry_in_other_table(0, 1) != 302 ||
      entry_in_other_table(1, 0) != 301 || entry_in_other_table(2, 0) != -1)
    return 39;
  if (entry_in_set_callee(0) != 180 || entry_in_set_callee(1) != 311 ||
      entry_in_set_callee(2) != -1)
    return 40;
  if (entry_in_set_callee_short(0) != 180 ||
      entry_in_set_callee_short(1) != 312 || entry_in_set_callee_short(2) != -1)
    return 41;
  if (entry_after_debugger_trap(0) != 320 ||
      entry_after_debugger_trap(1) != 321 || entry_after_debugger_trap(2) != -1)
    return 42;
  if (entry_in_shared_call(0) != 180 || entry_in_shared_call(1) != 331 ||
      entry_in_shared_call(2) != -1)
    return 43;
  if (returns_into_input(0) != 340 || returns_into_input(1) != 341 ||
      returns_into_input(2) != -1)
    return 44;
  if (enters_middle(0) != 380 || enters_middle(1) != 391 ||
      enters_middle(2) != -1)
    return 48;
  if (entry_as_result_address(0) != 400 || entry_as_result_address(1) != 401 ||
      entry_as_result_address(2) != -1)
    return 49;
  if (return_address_changed(0) != 410 || return_address_changed(1) != 411 ||
      return_address_changed(2) != -1)
    return 50;
  if (entry_as_context(0) != 420 || entry_as_context(1) != 421 ||
      entry_as_context(2) != -1)
    return 51;
  if (saved_register_pushed(0) != 350 || saved_register_pushed(1) != 351 ||
      saved_register_pushed(2) != -1)
    return 45;
  if (saved_register_as_argument(0) != 360 ||
      saved_register_as_argument(1) != 361 ||
      saved_register_as_argument(2) != -1)
    return 46;
  if (entry_after_far_set_branch(0) != 180 ||
      entry_after_far_set_branch(1) != 371 ||
      entry_after_far_set_branch(2) != -1)
    return 47;
  if (saved_register_as_index(0) != 250 || saved_register_as_index(1) != 251 ||
      saved_register_as_index(2) != -1)
    return 34;
  if (saved_register_stored(0) != 260 || saved_register_stored(1) != 261 ||
      saved_register_stored(2) != -1)
    return 35;
  if (saved_register_saved(0) != 270 || saved_register_saved(1) != 271 ||
      saved_register_saved(2) != -1)
    return 36;
  if (chain_a(0) != 281 || chain_a(1) != 282 || chain_b(0) != 283 ||
      chain_b(1) != 284 || chain_c(0) != 285 || chain_c(1) != 286)
    return 37;
  if (entry_overwritten(0) != 201 || entry_overwritten(1) != 202 ||
      entry_overwritten(3) != -1)
    return 29;
  for (int I = 0; I < 3; ++I)
    if (hardened(I) != 71 + I)
      return 9;
  if (hardened(3) != 71)
    return 10;
  return 0;
}
