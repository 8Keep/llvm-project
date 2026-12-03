;; Check that llvm-bolt reports an error for an image with tables that a
;; language runtime uses to find out about the code at an address: BOLT cannot
;; update them. The stack map is the one that LLVM emits for
;; llvm.experimental.stackmap. The table of the Go runtime is a section that
;; has its name: the tests have no Go toolchain.

; RUN: split-file %s %t
; RUN: llc -mtriple=arm64-apple-macos13 -filetype=obj %t/stackmap.ll \
; RUN:   -o %t/stackmap.o
; RUN: %macho_lld %t/stackmap.o -o %t/stackmap.exe
; RUN: llvm-objdump --macho --section-headers %t/stackmap.exe \
; RUN:   | FileCheck %s --check-prefix=SECTION
; RUN: rm -f %t/stackmap.bolt %t/go.bolt
; RUN: not llvm-bolt %t/stackmap.exe -o %t/stackmap.bolt 2>&1 \
; RUN:   | FileCheck %s --check-prefix=STACKMAPS
; RUN: not ls %t/stackmap.bolt
; RUN: llc -mtriple=arm64-apple-macos13 -filetype=obj %t/go.ll -o %t/go.o
; RUN: %macho_lld %t/go.o -o %t/go.exe
; RUN: not llvm-bolt %t/go.exe -o %t/go.bolt 2>&1 \
; RUN:   | FileCheck %s --check-prefix=GO
; RUN: not ls %t/go.bolt

; SECTION:   __llvm_stackmaps
; STACKMAPS: BOLT-ERROR: the input has stack maps, which describe code by its address
; GO:        BOLT-ERROR: the input has tables of the Go runtime, which describe code by its address

;--- stackmap.ll
declare void @llvm.experimental.stackmap(i64, i32, ...)

define i32 @main() {
entry:
  call void (i64, i32, ...) @llvm.experimental.stackmap(i64 1, i32 0)
  ret i32 0
}

;--- go.ll
@pclntab = global i64 0, section "__DATA,__gopclntab"

define i32 @main() {
entry:
  ret i32 0
}
