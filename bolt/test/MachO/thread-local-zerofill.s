## Check that llvm-bolt treats the section of the thread-local variables without
## initial values of an arm64 Mach-O image (__DATA,__thread_bss, of the type
## S_THREAD_LOCAL_ZEROFILL) as a section without bytes in the file, like the
## other zero-fill sections. The header of such a section has the file offset 0:
## the first bytes of the file are not its contents.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump --macho --private-headers %t.exe \
# RUN:   | FileCheck %s --check-prefix=SECTION
# RUN: llvm-bolt %t.exe -o /dev/null --print-sections | FileCheck %s

# SECTION:      sectname __thread_bss
# SECTION-NEXT: segname __DATA
# SECTION:      offset 0
# SECTION:      type S_THREAD_LOCAL_ZEROFILL
# SECTION:      sectname __bss
# SECTION-NEXT: segname __DATA
# SECTION:      offset 0
# SECTION:      type S_ZEROFILL

# CHECK: BOLT-INFO: __DATA,__thread_bss, 0x{{[0-9a-f]+}}, 64 (0x0, 0), data = 0x0, output data = 0x0 (allocatable) (virtual)
# CHECK: BOLT-INFO: __DATA,__bss, 0x{{[0-9a-f]+}}, 64 (0x0, 0), data = 0x0, output data = 0x0 (allocatable) (virtual)

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc

  .tbss _thread_zeros$tlv$init, 64, 3
  .zerofill __DATA,__bss,_zeros,64,3
