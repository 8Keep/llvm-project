// A TBZ at the end of its forward range. Aligning the loop to 16 bytes
// adds 12 bytes between the branch and its target. Keep this in sync
// with the offsets in align-stub.fdata.
  .text
  .p2align 4
  .globl _main
#ifdef __ELF__
  .type _main, %function
#endif
_main:
  .cfi_startproc
  tbz w0, #0, Lend
Lloop:
  .rept 8188
    add x1, x1, #1
  .endr
  cmp x1, #100
  b.lo Lloop
Lend:
  mov w0, #0
  ret
  .cfi_endproc
#ifdef __ELF__
  .size _main, .-_main
  .reloc 0, R_AARCH64_NONE
#endif
