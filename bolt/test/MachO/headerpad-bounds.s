## Check the bounds that llvm-bolt computes the room after the load
## commands for all functions from, which -v=2 prints.

# REQUIRES: bolt-runtime-darwin-arm64

## The new code of the three functions, of 24, 8 and 20 bytes: twice their
## size and 256 bytes each, 16 bytes for each of their six blocks, and 8
## bytes for each of two calls and two branches. It ends after a landing
## of 8 bytes for each function and one more, 64 bytes of padding, and 16
## pages. A link moves it by a page for each of three segments and a new
## one, and by the alignments of two sections, farther than the room. The
## unwind table has the two entries of the input, two for each function
## and 16 more, of 8 bytes each: 28 bytes, 130 encodings and personality
## routines, three entries of 12 bytes for the index and the header of the
## page, and the entries.
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad %t.o -headerpad 0x40 -o %t.exe
# RUN: not %macho_bolt %t.exe -o %t.out --lite=0 -v=2 2>&1 \
# RUN:   | FileCheck %s --check-prefixes=NEAR,NEAR-ROOM
# NEAR: BOLT-INFO: bounds of the room for all functions: 3 entries, 0 of them of functions that are skipped because a branch could need a stub; new code of 1000 bytes that ends at 0x100044448; relinking may move the code up to 65544 bytes farther than the requested padding; an unwind table of 776 bytes with 24 entries and 0 exception tables; branch islands of 0 bytes{{$}}

## The room: 72 bytes for the load command of the segment, 80 for the
## header of its section, 16 for the command of a signature, and the table
## with 16 bytes more, because the table of this image is not after the
## load commands.
# NEAR-ROOM: {{^}}BOLT-ERROR: 'Mach-O layout': no room for the section header of the new code. Link the input with -Wl,-headerpad,0x3c0 to make room for all functions, or pass

## The same program with its code out of the reach of a branch from the new
## code: a branch island of 16 bytes for every entry, and the 256 bytes that the
## bank of the islands keeps free. The image has one more segment, with a
## section that is aligned to 16 bytes.
# RUN: %clang %macho_cflags -Wa,-defsym,FAR=1 -c %s -o %t.far.o
# RUN: %macho_lld_nopad %t.far.o -headerpad 0x40 -o %t.far
# RUN: not %macho_bolt %t.far -o %t.out --lite=0 -v=2 2>&1 \
# RUN:   | FileCheck %s --check-prefixes=FAR,FAR-ROOM
# FAR: BOLT-INFO: bounds of the room for all functions: 3 entries, 0 of them of functions that are skipped because a branch could need a stub; new code of 1000 bytes that ends at 0x10c844448; relinking may move the code up to 81944 bytes farther than the requested padding; an unwind table of 776 bytes with 24 entries and 0 exception tables; branch islands of 304 bytes{{$}}

## The islands, and 80 bytes for the header of their section.
# FAR-ROOM: {{^}}BOLT-ERROR: 'Mach-O layout': no room for the section header of the new code. Link the input with -Wl,-headerpad,0x540 to make room for all functions, or pass

## An image in which a branch reaches the end of the new code from the
## code, and does not reach it if a link moves the new code as far as it
## can: the room has the islands.
# RUN: %clang %macho_cflags -Wa,-defsym,EDGE=1 -c %s -o %t.edge.o
# RUN: %macho_lld_nopad %t.edge.o -headerpad 0x40 -o %t.edge
# RUN: not %macho_bolt %t.edge -o %t.out --lite=0 -v=2 2>&1 \
# RUN:   | FileCheck %s --check-prefix=EDGE
# EDGE: BOLT-INFO: bounds of the room for all functions: 3 entries, 0 of them of functions that are skipped because a branch could need a stub; new code of 1000 bytes that ends at 0x107ff4448; relinking may move the code up to 81944 bytes farther than the requested padding; an unwind table of 776 bytes with 24 entries and 0 exception tables; branch islands of 304 bytes{{$}}

## The same program in an image that takes 16 KiB less than the address
## space that llvm-bolt accepts: the message that names the room says that
## the room can make the image too large.
# RUN: %clang %macho_cflags -Wa,-defsym,HUGE=1 -c %s -o %t.huge.o
# RUN: %macho_lld_nopad %t.huge.o -headerpad 0x40 -o %t.huge
# RUN: not %macho_bolt %t.huge -o %t.out --lite=0 2>&1 \
# RUN:   | FileCheck %s --check-prefix=HUGE
# HUGE: {{^}}BOLT-ERROR: 'Mach-O layout': no room for the section header of the new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; the segments of the image can then take more address space than llvm-bolt accepts, and less room can be enough. Pass --macho-allow-sectionless

