// A small stand-in for the ELF objects linked into an arm64 Mach-O image.
// No Darwin compiler or runtime is needed: this test inspects, not runs, it.
// The private functions don't get Mach-O symbol table entries. Leave a table
// of PC-relative references for the test reader to identify their linked VAs.
.macro routine name
  .globl \name
\name:
  ret
.endm
.text
routine __bolt_instr_setup
routine __bolt_instr_setup_for_forks
routine __bolt_instr_registration_failed
routine __bolt_instr_fini
routine __bolt_instr_dump

.section .rodata,"a",@progbits
.p2align 2
.ascii "BOLT hook oracle"
.long __bolt_instr_setup - .
.long __bolt_instr_setup_for_forks - .
.long __bolt_instr_registration_failed - .
.long __bolt_instr_fini - .
.long __bolt_instr_dump - .
.long __bolt_num_counters - .
.long __bolt_instr_locations - .
.long __bolt_ind_call_counter_func_pointer - .
.long __bolt_instr_linktime_address - .

// Initialized runtime data after the counters makes their zeros file-backed.
// Without it, the writer can leave them in the zero-fill tail instead.
.ifdef FILE_BACKED
.data
.byte 1
.endif
