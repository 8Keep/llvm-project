## 200 MiB of zero-fill after __DATA: __LINKEDIT, and with it the segments that
## BOLT adds, are out of the reach of a direct branch from the code and the
## stubs of the input. Nothing of it is in the file.
##
## The object also has a function with unwind information, which nothing
## calls. Without it the last symbol of the text would have no unwind entry
## (the assembler's ltmp0 of an empty __text), for which ld64.lld ends the
## unwind table with a row at the address of its own end marker. Reading that
## table is not what this input is for.
  .text
  .globl _exit_stub_gap_code
  .p2align 2
_exit_stub_gap_code:
  .cfi_startproc
  ret
  .cfi_endproc

  .zerofill __DATA,__bss,_exit_stub_gap,200*1024*1024,4
  .no_dead_strip _exit_stub_gap
  .subsections_via_symbols
