// Functions that cannot become the dump function, next to one that can.
// With -DSECOND: another object with its own local function of the same name.

  .section __TEXT,__text,regular,pure_instructions
  .p2align 2
#ifdef SECOND
  .globl _second_object
_second_object:
  b _same_name
_same_name:
  mov w0, #-1
  ret
#else
  .globl _main
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _plain
  bl _first_name
  bl _two_entries
  bl _second_entry
  bl _same_name
  bl _second_object
  adrp x8, _word_is_read@PAGE
  ldr w8, [x8, _word_is_read@PAGEOFF]
  bl _word_is_read
  mov w0, #0
  bl _exit
  .cfi_endproc

  .globl _plain
_plain:
  mov w0, #-1
  ret

// Two names for one address.
  .globl _first_name
  .globl _second_name
_first_name:
_second_name:
  mov w0, #-1
  ret

// A second way into a function that starts earlier: one frame, one unwind
// entry, two symbols.
  .globl _two_entries
  .globl _second_entry
_two_entries:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .alt_entry _second_entry
_second_entry:
  mov w0, #-1
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

// The first instruction is also read as data.
  .globl _word_is_read
_word_is_read:
  mov w0, #-1
  ret

_same_name:
  mov w0, #-1
  ret

// Real code can end in a call to a nonreturning function with no trap after
// it. The next atom is an independent, ordinarily callable dump hook.
  .globl _panic
_panic:
  brk #1
  .globl _calls_panic
_calls_panic:
  cbnz w0, 1f
  ret
1:bl _panic
  .globl _after_bl
_after_bl:
  mov w0, #-1
  ret

  .globl _calls_indirect
_calls_indirect:
  blr x8
  nop
  .globl _after_blr
_after_blr:
  mov w0, #-1
  ret

// A conditional branch into the post-call padding can arrive with the
// caller's frame still active. A separate linker atom is not enough.
  .globl _shares_frame
_shares_frame:
  stp x29, x30, [sp, #-16]!
  cbz w0, 1f
  cbz w1, 2f
  b _after_branch
2:bl _panic
1:nop
  .globl _after_branch
_after_branch:
  mov w0, #-1
  ldp x29, x30, [sp], #16
  ret

  .globl _split_caller
_split_caller:
  cbz w0, 1f
  ret
_split_tail:
  bl _panic
1:nop
  .globl _after_split
_after_split:
  mov w0, #-1
  ret

  .globl _pushes_frame
_pushes_frame:
  stp x29, x30, [sp, #-16]!
  bl _plain
  .alt_entry _restores_frame
  .globl _restores_frame
_restores_frame:
  mov w0, #-1
  ldp x29, x30, [sp], #16
  ret

  .section __DATA,__data
  .p2align 3
  .globl _object
_object:
  .quad 0
#endif

  .subsections_via_symbols