## A run that instruments: larger functions, four functions more, each with
## an exception table for all that is known, and eight entries of the
## unwind table more for the code that calls the runtime.
# RUN: not %macho_bolt %t.far -o %t.out -instrument \
# RUN:   --instrumentation-file=%t.fdata -v=2 2>&1 \
# RUN:   | FileCheck %s --check-prefix=INSTRUMENT
## The size of the code of the runtime library is in the bound of the end
## of the new code: what the code sections of the members of its archive
## take. 64 KiB more with a member that has that much more code, also in a
## thin archive, whose members are files of their own. Data of the library
## is not before the new code and does not count.
# RUN: %clang %macho_cflags -Wa,-defsym,RUNTIME=16 -c %s -o %t.rt0.o
# RUN: %clang %macho_cflags -Wa,-defsym,RUNTIME=65552 -c %s -o %t.rt1.o
# RUN: %clang %macho_cflags -Wa,-defsym,RUNTIME=16 \
# RUN:   -Wa,-defsym,RUNTIME_DATA=65536 -c %s -o %t.rt2.o
# RUN: rm -f %t.rt0.a %t.rt1.a %t.rt2.a %t.thin.a
# RUN: llvm-ar crs %t.rt0.a %t.rt0.o
# RUN: llvm-ar crs %t.rt1.a %t.rt1.o
# RUN: llvm-ar crs %t.rt2.a %t.rt2.o
# RUN: llvm-ar crsT %t.thin.a %t.rt1.o
# DEFINE: %{instrument} = not %macho_bolt %t.far -o %t.out -instrument -v=2 \
# DEFINE:   --instrumentation-file=%t.fdata
# RUN: %{instrument} --runtime-instrumentation-lib=%t.rt0.a > %t.rt.log 2>&1
# RUN: %{instrument} --runtime-instrumentation-lib=%t.rt1.a >> %t.rt.log 2>&1
# RUN: %{instrument} --runtime-instrumentation-lib=%t.thin.a >> %t.rt.log 2>&1
# RUN: %{instrument} --runtime-instrumentation-lib=%t.rt2.a >> %t.rt.log 2>&1
# RUN: FileCheck %s --check-prefix=RUNTIME < %t.rt.log
# RUNTIME: BOLT-INFO: bounds of the room for all functions: {{.*}} that ends at 0x[[#%x,END:]];
# RUNTIME: BOLT-INFO: bounds of the room for all functions: {{.*}} that ends at 0x[[#%x,END+65536]];
# RUNTIME: BOLT-INFO: bounds of the room for all functions: {{.*}} that ends at 0x[[#%x,END+65536]];
# RUNTIME: BOLT-INFO: bounds of the room for all functions: {{.*}} that ends at 0x[[#%x,END]];

## A runtime library that does not exist changes nothing in the messages
## about room, which come first.
# RUN: %{instrument} --runtime-instrumentation-lib=%t.none.a 2>&1 \
# RUN:   | FileCheck %s --check-prefix=MISSING
# MISSING: {{^}}BOLT-ERROR: 'Mach-O layout': not enough room for the __BOLT and __BOLT_DATA segment commands:
# INSTRUMENT: BOLT-INFO: bounds of the room for all functions: 3 entries, 0 of them of functions that are skipped because a branch could need a stub; new code of {{[0-9]+}} bytes that ends at 0x10c8{{[0-9a-f]+}}; relinking may move the code up to 81944 bytes farther than the requested padding; an unwind table of 936 bytes with 40 entries and 4 exception tables; branch islands of 304 bytes{{$}}

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _leaf
  bl _branches
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .globl _leaf
  .p2align 2
_leaf:
  .cfi_startproc
  mov w0, #1
  ret
  .cfi_endproc

  .globl _branches
  .p2align 2
_branches:
  .cfi_startproc
  cbz w0, Lzero
  mov w0, #2
  b Ldone
Lzero:
  mov w0, #3
Ldone:
  ret
  .cfi_endproc

.ifdef FAR
  .zerofill __DATA,__bss,_gap,200*1024*1024,4
.endif
.ifdef EDGE
  .zerofill __DATA,__bss,_gap,0x7fb0000,4
.endif
.ifdef HUGE
  .zerofill __DATA,__bss,_gap,0x6fff8000,4
.endif
.ifdef RUNTIME
  .text
  .space RUNTIME
.endif
.ifdef RUNTIME_DATA
  .zerofill __DATA,__bss,_runtime_gap,RUNTIME_DATA,4
.endif

.subsections_via_symbols
