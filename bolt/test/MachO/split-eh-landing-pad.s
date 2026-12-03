## Check the exception table of a cold fragment that starts with a landing pad
## which another landing pad of the function branches to. The exception table
## of a fragment has the offsets of landing pads from the start of the
## fragment, and offset zero stands for no landing pad, so the code of a
## fragment that starts with a landing pad is preceded by padding.
##
## In f, the landing pad of the call to callee is a branch to the landing pad
## of the throw, which runs the destructor of a local variable. The profile
## has the call but not the throw, so the two landing pads and the throw go
## to the cold fragment, in this order. The call gets a landing pad in the hot
## fragment that branches to the cold one, and the branch between the two
## original landing pads is removed: the fragment starts with an empty block
## followed by the landing pad of the throw.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld -lc++abi %t.o -o %t.exe
# RUN: echo "no_lbr cycles" > %t.fdata
# RUN: echo "1 __Z1fi 0 100" >> %t.fdata
# RUN: echo "1 __Z1fi 10 100" >> %t.fdata
# RUN: echo "1 __Z1fi 14 100" >> %t.fdata
# RUN: echo "1 __Z6calleei 0 100" >> %t.fdata
# RUN: echo "1 _main 0 100" >> %t.fdata
# RUN: llvm-bolt %t.exe -o %t.bolt --data %t.fdata --split-functions \
# RUN:   --split-eh | FileCheck %s --check-prefix=BOLT
# RUN: llvm-objdump -D -j __text --no-show-raw-insn %t.bolt | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}

# BOLT: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

## The landing pad of the throw is not the first instruction of the fragment.
## The section of the new code also has the exception tables and is not
## marked as instructions only, so it takes -D to disassemble it.
# CHECK:      <__Z1fi.cold.0>:
# CHECK-NEXT:   udf
# CHECK-NEXT:   adrp x8, {{.*}} <_cleanups>

## The destructor runs for the three calls that return, for the throw of f, and
## for the exception of callee, which enters the cold fragment from the
## landing pad in the hot fragment.
# OUTPUT: r=1109 cleanups=5

	.build_version macos, 13, 0
	.section	__TEXT,__text,regular,pure_instructions
	.globl	__Z6calleei
	.p2align	2
## int callee(int x) { if (x == 7) throw 7; return x + 1; }
__Z6calleei:
	.cfi_startproc
	cmp	w0, #7
	b.eq	LBB0_2
	add	w0, w0, #1
	ret
LBB0_2:
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	.cfi_def_cfa w29, 16
	.cfi_offset w30, -8
	.cfi_offset w29, -16
	mov	w0, #4
	bl	___cxa_allocate_exception
	mov	w8, #7
	str	w8, [x0]
	adrp	x1, __ZTIi@GOTPAGE
	ldr	x1, [x1, __ZTIi@GOTPAGEOFF]
	mov	x2, #0
	bl	___cxa_throw
	.cfi_endproc
	.globl	__Z1fi
	.p2align	2
## int f(int x) { Guard g; if (x <= 0) throw 1; return callee(x); }
## The destructor of Guard increments cleanups.
__Z1fi:
Lfunc_begin0:
	.cfi_startproc
	.cfi_personality 155, ___gxx_personality_v0
	.cfi_lsda 16, Lexception0
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	.cfi_def_cfa w29, 16
	.cfi_offset w30, -8
	.cfi_offset w29, -16
	cmp	w0, #0
	b.le	LBB1_3
Ltmp0:
	bl	__Z6calleei
Ltmp1:
	adrp	x8, _cleanups@PAGE
	ldr	w9, [x8, _cleanups@PAGEOFF]
	add	w9, w9, #1
	str	w9, [x8, _cleanups@PAGEOFF]
	ldp	x29, x30, [sp], #16
	ret
## The landing pad of the call to callee: a branch to the landing pad of the
## throw below.
Lpad1:
	b	Ltmp4
LBB1_5:
Ltmp4:
	adrp	x8, _cleanups@PAGE
	ldr	w9, [x8, _cleanups@PAGEOFF]
	add	w9, w9, #1
	str	w9, [x8, _cleanups@PAGEOFF]
	bl	__Unwind_Resume
## if (x <= 0) throw 1;
LBB1_3:
	mov	w0, #4
	bl	___cxa_allocate_exception
	mov	w8, #1
	str	w8, [x0]
Ltmp2:
	adrp	x1, __ZTIi@GOTPAGE
	ldr	x1, [x1, __ZTIi@GOTPAGEOFF]
	mov	x2, #0
	bl	___cxa_throw
Ltmp3:
	brk	#0x1
Lfunc_end0:
	.cfi_endproc
	.section	__TEXT,__gcc_except_tab
	.p2align	2, 0x0
