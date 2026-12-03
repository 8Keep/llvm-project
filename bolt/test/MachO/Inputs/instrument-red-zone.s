## x0/x1/d0 reach the callee through the indirect-call handler. Keep input
## registers, SP, flags and red-zone slots live across a loop backedge.
## A cycle cannot be inferred from the instrumenter's spanning tree; a
## counter must run between the stores and loads, not just at function entry.
  .text
  .globl _red_leaf
  .p2align 2
_red_leaf:
  .cfi_startproc
  mov x9, sp
  mov x10, #71
  mov x11, #83
  stp x10, x11, [sp, #-16]
  stur x10, [sp, #-128]
  mov w14, #2
  cmp w0, #222
Lprobe:
  b.ne Lbad
  sub w14, w14, #1
  cbnz w14, Lprobe
  cmp sp, x9
  b.ne Lbad
  ldp x12, x13, [sp, #-16]
  cmp x12, x10
  b.ne Lbad
  cmp x13, x11
  b.ne Lbad
  ldur x12, [sp, #-128]
  cmp x12, x10
  b.ne Lbad
  fcvtzs w12, d0
  cmp w12, #7
  b.ne Lbad
  add w0, w0, w1
  ret
Lbad:
  mov w0, #-999
  ret
  .cfi_endproc
  .subsections_via_symbols
