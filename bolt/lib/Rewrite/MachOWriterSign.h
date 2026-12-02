//===- bolt/Rewrite/MachOWriterSign.h - Code signatures ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHOWRITERSIGN_H
#define BOLT_LIB_REWRITE_MACHOWRITERSIGN_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <string>
#include <vector>

namespace llvm::bolt::macho_writer {

/// The result of readSigningInfo() for a signature.
struct SigningInfo {
  /// The identifier of the primary CodeDirectory.
  std::string Identifier;
  /// The properties that an ad hoc signature of the output does not carry
  /// over, one sentence per entry.
  std::vector<std::string> Notes;
};

/// Read the primary CodeDirectory identifier and describe signing metadata
/// that an ad hoc signature cannot preserve. The notes end with the advice to
/// sign again only if a signing property is lost, such as an identity,
/// entitlements or the hardened runtime, and not for a different hash layout.
/// This inspects LC_CODE_SIGNATURE data; it does not authenticate the binary
/// or interpret policy payloads.
Expected<SigningInfo> readSigningInfo(StringRef Blob);

/// Size of the signature covering [0, FileOffset), or an error if its fields
/// cannot be encoded. Identifier is the exact identifier, not a path to strip.
Expected<uint32_t> signatureSize(uint64_t FileOffset, StringRef Identifier);

/// Write the signature after all covered bytes have been finalized. The tail
/// of File at FileOffset must be zeroed and exactly signatureSize() bytes long,
/// for the same FileOffset and Identifier: nothing of this is checked here.
void writeSignature(MutableArrayRef<uint8_t> File, uint32_t FileOffset,
                    StringRef Identifier, uint64_t TextFileOff,
                    uint64_t TextFileSize, bool MainExecutable);

} // namespace llvm::bolt::macho_writer

#endif // BOLT_LIB_REWRITE_MACHOWRITERSIGN_H