GCC_except_table1:
Lexception0:
	.byte	255
	.byte	255
	.byte	1
	.uleb128 Lcst_end0-Lcst_begin0
Lcst_begin0:
	.uleb128 Ltmp0-Lfunc_begin0
	.uleb128 Ltmp1-Ltmp0
	.uleb128 Lpad1-Lfunc_begin0
	.byte	0
	.uleb128 Ltmp1-Lfunc_begin0
	.uleb128 Ltmp2-Ltmp1
	.byte	0
	.byte	0
	.uleb128 Ltmp2-Lfunc_begin0
	.uleb128 Ltmp3-Ltmp2
	.uleb128 Ltmp4-Lfunc_begin0
	.byte	0
	.uleb128 Ltmp3-Lfunc_begin0
	.uleb128 Lfunc_end0-Ltmp3
	.byte	0
	.byte	0
Lcst_end0:
	.p2align	2, 0x0
	.section	__TEXT,__text,regular,pure_instructions
	.globl	_main
	.p2align	2
## f(1) + f(2) + f(3), then f(0) and f(7), each in a try block that catches
## the int. callee throws for 7.
_main:
Lfunc_begin1:
	.cfi_startproc
	.cfi_personality 155, ___gxx_personality_v0
	.cfi_lsda 16, Lexception1
	sub	sp, sp, #48
	stp	x20, x19, [sp, #16]
	stp	x29, x30, [sp, #32]
	add	x29, sp, #32
	.cfi_def_cfa w29, 16
	.cfi_offset w30, -8
	.cfi_offset w29, -16
	.cfi_offset w19, -24
	.cfi_offset w20, -32
	mov	w0, #1
	bl	__Z1fi
	mov	x19, x0
	mov	w0, #2
	bl	__Z1fi
	add	w19, w0, w19
	mov	w0, #3
	bl	__Z1fi
	add	w19, w0, w19
Ltmp5:
	mov	w0, #0
	bl	__Z1fi
Ltmp6:
LBB2_1:
Ltmp8:
	mov	w0, #7
	bl	__Z1fi
Ltmp9:
LBB2_2:
	adrp	x20, _cleanups@PAGE
	ldr	w8, [x20, _cleanups@PAGEOFF]
	stp	x19, x8, [sp]
	adrp	x0, l_.str@PAGE
	add	x0, x0, l_.str@PAGEOFF
	bl	_printf
	cmp	w19, #1109
	ldr	w8, [x20, _cleanups@PAGEOFF]
	ccmp	w8, #5, #0, eq
	cset	w0, ne
	ldp	x29, x30, [sp, #32]
	ldp	x20, x19, [sp, #16]
	add	sp, sp, #48
	ret
LBB2_3:
Ltmp10:
	cmp	w1, #1
	b.ne	LBB2_7
	bl	___cxa_begin_catch
	add	w19, w19, #1000
	bl	___cxa_end_catch
	b	LBB2_2
LBB2_5:
Ltmp7:
	cmp	w1, #1
	b.ne	LBB2_7
	bl	___cxa_begin_catch
	add	w19, w19, #100
	bl	___cxa_end_catch
	b	LBB2_1
LBB2_7:
	bl	__Unwind_Resume
Lfunc_end1:
	.cfi_endproc
	.section	__TEXT,__gcc_except_tab
	.p2align	2, 0x0
GCC_except_table2:
Lexception1:
	.byte	255
	.byte	155
	.uleb128 Lttbase0-Lttbaseref0
Lttbaseref0:
	.byte	1
	.uleb128 Lcst_end1-Lcst_begin1
Lcst_begin1:
	.uleb128 Lfunc_begin1-Lfunc_begin1
	.uleb128 Ltmp5-Lfunc_begin1
	.byte	0
	.byte	0
	.uleb128 Ltmp5-Lfunc_begin1
	.uleb128 Ltmp6-Ltmp5
	.uleb128 Ltmp7-Lfunc_begin1
	.byte	3
	.uleb128 Ltmp8-Lfunc_begin1
	.uleb128 Ltmp9-Ltmp8
	.uleb128 Ltmp10-Lfunc_begin1
	.byte	3
	.uleb128 Ltmp9-Lfunc_begin1
	.uleb128 Lfunc_end1-Ltmp9
	.byte	0
	.byte	0
Lcst_end1:
	.byte	0
	.byte	0
	.byte	1
	.byte	125
	.p2align	2, 0x0
Ltmp11:
	.long	__ZTIi@GOT-Ltmp11
Lttbase0:
	.p2align	2, 0x0
	.globl	_cleanups
.zerofill __DATA,__common,_cleanups,4,2
	.section	__TEXT,__cstring,cstring_literals
l_.str:
	.asciz	"r=%d cleanups=%d\n"
.subsections_via_symbols
