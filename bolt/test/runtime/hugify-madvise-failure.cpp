// Linux rejects a misaligned address with EINVAL. Check that hugify reports
// the raw syscall error and returns to its caller.
//
// REQUIRES: system-linux, bolt-runtime, target={{(x86_64|aarch64|arm64)-.*}}
//
// Compile the helper directly so we can pass an unaligned address. Discard
// the startup code that references symbols provided by llvm-bolt.
// RUN: mkdir -p %t.dir
// RUN: touch %t.dir/config.h
// RUN: %clangxx %cxxflags -I%t.dir -ffunction-sections -Wl,--gc-sections \
// RUN:   %s -o %t.exe
// RUN: %t.exe 2> %t.err
// RUN: FileCheck %s < %t.err
// CHECK: [hugify] MADV_HUGEPAGE failed with errno 22

#include "../../runtime/hugify.cpp"

int main() {
  alignas(2) uint8_t Bytes[2];
  adviseHugePages(Bytes + 1, 1);
  return 0;
}
