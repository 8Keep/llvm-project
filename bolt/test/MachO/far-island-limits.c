// Check two limits of the branch islands with 193 functions whose copies are
// out of reach of a branch from their original code.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %clang %macho_cflags -O2 -fno-unwind-tables \
// RUN:   -fno-asynchronous-unwind-tables -c %s -o %t.notable.o

// An input without an unwind table gets no branch island. BOLT writes its
// output without a section of islands, and no entry is redirected.
// RUN: %macho_lld %t.notable.o -o %t.notable
// RUN: llvm-readobj --sections %t.notable \
// RUN:   | FileCheck %s --check-prefix=NOTABLE-SECTIONS
// RUN: %macho_bolt %t.notable --macho-no-unwind-functions=all \
// RUN:   -o %t.notable.out | FileCheck %s --check-prefix=NOTABLE
// RUN: llvm-readobj --sections %t.notable.out \
// RUN:   | FileCheck %s --check-prefixes=NOTABLE-SECTIONS,NOTABLE-OUTPUT
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.notable.out %}
// NOTABLE-SECTIONS-NOT: __unwind_info
// NOTABLE-SECTIONS-NOT: __bolt_islands
// NOTABLE-OUTPUT: Segment: __BOLT
// NOTABLE: BOLT-INFO: 193 out of 193 functions (100.0% of the code) were optimized
// NOTABLE: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 193 not redirected{{$}}

// The bank of branch islands is after the load commands. Of 2,048 bytes or
// more, it leaves the first 256 free for a load command that another tool
// adds to BOLT's output. With 2,272 bytes of header padding, 2,040 follow the
// load command of the new segment and the header of the section of the
// islands: 127 islands.
// RUN: %macho_lld_nopad %t.o -headerpad 0x8e0 -o %t.below
// RUN: %macho_bolt %t.below -o %t.below.out | FileCheck %s --check-prefix=BELOW
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.below.out %}
// BELOW: BOLT-INFO: entry redirects: 0 direct, 127 via branch islands, 66 not redirected{{$}}

// With 8 bytes more, 2,048 follow: 256 stay free, and the others have room
// for 112 islands.
// RUN: %macho_lld_nopad %t.o -headerpad 0x8e8 -o %t.reserve
// RUN: %macho_bolt %t.reserve -o %t.reserve.out \
// RUN:   | FileCheck %s --check-prefix=RESERVE
// RUN: llvm-readobj --file-headers --sections %t.reserve.out \
// RUN:   | FileCheck %s --check-prefix=FREE
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.reserve.out %}
// RESERVE: BOLT-INFO: entry redirects: 0 direct, 112 via branch islands, 81 not redirected{{$}}
// The load commands follow the 32 bytes of the Mach-O header.
// FREE: SizeOfLoadCommands: [[#COMMANDS:]]
// FREE: Name: __bolt_islands
// FREE: Size: 0x700
// FREE: Offset: [[#COMMANDS + 32 + 256]]

// The 256 bytes that stay free can leave entries without room in header
// padding that has room for the branch islands of all of them. Without the
// 72 functions that --skip-funcs excludes, 121 entries need 1,936 bytes:
// the 2,048 bytes of this link have room for them, and the bank has room for
// 112. BOLT advises a link with more header padding, and with that link
// every entry gets its branch island.
// RUN: %macho_bolt %t.reserve '--skip-funcs=_f2.*,_f13[23].' \
// RUN:   -o %t.fewer.out > %t.fewer.log
// RUN: FileCheck %s --check-prefix=FEWER < %t.fewer.log
// RUN: %python %S/Inputs/headerpad-value.py %t.fewer.log > %t.fewer.pad
// RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.fewer.pad} -o %t.advised
// RUN: %macho_bolt %t.advised '--skip-funcs=_f2.*,_f13[23].' \
// RUN:   -o %t.advised.out | FileCheck %s --check-prefix=ADVISED \
// RUN:   --implicit-check-not=entries: --implicit-check-not=headerpad
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.fewer.out && %t.advised.out %}
// FEWER: BOLT-INFO: entry redirects: 0 direct, 112 via branch islands, 9 not redirected{{$}}
// FEWER-NEXT: BOLT-INFO: 9 entries: no room for a branch island{{$}}
// FEWER-NEXT: BOLT-INFO: link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
// ADVISED: BOLT-INFO: entry redirects: 0 direct, 121 via branch islands, 0 not redirected{{$}}

#define FUNCTION(N)                                                            \
  __attribute__((noinline)) int f##N(int x) { return x + 0x##N; }
#define FUNCTIONS_4(N)                                                         \
  FUNCTION(N##0) FUNCTION(N##1) FUNCTION(N##2) FUNCTION(N##3)
#define FUNCTIONS_16(N)                                                        \
  FUNCTIONS_4(N##0) FUNCTIONS_4(N##1) FUNCTIONS_4(N##2) FUNCTIONS_4(N##3)
#define FUNCTIONS_64(N)                                                        \
  FUNCTIONS_16(N##0) FUNCTIONS_16(N##1) FUNCTIONS_16(N##2) FUNCTIONS_16(N##3)
FUNCTIONS_64(0)
FUNCTIONS_64(1)
FUNCTIONS_64(2)

// The new code is after the data, more than 128 MiB after the functions.
char gap[200 << 20];

int main(int argc, char **argv) { return f0000(argc) + gap[argc] - 1; }
