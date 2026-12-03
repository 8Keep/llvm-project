//===- bolt/Passes/LoadsFromCode.h - Code that is read as data --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the bytes of the code sections that the AArch64 code of an image
// appears to load. When code is moved without relocations, nothing in the file
// says which bytes of a code section are data that the program reads:
// constants between functions, tables, or a function whose instructions are
// compared or copied. Bytes that are loaded cannot be replaced, and what is
// loaded is not known to be a function.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_LOADS_FROM_CODE_H
#define BOLT_PASSES_LOADS_FROM_CODE_H

#include <cstdint>
#include <utility>
#include <vector>

namespace llvm {
namespace bolt {

class BinaryContext;

class LoadsFromCode {
public:
  /// Search the instructions of all functions of \p BC for loads from
  /// addresses in code sections: PC-relative loads, and loads through a
  /// register that one of the four instructions before the load set to an
  /// address. Where a load takes its offset from a register, like an access to
  /// a table, all bytes up to the end of the function that contains the address
  /// count as loaded. Also follow a single direct branch from code that
  /// computes the address to code that loads through it.
  void scan(const BinaryContext &BC);

  /// Return true if the scan found a load of bytes between \p Address and \p
  /// EndAddress.
  bool isLoaded(uint64_t Address, uint64_t EndAddress) const;

private:
  /// Address ranges in code sections that the scan found loads from, sorted. No
  /// range overlaps another one.
  std::vector<std::pair<uint64_t, uint64_t>> LoadedRanges;
};

} // namespace bolt
} // namespace llvm

#endif
