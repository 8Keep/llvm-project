// The new code of these functions is out of reach of a branch from their
// original code, so each entry needs a branch island. Check what BOLT reports
// for an input that gets no bank of branch islands at all, and that it
// advises a link with more header padding only where that gives the entries
// their branch islands.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %clang %macho_cflags -O2 -fno-unwind-tables \
// RUN:   -fno-asynchronous-unwind-tables -c %s -o %t.notable.o

// An input without an unwind table gets no branch island, whatever its
// header padding is: BOLT says so and advises no link.
// RUN: %macho_lld_nopad %t.notable.o -headerpad 0xa0 -o %t.notable
// RUN: llvm-readobj --sections %t.notable \
// RUN:   | FileCheck %s --check-prefix=NOTABLE-INPUT
// RUN: %macho_bolt %t.notable --macho-no-unwind-functions=all \
// RUN:   -o %t.notable.out > %t.notable.log 2> %t.notable.err
// RUN: FileCheck %s --check-prefix=NOTABLE --implicit-check-not=headerpad \
// RUN:   < %t.notable.log
// RUN: FileCheck %s --check-prefix=NOTABLE-WARNING \
// RUN:   --implicit-check-not=headerpad < %t.notable.err
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.notable.out %}
// NOTABLE-INPUT-NOT: __unwind_info
// NOTABLE: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 3 not redirected{{$}}
// NOTABLE-NEXT: BOLT-INFO: 3 entries: no branch island for an input without an unwind table{{$}}
// NOTABLE-WARNING: BOLT-WARNING: no entry was redirected: the output runs the code of the input. No entry of this image gets a branch island: the image has no unwind table, and only an image that has one gets branch islands{{$}}

// 160 bytes of header padding have room for the load command of the new
// segment and for the header of its section, and none for the header of the
// section of the branch islands.
// RUN: %macho_lld_nopad %t.o -headerpad 0xa0 -o %t.noroom
// RUN: %macho_bolt %t.noroom -o %t.noroom.out > %t.noroom.log 2> %t.noroom.err
// RUN: FileCheck %s --check-prefix=NOROOM < %t.noroom.log
// RUN: FileCheck %s --check-prefix=ADVICE < %t.noroom.err
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.noroom.out %}
// NOROOM: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 3 not redirected{{$}}
// NOROOM-NEXT: BOLT-INFO: 3 entries: no room in the header padding for a section of branch islands{{$}}
// ADVICE: BOLT-WARNING: no entry was redirected: the output runs the code of the input. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}

// New code without a section gets no branch island either. 96 bytes have no
// room for the header of the section of the new code.
// RUN: %macho_lld_nopad %t.o -headerpad 0x60 -o %t.bare
// RUN: %macho_bolt %t.bare --macho-allow-sectionless -o %t.bare.out \
// RUN:   > %t.bare.log 2> %t.bare.err
// RUN: FileCheck %s --check-prefix=NOSECTION < %t.bare.log
// RUN: FileCheck %s --check-prefix=ADVICE < %t.bare.err
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bare.out %}
// NOSECTION: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 3 not redirected{{$}}
// NOSECTION-NEXT: BOLT-INFO: 3 entries: no branch island for new code without a section{{$}}

// Without the option BOLT rejects that input, and advises the same link.
// RUN: rm -f %t.rejected.out
// RUN: not %macho_bolt %t.bare -o %t.rejected.out > %t.rejected.log 2>&1
// RUN: FileCheck %s --check-prefix=REJECTED < %t.rejected.log
// RUN: not ls %t.rejected.out
// REJECTED: BOLT-ERROR: 'Mach-O layout': no room for the section header of the new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-allow-sectionless

// With the header padding that BOLT advises, the same in these three runs,
// every entry gets its branch island.
// RUN: %python %S/Inputs/headerpad-value.py %t.noroom.err %t.bare.log \
// RUN:   %t.bare.err %t.rejected.log > %t.pad
// RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad} -o %t.advised
// RUN: %macho_bolt %t.advised -o %t.advised.out 2>&1 | FileCheck %s \
// RUN:   --check-prefix=ADVISED --implicit-check-not=entries: \
// RUN:   --implicit-check-not=headerpad
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.advised.out %}
// ADVISED: BOLT-INFO: entry redirects: 0 direct, 3 via branch islands, 0 not redirected{{$}}

__attribute__((noinline)) int add(int a, int b) { return a + b; }
__attribute__((noinline)) int triple(int x) { return x * 3; }

// The new code is after the data, more than 128 MiB after the functions.
char gap[200 << 20];

int main(int argc, char **argv) { return add(triple(argc), gap[argc]) - 3; }
