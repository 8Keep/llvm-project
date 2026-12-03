//===- bolt/runtime/macho-x86_64/instr.cpp --------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The instrumentation runtime of the x86-64 Mach-O rewriter, built as a native
// Mach-O object. The arm64 macOS rewriter instead links the ELF object built
// from darwin/instr.cpp.
//
//===----------------------------------------------------------------------===//

#include "../instr_common.h"

extern "C" {
extern uint64_t *_bolt_instr_locations_getter();
extern uint32_t _bolt_num_counters_getter();

extern uint8_t *_bolt_instr_tables_getter();
extern uint32_t _bolt_instr_num_funcs_getter();
}

extern "C" void __bolt_instr_data_dump() {
  ProfileWriterContext Ctx = readDescriptions(_bolt_instr_tables_getter());

  int FD = 2;
  BumpPtrAllocator Alloc;
  const uint8_t *FuncDesc = Ctx.FuncDescriptions;
  uint32_t bolt_instr_num_funcs = _bolt_instr_num_funcs_getter();

  for (int I = 0, E = bolt_instr_num_funcs; I < E; ++I) {
    FuncDesc = writeFunctionProfile(FD, Ctx, FuncDesc, Alloc,
                                    _bolt_instr_locations_getter());
    Alloc.clear();
    DEBUG(reportNumber("FuncDesc now: ", (uint64_t)FuncDesc, 16));
  }
  assert(FuncDesc == (void *)Ctx.Strings,
         "FuncDesc ptr must be equal to stringtable");
}

// On OSX/iOS the final symbol name of an extern "C" function/variable contains
// one extra leading underscore: _bolt_instr_setup -> __bolt_instr_setup.
extern "C" __attribute__((section("__TEXT,__setup")))
__attribute__((force_align_arg_pointer)) void
_bolt_instr_setup() {
  __asm__ __volatile__(SAVE_ALL :::);

  report("Hello!\n");

  __asm__ __volatile__(RESTORE_ALL :::);
}

extern "C" __attribute__((section("__TEXT,__fini")))
__attribute__((force_align_arg_pointer)) void
_bolt_instr_fini() {
  report("Bye!\n");
  __bolt_instr_data_dump();
}
