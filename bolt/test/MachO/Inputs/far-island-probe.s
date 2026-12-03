  .text
  .p2align 2

## No CFI: keep this tail transfer in the input. Jump through the data pointer
## from main, not a symbol that the optimizer can resolve to the new copy.
  .globl _far_seed
_far_seed:
  mov x9, sp
  mov x10, #71
  stur x10, [sp, #-128]
  mov x10, #83
  stur x10, [sp, #-8]
  mov x16, #16
  mov x17, #17
  br x0

  .globl _far_tiny
_far_tiny:
  .cfi_startproc
  ret
  .cfi_endproc

## Adjacent to _far_tiny: even the smallest in-place long branch would
## overwrite this entry. Verify machine state before making any calls.
  .globl _far_probe
_far_probe:
  .cfi_startproc
  cmp x16, #16
  b.ne Lbad
  cmp x17, #17
  b.ne Lbad
  cmp sp, x9
  b.ne Lbad
  ldur x10, [sp, #-128]
  cmp x10, #71
  b.ne Lbad
  ldur x10, [sp, #-8]
  cmp x10, #83
  b.ne Lbad
  mov w0, #42
  ret
Lbad:
  mov w0, #0
  ret
  .cfi_endproc

## Move __LINKEDIT (and hence __BOLT) without padding the file on disk.
  .zerofill __DATA,__bss,_far_gap,200*1024*1024,4
  .subsections_via_symbols
