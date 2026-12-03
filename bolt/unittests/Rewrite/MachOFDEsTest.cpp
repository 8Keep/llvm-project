//===- bolt/unittests/Rewrite/MachOFDEsTest.cpp ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of the code ranges that the FDEs of an image describe. In an image
// without an unwind table BOLT skips the functions that the unwinder finds an
// FDE for.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/DebugInfo/DWARF/DWARFDataExtractor.h"
#include "llvm/DebugInfo/DWARF/DWARFDebugFrame.h"
#include "llvm/Support/Endian.h"
#include "gtest/gtest.h"
#include <string>

using namespace llvm;
using namespace llvm::bolt;

namespace {

/// An __eh_frame section at SectionAddress with CIEs and FDEs.
class EHFrameBuilder {
public:
  static constexpr uint64_t SectionAddress = 0x8000;

  /// Add a CIE of \p Version whose FDEs have their addresses in \p Encoding.
  /// Return its offset.
  uint64_t addCIE(uint8_t Encoding, uint8_t Version = 1) {
    const uint64_t Offset = Bytes.size();
    u32(16);
    u32(0);
    Bytes += char(Version);
    Bytes += std::string("zR", 3);
    if (Version >= 4) {
      Bytes += '\x08'; // Size of an address.
      Bytes += '\0';   // Size of a segment selector.
    }
    Bytes += '\4';   // Code alignment.
    Bytes += '\x78'; // Data alignment.
    Bytes += '\x1e'; // Return address register.
    Bytes += '\1';   // Size of the augmentation data.
    Bytes += char(Encoding);
    Bytes.append(Version >= 4 ? 1 : 3, '\0');
    return Offset;
  }

  /// Add an FDE of the CIE at \p CIE for the \p Size bytes at \p Start.
  void addFDE(uint64_t CIE, uint64_t Start, uint64_t Size) {
    u32(24);
    u32(Bytes.size() - CIE);
    u64(Start - (SectionAddress + Bytes.size()));
    u64(Size);
    Bytes.append(4, '\0');
  }

  /// Add the entry without a length that ends the section.
  void addTerminator() { u32(0); }

  /// Return false if the section cannot be read: by the reader of DWARF
  /// CFI, or because the unwinder does not read a CIE of this version, or
  /// because the address of the code of an FDE has an encoding that is not
  /// read like the unwinder reads it.
  bool read(std::map<uint64_t, uint64_t> &Ranges,
            DenseMap<uint64_t, const dwarf::FDE *> &FDEs) {
    Frame = std::make_unique<DWARFDebugFrame>(Triple::aarch64, /*IsEH=*/true,
                                              SectionAddress);
    DWARFDataExtractor Data(Bytes, /*IsLittleEndian=*/true, /*AddressSize=*/8);
    IsParsed = true;
    if (Error E = Frame->parse(Data)) {
      consumeError(std::move(E));
      IsParsed = false;
      return false;
    }
    return MachOUnwindRewriter::readFDEs(*Frame, Ranges, FDEs);
  }

  /// True if the reader of DWARF CFI accepted the section in read().
  bool isParsed() const { return IsParsed; }

private:
  void u32(uint32_t Value) {
    char Buffer[4];
    support::endian::write32le(Buffer, Value);
    Bytes.append(Buffer, 4);
  }
  void u64(uint64_t Value) {
    char Buffer[8];
    support::endian::write64le(Buffer, Value);
    Bytes.append(Buffer, 8);
  }

