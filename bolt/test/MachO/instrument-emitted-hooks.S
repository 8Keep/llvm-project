// Check the code and data dyld would enter, without running a Mach-O binary.
// Give LC_MAIN a name other than _main. Import _puts as well as the hook so
// a wrapper that takes the wrong stub or pointer can still look plausible.
// RUN: %clang %macho_cflags -c %S/Inputs/instrument-red-zone.s -o %t.leaf.o
// RUN: %clang %macho_cflags -c %s -o %t.exit.o
// RUN: %clang %macho_cflags -DREGISTER -c %s -o %t.cxa.o
// DEFINE: %{link} = %macho_lld_nopad -headerpad 0x8000 -e _entry %S/Inputs/instrument-exit-stub.tbd %t.leaf.o
// RUN: %{link} -no_fixup_chains %t.exit.o -o %t.exit
// RUN: %{link} -fixup_chains %t.cxa.o -o %t.cxa
// DEFINE: %{mc} = llvm-mc -triple=aarch64-linux-gnu -filetype=obj %S/Inputs/instrument-hook-runtime.s
// RUN: rm -f %t.zero.a %t.file.a
// RUN: %{mc} -o %t.zero.o && llvm-ar crs %t.zero.a %t.zero.o
// RUN: %{mc} --defsym=FILE_BACKED=1 -o %t.file.o && llvm-ar crs %t.file.a %t.file.o
// RUN: %macho_bolt %t.exit -instrument --runtime-instrumentation-lib=%t.zero.a \
// RUN:   --instrumentation-dump-function=_flush -o %t.exit.out
// RUN: %macho_bolt %t.cxa -instrument --runtime-instrumentation-lib=%t.file.a \
// RUN:   -skip-funcs=_entry -o %t.cxa.out
// DEFINE: %{inspect} = %python -B %S/Inputs/instrument-emitted-hooks.py llvm-objdump
// RUN: %{inspect} %t.exit %t.exit.out exit > %t.exit.dis
// RUN: FileCheck %s --check-prefixes=HOOK,EXIT < %t.exit.dis
// RUN: %{inspect} %t.cxa %t.cxa.out cxa > %t.cxa.dis
// RUN: FileCheck %s --check-prefixes=HOOK,CXA < %t.cxa.dis

// Save the dyld arguments across runtime calls. On a successful registration,
// tail-enter the program with the original frame and no second finalizer. On
// failure (or without an import), call the entry, finalize once, return status.
// HOOK-LABEL: startup:
// HOOK-NEXT:  sub sp, sp, #96
// HOOK-NEXT:  stp x29, x30, [sp, #80]
// HOOK-NEXT:  add x29, sp, #80
// HOOK-NEXT:  stp x0, x1, [sp]
// HOOK-NEXT:  stp x2, x3, [sp, #16]
// HOOK-NEXT:  stp x4, x5, [sp, #32]
// HOOK-NEXT:  stp x6, x7, [sp, #48]
// HOOK-NEXT:  str x8, [sp, #64]
// EXIT-NEXT:  bl fork_setup
// CXA-NEXT:   bl setup
// CXA-NEXT:   address x0, fini
// CXA-NEXT:   mov x1, #0
// CXA-NEXT:   address x2, header
// CXA-NEXT:   bl cxa_atexit_stub
// CXA-NEXT:   cbnz w0, failed
// CXA-NEXT:   ldp x0, x1, [sp]
// CXA-NEXT:   ldp x2, x3, [sp, #16]
// CXA-NEXT:   ldp x4, x5, [sp, #32]
// CXA-NEXT:   ldp x6, x7, [sp, #48]
// CXA-NEXT:   ldr x8, [sp, #64]
// CXA-NEXT:   ldp x29, x30, [sp, #80]
// CXA-NEXT:   add sp, sp, #96
// CXA-NEXT:   b entry
// CXA-NEXT:   bl registration_failed
// HOOK-NEXT:  ldp x0, x1, [sp]
// HOOK-NEXT:  ldp x2, x3, [sp, #16]
// HOOK-NEXT:  ldp x4, x5, [sp, #32]
// HOOK-NEXT:  ldp x6, x7, [sp, #48]
// HOOK-NEXT:  ldr x8, [sp, #64]
// HOOK-NEXT:  bl entry
// HOOK-NEXT:  str x0, [sp]
// HOOK-NEXT:  bl fini
// HOOK-NEXT:  ldr x0, [sp]
// HOOK-NEXT:  ldp x29, x30, [sp, #80]
// HOOK-NEXT:  add sp, sp, #96
// HOOK-NEXT:  ret

