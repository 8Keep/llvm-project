## The output of clang for
##   bolt/test/MachO/pac-ret.c
## checked in so that the test does not depend on the unwind information
## that its compiler writes for a function that signs its return address.
## Do not edit; write it again with clang 24 (LLVM f7fe6f1a86f3) or later:
##   clang --target=arm64-apple-macos13 -O2 -mbranch-protection=pac-ret+b-key -S

	.build_version macos, 13, 0
	.section	__TEXT,__text,regular,pure_instructions
	.globl	_leaf                           ; -- Begin function leaf
	.p2align	2
_leaf:                                  ; @leaf
	.cfi_startproc
; %bb.0:                                ; %entry
	add	w0, w0, #1
	ret
	.cfi_endproc
                                        ; -- End function
	.globl	_calls                          ; -- Begin function calls
	.p2align	2
_calls:                                 ; @calls
	.cfi_startproc
; %bb.0:                                ; %entry
	pacibsp
	stp	x29, x30, [sp, #-16]!           ; 16-byte Folded Spill
	mov	x29, sp
	.cfi_def_cfa w29, 16
	.cfi_offset w30, -8
	.cfi_offset w29, -16
	bl	_leaf
	add	w0, w0, #2
	ldp	x29, x30, [sp], #16             ; 16-byte Folded Reload
	retab
	.cfi_endproc
                                        ; -- End function
	.globl	_main                           ; -- Begin function main
	.p2align	2
_main:                                  ; @main
	.cfi_startproc
; %bb.0:                                ; %entry
	pacibsp
	sub	sp, sp, #32
	stp	x29, x30, [sp, #16]             ; 16-byte Folded Spill
	add	x29, sp, #16
	.cfi_def_cfa w29, 16
	.cfi_offset w30, -8
	.cfi_offset w29, -16
	bl	_calls
                                        ; kill: def $w0 killed $w0 def $x0
	str	x0, [sp]
Lloh0:
	adrp	x0, l_.str@PAGE
Lloh1:
	add	x0, x0, l_.str@PAGEOFF
	bl	_printf
	mov	w0, #0                          ; =0x0
	ldp	x29, x30, [sp, #16]             ; 16-byte Folded Reload
	add	sp, sp, #32
	retab
	.loh AdrpAdd	Lloh0, Lloh1
	.cfi_endproc
                                        ; -- End function
	.section	__TEXT,__cstring,cstring_literals
l_.str:                                 ; @.str
	.asciz	"%d\n"

.subsections_via_symbols