  std::string Bytes;
  std::unique_ptr<DWARFDebugFrame> Frame;
  bool IsParsed{false};
};

using RangeMap = std::map<uint64_t, uint64_t>;
constexpr uint8_t PCRel = dwarf::DW_EH_PE_pcrel | dwarf::DW_EH_PE_absptr;

TEST(MachOFDEs, Ranges) {
  EHFrameBuilder Builder;
  const uint64_t CIE = Builder.addCIE(PCRel);
  Builder.addFDE(CIE, 0x1000, 0x20);
  Builder.addFDE(CIE, 0x1040, 0x10);
  Builder.addFDE(CIE, 0x1020, 0x20);
  RangeMap Ranges;
  DenseMap<uint64_t, const dwarf::FDE *> FDEs;
  ASSERT_TRUE(Builder.read(Ranges, FDEs));
  EXPECT_EQ(Ranges,
            (RangeMap{{0x1000, 0x1020}, {0x1020, 0x1040}, {0x1040, 0x1050}}));
  EXPECT_EQ(FDEs.size(), 3u);
  ASSERT_TRUE(FDEs.lookup(0x1020));
  EXPECT_EQ(FDEs.lookup(0x1020)->getAddressRange(), 0x20u);
}

TEST(MachOFDEs, Overlap) {
  // An FDE inside another one, one that starts inside another one and
  // ends after it, and one for no code.
  EHFrameBuilder Builder;
  const uint64_t CIE = Builder.addCIE(PCRel);
  Builder.addFDE(CIE, 0x1000, 0x60);
  Builder.addFDE(CIE, 0x1020, 0x10);
  Builder.addFDE(CIE, 0x2000, 0x20);
  Builder.addFDE(CIE, 0x2010, 0x30);
  Builder.addFDE(CIE, 0x2030, 0x30);
  Builder.addFDE(CIE, 0x3000, 0);
  RangeMap Ranges;
  DenseMap<uint64_t, const dwarf::FDE *> FDEs;
  ASSERT_TRUE(Builder.read(Ranges, FDEs));
  EXPECT_EQ(Ranges,
            (RangeMap{{0x1000, 0x1060}, {0x2000, 0x2060}, {0x3000, 0x3001}}));
  EXPECT_EQ(FDEs.size(), 6u);
}

TEST(MachOFDEs, SameStart) {
  // Which of them the unwinder uses is not known: the longer range counts,
  // and none of them is the FDE of the address.
  EHFrameBuilder Builder;
  const uint64_t CIE = Builder.addCIE(PCRel);
  Builder.addFDE(CIE, 0x1000, 0x40);
  Builder.addFDE(CIE, 0x1000, 0x10);
  RangeMap Ranges;
  DenseMap<uint64_t, const dwarf::FDE *> FDEs;
  ASSERT_TRUE(Builder.read(Ranges, FDEs));
  EXPECT_EQ(Ranges, (RangeMap{{0x1000, 0x1040}}));
  ASSERT_EQ(FDEs.count(0x1000), 1u);
  EXPECT_EQ(FDEs.lookup(0x1000), nullptr);
}

TEST(MachOFDEs, UnsupportedAddressEncoding) {
  // The address of the code through a pointer, relative to something else
  // than the FDE, or in a form that is not known.
  for (const unsigned Encoding :
       {unsigned(PCRel | dwarf::DW_EH_PE_indirect),
        unsigned(dwarf::DW_EH_PE_indirect), unsigned(dwarf::DW_EH_PE_textrel),
        unsigned(dwarf::DW_EH_PE_datarel), unsigned(dwarf::DW_EH_PE_funcrel),
        unsigned(dwarf::DW_EH_PE_aligned), unsigned(PCRel | 0x05),
        unsigned(dwarf::DW_EH_PE_omit)}) {
    EHFrameBuilder Builder;
    const uint64_t CIE = Builder.addCIE(PCRel);
    Builder.addFDE(CIE, 0x1000, 0x20);
    const uint64_t Other = Builder.addCIE(Encoding);
    Builder.addFDE(Other, 0x9000, 0x20);
    RangeMap Ranges;
    DenseMap<uint64_t, const dwarf::FDE *> FDEs;
    EXPECT_FALSE(Builder.read(Ranges, FDEs)) << Encoding;
    EXPECT_TRUE(Ranges.empty()) << Encoding;
    EXPECT_TRUE(FDEs.empty()) << Encoding;
    // The reader of DWARF CFI interprets the address of a pointer as the
    // address of the code without an error.
    if (Encoding & dwarf::DW_EH_PE_indirect && Encoding != dwarf::DW_EH_PE_omit)
      EXPECT_TRUE(Builder.isParsed()) << Encoding;
  }
}

TEST(MachOFDEs, Terminator) {
  // The unwinder and the reader of DWARF CFI stop at an entry without a
  // length. The reader lists it as a CIE.
  EHFrameBuilder Builder;
  const uint64_t CIE = Builder.addCIE(PCRel);
  Builder.addFDE(CIE, 0x1000, 0x20);
  Builder.addTerminator();
  Builder.addFDE(CIE, 0x2000, 0x20);
  RangeMap Ranges;
  DenseMap<uint64_t, const dwarf::FDE *> FDEs;
  ASSERT_TRUE(Builder.read(Ranges, FDEs));
  EXPECT_EQ(Ranges, (RangeMap{{0x1000, 0x1020}}));
  EXPECT_EQ(FDEs.size(), 1u);
}

TEST(MachOFDEs, UnsupportedCIEVersion) {
  // The unwinder reads the FDEs of a CIE of version 1 or 3 and skips the
  // others. The reader of DWARF CFI reads them all.
  for (const unsigned Version : {1u, 2u, 3u, 4u, 5u}) {
    EHFrameBuilder Builder;
    const uint64_t CIE = Builder.addCIE(PCRel);
    Builder.addFDE(CIE, 0x1000, 0x20);
    const uint64_t Other = Builder.addCIE(PCRel, Version);
    Builder.addFDE(Other, 0x2000, 0x20);
    RangeMap Ranges;
    DenseMap<uint64_t, const dwarf::FDE *> FDEs;
    const bool IsRead = Version == 1 || Version == 3;
    EXPECT_EQ(Builder.read(Ranges, FDEs), IsRead) << Version;
    EXPECT_TRUE(Builder.isParsed()) << Version;
    EXPECT_EQ(Ranges.size(), IsRead ? 2u : 0u) << Version;
    EXPECT_EQ(FDEs.size(), IsRead ? 2u : 0u) << Version;
  }
}

} // namespace