// The unwind table describes the stack at every instruction of the startup
// code: nothing at the first one and at one that leaves the code, the frame
// of 96 bytes at the two instructions that make the frame record and at an
// instruction that removes the frame, the frame record between them. The
// code that follows the branch to the entry has the frame record again.
// HOOK-LABEL: unwind entries of startup:
// EXIT-NEXT:  +0: no frame record, stack of 0 bytes
// EXIT-NEXT:  +4: no frame record, stack of 96 bytes
// EXIT-NEXT:  +12: frame record
// EXIT-NEXT:  +76: no frame record, stack of 96 bytes
// EXIT-NEXT:  +80: no frame record, stack of 0 bytes
// CXA-NEXT:   +0: no frame record, stack of 0 bytes
// CXA-NEXT:   +4: no frame record, stack of 96 bytes
// CXA-NEXT:   +12: frame record
// CXA-NEXT:   +84: no frame record, stack of 96 bytes
// CXA-NEXT:   +88: no frame record, stack of 0 bytes
// CXA-NEXT:   +92: frame record
// CXA-NEXT:   +136: no frame record, stack of 96 bytes
// CXA-NEXT:   +140: no frame record, stack of 0 bytes

// The exit wrapper keeps the status and caller's frame through fini. It must
// load the slot bound to exit(), not jump back into the patched stub. The
// manual hook instead tail-calls dump, so its result goes back to the caller.
// EXIT-LABEL: exit wrapper:
// EXIT-NEXT:  sub sp, sp, #32
// EXIT-NEXT:  stp x29, x30, [sp, #16]
// EXIT-NEXT:  add x29, sp, #16
// EXIT-NEXT:  str x0, [sp]
// EXIT-NEXT:  bl fini
// EXIT-NEXT:  ldr x0, [sp]
// EXIT-NEXT:  ldp x29, x30, [sp, #16]
// EXIT-NEXT:  add sp, sp, #32
// EXIT-NEXT:  load x16, exit_slot
// EXIT-NEXT:  br x16
// EXIT-LABEL: manual wrapper:
// EXIT-NEXT:  b dump

// Before setup the handler pointer is null. The guarded indirect call must
// return to the original call, without disturbing the arguments or LR.
// EXIT-LABEL: entry:
// EXIT:       stp x0, x30, [sp, #-144]!
// EXIT:       address x8, indirect_handler
// EXIT-NEXT:  blr x8
// EXIT-NEXT:  ldr x8, [sp], #16
// EXIT-NEXT:  ldp x0, x30, [sp], #144
// EXIT-NEXT:  blr x8
// EXIT-NEXT:  bl flush
// EXIT-LABEL: indirect handler:
// EXIT-NEXT:  address x0, handler_ptr
// EXIT-NEXT:  ldar x0, [x0]
// EXIT-NEXT:  cbz x0, return_to_caller
// EXIT-NEXT:  str x30, [sp, #-16]!
// EXIT-NEXT:  blr x0
// EXIT-NEXT:  ldr x30, [sp], #16
// EXIT-NEXT:  b return_to_caller

// Follow an actual counter update while the leaf's red zone is live. Its
// address has to be one of the eight-byte slots in the runtime's array.
// HOOK-LABEL: red-zone leaf:
// HOOK:       stur x10, [sp, #-128]
// HOOK:       stp x0, x1, [sp, #-144]!
// HOOK-NEXT:  address x0, counter
// HOOK-NEXT:  mov x1, #1
// HOOK-NEXT:  stadd x1, [x0]
// HOOK-NEXT:  ldp x0, x1, [sp], #144
// HOOK:       ldur x12, [sp, #-128]

.text
.globl _entry
_entry:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w29, -16
  .cfi_offset w30, -8
  adrp x8, _red_leaf@PAGE
  add x8, x8, _red_leaf@PAGEOFF
  blr x8
  bl _flush
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

.globl _flush
_flush:
  .cfi_startproc
  mov w0, #-1
  ret
  .cfi_endproc

.globl _imports
_imports:
  .cfi_startproc
  cbz x0, Lputs
#ifdef REGISTER
  b ___cxa_atexit
#else
  b _exit
#endif
Lputs:
  b _puts
  .cfi_endproc
.subsections_via_symbols
