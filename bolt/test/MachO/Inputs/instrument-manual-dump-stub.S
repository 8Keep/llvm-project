// The eight-byte weak function, as found in a program built without the
// profiling runtime: no frame, no unwind information, nothing but the result.
// It is packed between two other functions, so there is no padding to use.
//
//   -DHOOK_EXPORTED  keep the weak definition in the export trie

  .section __TEXT,__text,regular,pure_instructions
  .p2align 2
  .globl _manual_dump_before
_manual_dump_before:
  mov w0, #11
  ret

  .globl ___llvm_profile_write_file
  .weak_definition ___llvm_profile_write_file
#ifndef HOOK_EXPORTED
  .private_extern ___llvm_profile_write_file
#endif
___llvm_profile_write_file:
  mov w0, #-1
  ret

  .globl _manual_dump_after
_manual_dump_after:
  mov w0, #22
  ret

  .section __DATA,__data
  .p2align 2
  .globl _manual_dump_effects
_manual_dump_effects:
  .long 0

  .section __TEXT,__const
  .p2align 2
  .globl _manual_dump_has_effects
_manual_dump_has_effects:
  .long 0

  .subsections_via_symbols
