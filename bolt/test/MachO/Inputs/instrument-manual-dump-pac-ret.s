## The output of clang for
##   bolt/test/MachO/instrument-manual-dump-pac-ret.c
## checked in so that the test does not depend on the unwind information
## that its compiler writes for a function that signs its return address.
## Do not edit; write it again with clang 24 (LLVM f7fe6f1a86f3) or later:
##   clang --target=arm64-apple-macos13 -O2 -mbranch-protection=pac-ret -S

	.build_version macos, 13, 0
	.section	__TEXT,__text,regular,pure_instructions
	.globl	_work                           ; -- Begin function work
	.p2align	2
_work:                                  ; @work
	.cfi_startproc
; %bb.0:                                ; %entry
	paciasp
	sub	sp, sp, #32
	stp	x29, x30, [sp, #16]             ; 16-byte Folded Spill
	add	x29, sp, #16
	.cfi_def_cfa w29, 16
	.cfi_offset w30, -8
	.cfi_offset w29, -16
                                        ; kill: def $w0 killed $w0 def $x0
	str	x0, [sp]
Lloh0:
	adrp	x0, l_.str@PAGE
Lloh1:
	add	x0, x0, l_.str@PAGEOFF
	bl	_printf
	add	w0, w0, #1
	ldp	x29, x30, [sp, #16]             ; 16-byte Folded Reload
	add	sp, sp, #32
	retaa
	.loh AdrpAdd	Lloh0, Lloh1
	.cfi_endproc
                                        ; -- End function
	.globl	___llvm_profile_write_file      ; -- Begin function __llvm_profile_write_file
	.weak_definition	___llvm_profile_write_file
	.p2align	2
___llvm_profile_write_file:             ; @__llvm_profile_write_file
	.cfi_startproc
; %bb.0:                                ; %entry
	mov	w0, #-1                         ; =0xffffffff
	ret
	.cfi_endproc
                                        ; -- End function
	.globl	_main                           ; -- Begin function main
	.p2align	2
_main:                                  ; @main
	.cfi_startproc
; %bb.0:                                ; %entry
	paciasp
	stp	x20, x19, [sp, #-32]!           ; 16-byte Folded Spill
	stp	x29, x30, [sp, #16]             ; 16-byte Folded Spill
	add	x29, sp, #16
	.cfi_def_cfa w29, 16
	.cfi_offset w30, -8
	.cfi_offset w29, -16
	.cfi_offset w19, -24
	.cfi_offset w20, -32
	bl	_work
	mov	x19, x0
	bl	___llvm_profile_write_file
	cmp	w19, #3
	cset	w0, ne
	ldp	x29, x30, [sp, #16]             ; 16-byte Folded Reload
	ldp	x20, x19, [sp], #32             ; 16-byte Folded Reload
	retaa
	.cfi_endproc
                                        ; -- End function
	.section	__TEXT,__cstring,cstring_literals
l_.str:                                 ; @.str
	.asciz	"%d\n"

.subsections_via_symbols
