//===- bolt/unittests/Rewrite/MachOUnwindRewriterTest.cpp -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of what MachOUnwindRewriter decides from the unwind information of an
// image: the compact description of a function that has DWARF CFI, the
// personality routines that are known and the ones that the unwind table can
// name, and the functions that the table has room for. The images are code and
// data at chosen addresses, not Mach-O files.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "AArch64TestImage.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Error.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace llvm;
using namespace llvm::bolt;

namespace {

constexpr uint64_t ImageBase = 0x100000000;
constexpr uint64_t TextAddress = ImageBase + 0x4000;
constexpr uint64_t EHFrameAddress = ImageBase + 0x8000;
constexpr uint64_t TablesAddress = ImageBase + 0x9000;
constexpr uint64_t UnwindInfoAddress = ImageBase + 0xa000;
constexpr uint64_t GotAddress = ImageBase + 0xc000;

/// Compact encodings: a frame record, and what the unwind table has for a
/// function with DWARF CFI.
constexpr uint32_t ModeFrame = 0x04000000;
constexpr uint32_t ModeDwarf = 0x03000000;

constexpr uint8_t PCRel8 = dwarf::DW_EH_PE_pcrel | dwarf::DW_EH_PE_absptr;
constexpr uint8_t IndirectPCRel4 =
    dwarf::DW_EH_PE_indirect | dwarf::DW_EH_PE_pcrel | dwarf::DW_EH_PE_sdata4;

/// Instructions of the CFI of a function. Offsets of registers are in units
/// of -8 bytes from the CFA, locations in bytes.
namespace cfi {
std::string advance(unsigned Bytes) {
  return std::string(1, char(dwarf::DW_CFA_advance_loc | Bytes));
}
std::string defCfa(unsigned Reg, unsigned Offset) {
  return {char(dwarf::DW_CFA_def_cfa), char(Reg), char(Offset)};
}
std::string defCfaOffset(unsigned Offset) {
  return {char(dwarf::DW_CFA_def_cfa_offset), char(Offset)};
}
std::string defCfaRegister(unsigned Reg) {
  return {char(dwarf::DW_CFA_def_cfa_register), char(Reg)};
}
std::string saved(unsigned Reg, unsigned Slot) {
  if (Reg < 64)
    return {char(dwarf::DW_CFA_offset | Reg), char(Slot)};
  return {char(dwarf::DW_CFA_offset_extended), char(Reg), char(Slot)};
}
/// The frame record: after the first instruction the CFA is sp + 16 and the
/// frame pointer and the link register are below it, after the second one
/// the CFA is x29 + 16.
std::string frameRecord() {
  return advance(4) + defCfaOffset(16) + saved(29, 2) + saved(30, 1) +
         advance(4) + defCfaRegister(29);
}
} // namespace cfi

/// Add a section of read-only data to \p Image.
void addData(AArch64TestImage &Image, StringRef Name, uint64_t Address,
             StringRef Bytes) {
  Image.addSection(Name, Address, AArch64TestImage::SectionKind::Constants)
      .Bytes = Bytes.str();
}

/// An __eh_frame section at EHFrameAddress.
class EHFrameBuilder {
public:
  struct CIE {
    std::string Augmentation = "zR";
    uint8_t ReturnAddressRegister = 30;
    /// Address of the pointer to the personality routine, if the
    /// augmentation has one.
    uint64_t Personality = 0;
    uint8_t PersonalityEncoding = IndirectPCRel4;
    uint8_t LSDAEncoding = PCRel8;
    std::string Program = cfi::defCfa(31, 0);
  };

  /// Add a CIE and return its offset.
  uint64_t add(const CIE &C) {
    const uint64_t Offset = Bytes.size();
    std::string Body;
    Body.append(4, '\0'); // The identifier of a CIE.
    Body += '\1';         // Version.
    Body += C.Augmentation;
    Body += '\0';
    Body += '\1';   // Code alignment.
    Body += '\x78'; // Data alignment: -8.
    Body += char(C.ReturnAddressRegister);
    std::string Data;
    for (const char A : C.Augmentation) {
      if (A == 'P') {
        Data += char(C.PersonalityEncoding);
        const uint64_t Field =
            EHFrameAddress + Offset + 4 + Body.size() + 1 + Data.size();
        u32(Data, C.Personality - Field);
      } else if (A == 'L') {
        Data += char(C.LSDAEncoding);
      } else if (A == 'R') {
        Data += char(PCRel8);
      }
    }
    if (StringRef(C.Augmentation).starts_with("z")) {
      Body += char(Data.size());
      Body += Data;
    }
    Body += C.Program;
    append(Body);
    return Offset;
  }

  /// Add an FDE of the CIE at \p CIEOffset for the \p Size bytes at
  /// \p Start, with the exception table at \p LSDA if \p HasLSDA is set.
  /// Return its offset.
  uint64_t addFDE(uint64_t CIEOffset, uint64_t Start, uint64_t Size,
                  const std::string &Program, bool HasLSDA = false,
                  uint64_t LSDA = 0) {
    const uint64_t Offset = Bytes.size();
    std::string Body;
    u32(Body, Offset + 4 - CIEOffset);
    u64(Body, Start - (EHFrameAddress + Offset + 4 + Body.size()));
    u64(Body, Size);
    if (HasLSDA) {
      Body += '\x08';
      const uint64_t Field = EHFrameAddress + Offset + 4 + Body.size();
      u64(Body, LSDA ? LSDA - Field : 0);
    } else {
      Body += '\0';
    }
    Body += Program;
    append(Body);
    return Offset;
  }

  /// The section with the entry that ends it.
  std::string get() const { return Bytes + std::string(4, '\0'); }

private:
  static void u32(std::string &To, uint32_t Value) {
    char Buffer[4];
    support::endian::write32le(Buffer, Value);
    To.append(Buffer, 4);
  }
  static void u64(std::string &To, uint64_t Value) {
    char Buffer[8];
    support::endian::write64le(Buffer, Value);
    To.append(Buffer, 8);
  }
  void append(std::string Body) {
    while ((Body.size() + 4) % 8)
      Body += char(dwarf::DW_CFA_nop);
    u32(Bytes, Body.size());
    Bytes += Body;
  }

  std::string Bytes;
};

/// A function with a frame record that calls another one, and its CFI.
struct DwarfFunction {
  EHFrameBuilder::CIE CIE;
  std::string Program = cfi::frameRecord();
  std::vector<uint32_t> Code = {
      0xa9bf7bfd,                                 // stp x29, x30, [sp, #-16]!
      0x910003fd,                                 // mov x29, sp
      a64::bl(TextAddress + 8, TextAddress + 64), // bl callee
      0xa8c17bfd,                                 // ldp x29, x30, [sp], #16
      a64::ret(),
  };
  /// The size that the FDE has for the function, if it is not the size of
  /// the code.
  std::optional<uint64_t> FDESize;
  /// The exception table, if the augmentation of the CIE has one.
  uint64_t LSDA = 0;
  /// Added to the offset of the FDE that the unwind table names.
  int64_t EncodingDelta = 0;
  /// A second FDE for the address of the function.
  bool HasSecondFDE = false;
  /// No FDE for the function.
  bool HasFDE = true;
  /// The pointer to the personality routine is in a section of code.
  bool IsPersonalityInCode = false;
  /// Instructions between the end of the function and what follows it.
  std::vector<uint32_t> After;
  /// The section of the function is not a section of code.
  bool IsInData = false;
};

/// Return the compact description that the function gets.
std::optional<CompactUnwindEntry> convert(const DwarfFunction &F) {
  AArch64TestImage Image;
  AArch64TestImage::Section &Text =
      Image.addSection("__TEXT,__text", TextAddress,
                       F.IsInData ? AArch64TestImage::SectionKind::Constants
                                  : AArch64TestImage::SectionKind::Code);
  for (const uint32_t Word : F.Code)
    Text.emit(Word);
  for (const uint32_t Word : F.After)
    Text.emit(Word);
  while (Text.here() < TextAddress + 64)
    Text.emit(a64::brk(1));
  Text.emit(a64::ret());
  if (F.IsPersonalityInCode)
    Image.addSection("__TEXT,__stubs", GotAddress).emit(a64::ret());
  else
    addData(Image, "__DATA,__got", GotAddress, std::string(16, '\0'));
  addData(Image, "__TEXT,__gcc_except_tab", TablesAddress,
          std::string(16, '\xff'));

  EHFrameBuilder EHFrame;
  const uint64_t CIE = EHFrame.add(F.CIE);
  const uint64_t Size = F.FDESize.value_or(4 * F.Code.size());
  const bool HasLSDA = StringRef(F.CIE.Augmentation).contains('L');
  uint64_t FDE = 0;
  if (F.HasFDE)
    FDE = EHFrame.addFDE(CIE, TextAddress, Size, F.Program, HasLSDA, F.LSDA);
  if (F.HasSecondFDE)
    EHFrame.addFDE(CIE, TextAddress, Size, F.Program, HasLSDA, F.LSDA);
  EHFrame.addFDE(CIE, TextAddress + 64, 4, "", HasLSDA);
  addData(Image, "__TEXT,__eh_frame", EHFrameAddress, EHFrame.get());
  if (!Image.create())
    return std::nullopt;
  BinaryFunction &Function =
      Image.addFunction("function", TextAddress, F.Code.size());
  Function.setMaxSize(64);

  MachOUnwindRewriter Unwind;
  if (Error E = Unwind.read(Image.getBC(), ImageBase)) {
    ADD_FAILURE() << toString(std::move(E));
    return std::nullopt;
  }
  return Unwind.convertDwarfUnwindInfo(Function,
                                       ModeDwarf | (FDE + F.EncodingDelta));
}

TEST(MachOUnwindRewriter, FrameRecord) {
  const std::optional<CompactUnwindEntry> Entry = convert(DwarfFunction());
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Address, TextAddress);
  EXPECT_EQ(Entry->Encoding, ModeFrame);
  EXPECT_EQ(Entry->Personality, 0u);
  EXPECT_EQ(Entry->LSDA, 0u);
}

TEST(MachOUnwindRewriter, SavedPairs) {
  // x19 and x20 below the frame record.
  DwarfFunction F;
  F.Program += cfi::saved(19, 3) + cfi::saved(20, 4);
  std::optional<CompactUnwindEntry> Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame | 0x001);

  // Then x27 and x28, then d8 and d9, then d14 and d15.
  F.Program += cfi::saved(27, 5) + cfi::saved(28, 6) + cfi::saved(72, 7) +
               cfi::saved(73, 8) + cfi::saved(78, 9) + cfi::saved(79, 10);
  Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame | 0x001 | 0x010 | 0x100 | 0x800);

  // Every pair that an encoding can name, alone and together.
  const std::pair<unsigned, uint32_t> Pairs[] = {
      {19, 0x001}, {21, 0x002}, {23, 0x004}, {25, 0x008}, {27, 0x010},
      {72, 0x100}, {74, 0x200}, {76, 0x400}, {78, 0x800}};
  std::string All = cfi::frameRecord();
  unsigned Slot = 3;
  for (const auto &[Reg, Flag] : Pairs) {
    F.Program =
        cfi::frameRecord() + cfi::saved(Reg, 3) + cfi::saved(Reg + 1, 4);
    Entry = convert(F);
    ASSERT_TRUE(Entry) << Reg;
    EXPECT_EQ(Entry->Encoding, ModeFrame | Flag) << Reg;
    All += cfi::saved(Reg, Slot) + cfi::saved(Reg + 1, Slot + 1);
    Slot += 2;
  }
  F.Program = All;
  Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame | 0xf1f);
}

TEST(MachOUnwindRewriter, OtherInstructions) {
  // The same frame with the other instructions that CFI has for it: the
  // long forms of the advance, the signed forms of the offsets, and a
  // register that is restored and saved again.
  DwarfFunction F;
  F.Program = std::string({char(dwarf::DW_CFA_advance_loc1), 4}) +
              std::string({char(dwarf::DW_CFA_def_cfa_offset_sf), 0x7e}) +
              std::string({char(dwarf::DW_CFA_offset_extended_sf), 29, 2}) +
              cfi::saved(30, 1) + cfi::advance(4) +
              std::string({char(dwarf::DW_CFA_def_cfa_sf), 29, 0x7e}) +
              cfi::saved(19, 3) + cfi::saved(20, 4) + cfi::saved(21, 5) +
              std::string({char(dwarf::DW_CFA_restore_extended), 21}) +
              std::string(1, char(dwarf::DW_CFA_restore | 20)) +
              cfi::saved(20, 4);
  std::optional<CompactUnwindEntry> Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame | 0x001);

  F.Program = std::string({char(dwarf::DW_CFA_advance_loc2), 4, 0}) +
              cfi::defCfaOffset(16) + cfi::saved(29, 2) + cfi::saved(30, 1) +
              std::string({char(dwarf::DW_CFA_advance_loc4), 4, 0, 0, 0}) +
              cfi::defCfaRegister(29) + std::string(1, dwarf::DW_CFA_nop);
  Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame);

  EXPECT_TRUE(convert(F));

  // A register that keeps its value has a rule that no encoding names. The
  // rule does not count after the call.
  const std::string SameValue({char(dwarf::DW_CFA_same_value), 19});
  F.Program = cfi::frameRecord() + SameValue;
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::advance(8) + SameValue;
  Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame);
}

TEST(MachOUnwindRewriter, RestoredState) {
  // The CFI of the epilogue does not count: the function is unwound from
  // its calls.
  DwarfFunction F;
  F.Program += cfi::advance(8) + std::string(1, dwarf::DW_CFA_remember_state) +
               cfi::defCfa(31, 0) +
               std::string(1, char(dwarf::DW_CFA_restore | 29)) +
               std::string(1, char(dwarf::DW_CFA_restore | 30)) +
               cfi::advance(4) + std::string(1, dwarf::DW_CFA_restore_state);
  const std::optional<CompactUnwindEntry> Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame);
}

TEST(MachOUnwindRewriter, ExceptionTable) {
  // An exception table and the pointer to a personality routine.
  DwarfFunction F;
  F.CIE.Augmentation = "zPLR";
  F.CIE.Personality = GotAddress + 8;
  F.LSDA = TablesAddress + 4;
  std::optional<CompactUnwindEntry> Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Encoding, ModeFrame);
  EXPECT_EQ(Entry->Personality, GotAddress + 8);
  EXPECT_EQ(Entry->LSDA, TablesAddress + 4);

  // An address that is in no section is passed on as it is.
  F.LSDA = ImageBase + 0x20000;
  Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->LSDA, ImageBase + 0x20000);

  // A personality routine without a table.
  F.LSDA = 0;
  Entry = convert(F);
  ASSERT_TRUE(Entry);
  EXPECT_EQ(Entry->Personality, GotAddress + 8);
  EXPECT_EQ(Entry->LSDA, 0u);

  // A table without a personality routine has no reader.
  F.CIE.Augmentation = "zLR";
  F.LSDA = TablesAddress + 4;
  EXPECT_FALSE(convert(F));
  F.LSDA = 0;
  EXPECT_TRUE(convert(F));
}

TEST(MachOUnwindRewriter, RejectedFDEs) {
  // No FDE, or two of them.
  DwarfFunction F;
  F.HasFDE = false;
  EXPECT_FALSE(convert(F));
  F = DwarfFunction();
  F.HasSecondFDE = true;
  EXPECT_FALSE(convert(F));

  // The unwind table names another FDE.
  F = DwarfFunction();
  F.EncodingDelta = 8;
  EXPECT_FALSE(convert(F));

  // The FDE ends before the end of the function, or after the start
  // of what follows it.
  F = DwarfFunction();
  F.FDESize = 16;
  EXPECT_FALSE(convert(F));
  F.FDESize = 68;
  EXPECT_FALSE(convert(F));
  F.FDESize = 64;
  EXPECT_TRUE(convert(F));
}

TEST(MachOUnwindRewriter, RejectedCIEs) {
  // The return address is not in the link register.
  DwarfFunction F;
  F.CIE.ReturnAddressRegister = 29;
  EXPECT_FALSE(convert(F));

  // The frame of a signal handler, return addresses that are signed with
  // the other key, and a stack with memory tags: a compact encoding has
  // nothing to say so.
  for (const char *Augmentation : {"zRS", "zRB", "zRG"}) {
    F = DwarfFunction();
    F.CIE.Augmentation = Augmentation;
    EXPECT_FALSE(convert(F)) << Augmentation;
  }

  // The address of the exception table is read through a pointer.
  F = DwarfFunction();
  F.CIE.Augmentation = "zPLR";
  F.CIE.Personality = GotAddress + 8;
  F.CIE.LSDAEncoding = dwarf::DW_EH_PE_indirect | PCRel8;
  EXPECT_FALSE(convert(F));

  // The personality routine is named by its address, or by a pointer that
  // is code or in no section.
  F = DwarfFunction();
  F.CIE.Augmentation = "zPLR";
  F.CIE.Personality = GotAddress + 8;
  F.CIE.PersonalityEncoding = dwarf::DW_EH_PE_pcrel | dwarf::DW_EH_PE_sdata4;
  EXPECT_FALSE(convert(F));
  F.CIE.PersonalityEncoding = IndirectPCRel4;
  EXPECT_TRUE(convert(F));
  F.CIE.Personality = GotAddress;
  F.IsPersonalityInCode = true;
  EXPECT_FALSE(convert(F));
  F.CIE.Personality = GotAddress + 0x100;
  EXPECT_FALSE(convert(F));
}

TEST(MachOUnwindRewriter, RejectedPrograms) {
  // An instruction that is not one of a plain frame, also where it does not
  // change the frame at the call: after the call, or in the CIE for a
  // register that the FDE has another rule for.
  const std::string ArgsSize({char(dwarf::DW_CFA_GNU_args_size), 16});
  const std::string ValOffset({char(dwarf::DW_CFA_val_offset), 19, 3});
  DwarfFunction F;
  F.Program += ArgsSize;
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::advance(8) + ArgsSize;
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::advance(8) + ValOffset;
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::saved(19, 3) + cfi::saved(20, 4);
  F.CIE.Program += ValOffset;
  EXPECT_FALSE(convert(F));
  F.CIE.Program = cfi::defCfa(31, 0);
  EXPECT_TRUE(convert(F));

  // A state that is restored and was not remembered.
  F = DwarfFunction();
  F.Program += std::string(1, dwarf::DW_CFA_restore_state);
  EXPECT_FALSE(convert(F));

  // No rule at all.
  F = DwarfFunction();
  F.CIE.Program.clear();
  F.Program.clear();
  EXPECT_FALSE(convert(F));

  // No call: no branch, a branch, a branch through a register.
  for (const uint32_t Word :
       {a64::nop(), a64::b(TextAddress + 8, TextAddress + 64), a64::br(8)}) {
    F = DwarfFunction();
    F.Code[2] = Word;
    EXPECT_FALSE(convert(F)) << Word;
  }

  // Bytes that are not in a section of code are not read for calls.
  F = DwarfFunction();
  F.IsInData = true;
  EXPECT_FALSE(convert(F));

  // A call through a register counts, also one that authenticates the
  // address: blr x8, blraaz x8, blraa x8, x9 and blrab x8, x9.
  for (const uint32_t Word :
       {a64::blr(8), 0xd63f091fu, 0xd73f0909u, 0xd73f0d09u}) {
    F = DwarfFunction();
    F.Code[2] = Word;
    EXPECT_TRUE(convert(F)) << Word;
  }

  // A call as the last instruction.
  F = DwarfFunction();
  F.Code.resize(3);
  EXPECT_TRUE(convert(F));

  // A call after the function, where the frame is another one, is not one
  // of its calls.
  F = DwarfFunction();
  F.Program += cfi::advance(4) + cfi::defCfa(31, 0);
  F.After = {a64::bl(TextAddress + 20, TextAddress + 64)};
  EXPECT_TRUE(convert(F));

  // A call before the frame record.
  F = DwarfFunction();
  F.Code[1] = a64::blr(8);
  EXPECT_FALSE(convert(F));

  // Two calls with different frames.
  F = DwarfFunction();
  F.Code[3] = a64::blr(8);
  F.Program += cfi::advance(4) + cfi::saved(19, 3) + cfi::saved(20, 4);
  EXPECT_FALSE(convert(F));
  // And with the same frame.
  F.Program = cfi::frameRecord() + cfi::saved(19, 3) + cfi::saved(20, 4);
  EXPECT_TRUE(convert(F));
}

TEST(MachOUnwindRewriter, RejectedFrames) {
  // No rule for the CFA.
  DwarfFunction F;
  F.CIE.Program.clear();
  F.Program = cfi::saved(29, 2) + cfi::saved(30, 1);
  EXPECT_FALSE(convert(F));

  // The CFA is relative to the stack pointer.
  F = DwarfFunction();
  F.Program = cfi::advance(4) + cfi::defCfaOffset(16) + cfi::saved(29, 2) +
              cfi::saved(30, 1);
  EXPECT_FALSE(convert(F));

  // The frame record is somewhere else.
  F.Program = cfi::advance(4) + cfi::defCfaOffset(32) + cfi::saved(29, 2) +
              cfi::saved(30, 1) + cfi::advance(4) + cfi::defCfaRegister(29);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::advance(4) + cfi::defCfaOffset(16) + cfi::saved(29, 3) +
              cfi::saved(30, 1) + cfi::advance(4) + cfi::defCfaRegister(29);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::advance(4) + cfi::defCfaOffset(16) + cfi::saved(29, 2) +
              cfi::saved(30, 3) + cfi::advance(4) + cfi::defCfaRegister(29);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::advance(4) + cfi::defCfaOffset(16) + cfi::saved(29, 2) +
              cfi::advance(4) + cfi::defCfaRegister(29);
  EXPECT_FALSE(convert(F));

  // A pair that is not where the encoding has it, half a pair, and a
  // register that no encoding names.
  F.Program = cfi::frameRecord() + cfi::saved(19, 4) + cfi::saved(20, 5);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::saved(19, 3) + cfi::saved(20, 5);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::saved(19, 5) + cfi::saved(20, 4);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::saved(19, 3);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::saved(20, 4);
  EXPECT_FALSE(convert(F));
  F.Program = cfi::frameRecord() + cfi::saved(18, 3);
  EXPECT_FALSE(convert(F));
  // The pairs are in the order of the encoding.
  F.Program = cfi::frameRecord() + cfi::saved(21, 3) + cfi::saved(22, 4) +
              cfi::saved(19, 5) + cfi::saved(20, 6);
  EXPECT_FALSE(convert(F));
}

/// An image with functions of five instructions at TextAddress, 64 bytes
/// apart, exception tables, and pointers to personality routines.
class UnwindImage {
public:
  /// \p Entries is the unwind table of the input, which ends at
  /// \p TableEnd or after the last function, \p Tables the contents of the
  /// section of the exception tables.
  explicit UnwindImage(ArrayRef<CompactUnwindEntry> Entries = {},
                       StringRef Tables = "", unsigned NumFunctions = 8,
                       std::optional<uint64_t> TableEnd = std::nullopt) {
    AArch64TestImage::Section &Text =
        Image.addSection("__TEXT,__text", TextAddress);
    for (unsigned I = 0; I < NumFunctions; ++I) {
      const uint64_t Address = getAddress(I);
      Text.emit({0xa9bf7bfd, 0x910003fd, a64::bl(Address + 8, Address),
                 0xa8c17bfd, a64::ret()});
      while (Text.here() < getAddress(I + 1))
        Text.emit(a64::brk(1));
    }
    addData(Image, "__DATA,__got", GotAddress,
            std::string(8 * std::max(8u, NumFunctions), '\0'));
    if (!Tables.empty())
      addData(Image, "__TEXT,__gcc_except_tab", TablesAddress, Tables);
    if (!Entries.empty()) {
      Expected<std::string> Table = MachOUnwindInfo::build(
          Entries, TableEnd.value_or(getAddress(NumFunctions)), ImageBase);
      EXPECT_TRUE(static_cast<bool>(Table));
      if (Table)
        addData(Image, "__TEXT,__unwind_info", UnwindInfoAddress, *Table);
      else
        consumeError(Table.takeError());
    }
    if (!Image.create())
      return;
    for (unsigned I = 0; I < NumFunctions; ++I) {
      Functions.push_back(
          &Image.addFunction("function" + utostr(I), getAddress(I), 5));
      Functions.back()->setMaxSize(64);
    }
    if (Error E = Unwind.read(Image.getBC(), ImageBase)) {
      ADD_FAILURE() << toString(std::move(E));
      return;
    }
    IsValid = true;
  }

  static uint64_t getAddress(unsigned I) { return TextAddress + 64 * I; }

  /// Give the function \p I an unwind description.
  void setEntry(unsigned I, uint32_t Encoding, uint64_t Personality = 0,
                uint64_t LSDA = 0) {
    Unwind.setFunctionEntry(*Functions[I],
                            {getAddress(I), Encoding, Personality, LSDA});
  }

  AArch64TestImage Image;
  std::vector<BinaryFunction *> Functions;
  MachOUnwindRewriter Unwind;
  /// True if the image was created and its unwind information read.
  bool IsValid = false;
};

/// Pointers to personality routines.
constexpr uint64_t P1 = GotAddress, P2 = GotAddress + 8, P3 = GotAddress + 16,
                   P4 = GotAddress + 24, P5 = GotAddress + 32;

/// An exception table of 16 bytes without types whose call sites are
/// \p Records: start, length, landing pad and action of each one. The table
/// of the call sites ends \p Cut bytes before the end of the last one.
std::string makeTable(std::vector<std::array<uint8_t, 4>> Records,
                      uint8_t LPStartEncoding = dwarf::DW_EH_PE_omit,
                      unsigned Cut = 0) {
  std::string Table;
  Table += char(LPStartEncoding);
  if (LPStartEncoding != dwarf::DW_EH_PE_omit)
    Table.append(4, '\0');
  Table += char(dwarf::DW_EH_PE_omit);
  Table += char(dwarf::DW_EH_PE_uleb128);
  Table += char(4 * Records.size() - Cut);
  for (const std::array<uint8_t, 4> &Record : Records)
    Table.append(reinterpret_cast<const char *>(Record.data()), 4);
  Table.resize(16, '\0');
  return Table;
}

/// An exception table with one call site in \p Encoding, which has 2 or 4
/// bytes, with a landing pad.
std::string makeFixedSizeTable(uint8_t Encoding) {
  const unsigned Size = Encoding == dwarf::DW_EH_PE_udata2 ? 2 : 4;
  std::string Table;
  Table += char(dwarf::DW_EH_PE_omit);
  Table += char(dwarf::DW_EH_PE_omit);
  Table += char(Encoding);
  Table += char(3 * Size + 1);
  for (const uint8_t Value : {8, 4, 16}) {
    Table += char(Value);
    Table.append(Size - 1, '\0');
  }
  Table += '\0';
  Table.resize(32, '\0');
  return Table;
}

DenseSet<uint64_t> setOf(std::initializer_list<uint64_t> Values) {
  return DenseSet<uint64_t>(Values);
}

TEST(MachOUnwindRewriter, KnownPersonalities) {
  enum : uint64_t {
    WithPad = TablesAddress,
    WithoutPad = WithPad + 16,
    AtEnd = WithoutPad + 16,
    AfterInstructions = AtEnd + 16,
    AfterEnd = AfterInstructions + 16,
    TooLong = AfterEnd + 16,
    PadAfterEnd = TooLong + 16,
    Unordered = PadAfterEnd + 16,
    CutOff = Unordered + 16,
    WithBase = CutOff + 16,
    UnreadableBase = WithBase + 16,
    FourBytes = UnreadableBase + 16,
    TwoBytes = FourBytes + 32,
    NoSection = ImageBase + 0x20000,
  };
  const uint8_t Omit = dwarf::DW_EH_PE_omit;
  const std::string Tables =
      makeTable({{8, 4, 16, 0}}) + makeTable({{8, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {60, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {24, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {60, 8, 0, 0}}) + makeTable({{8, 100, 16, 0}}) +
      makeTable({{8, 4, 64, 0}}) + makeTable({{8, 8, 16, 0}, {12, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {12, 4, 0, 0}}, Omit, /*Cut=*/2) +
      makeTable({{8, 4, 16, 0}}, dwarf::DW_EH_PE_udata4) +
      makeTable({{8, 4, 16, 0}},
                dwarf::DW_EH_PE_textrel | dwarf::DW_EH_PE_udata4) +
      makeFixedSizeTable(dwarf::DW_EH_PE_udata4) +
      makeFixedSizeTable(dwarf::DW_EH_PE_udata2);
  UnwindImage Image({}, Tables);
  ASSERT_TRUE(Image.IsValid);

  // A function without a table does not make its routine one to check.
  Image.setEntry(0, ModeFrame, P1);
  EXPECT_TRUE(Image.Unwind.getPersonalitiesWithTables().empty());
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities({}).empty());

  // A routine of a language runtime is known by its name, whatever its
  // tables are.
  Image.setEntry(1, ModeFrame, P1, WithBase);
  EXPECT_EQ(Image.Unwind.getPersonalitiesWithTables(), setOf({P1}));
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities({}), setOf({P1}));
  for (const char *Name : {"___gxx_personality_v0", "___objc_personality_v0",
                           "___gcc_personality_v0", "_rust_eh_personality"}) {
    DenseMap<uint64_t, StringRef> Names;
    Names[P1] = Name;
    EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty()) << Name;
  }
  DenseMap<uint64_t, StringRef> Names;
  Names[P1] = "_other_personality";
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P1}));
  Names[P1] = "___gxx_personality_v0";

  // Another routine is known if all of its tables have the call sites of
  // the C++ runtime and one of them has a landing pad. A function of the
  // routine that has no table does not change that.
  Image.setEntry(2, ModeFrame, P2, WithoutPad);
  EXPECT_EQ(Image.Unwind.getPersonalitiesWithTables(), setOf({P1, P2}));
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P2}));
  Image.setEntry(3, ModeFrame, P2, WithPad);
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
  Names[P2] = "_other_personality";
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
  Image.setEntry(6, ModeFrame, P2);
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
  // Nor does a table that no routine reads.
  Image.setEntry(7, ModeFrame, 0, WithBase);
  EXPECT_EQ(Image.Unwind.getPersonalitiesWithTables(), setOf({P1, P2}));
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());

  // Call sites of the C++ runtime: in the function, to which the bytes up
  // to the next function belong, with values of four bytes or of a variable
  // length.
  for (const uint64_t Table : {AtEnd, AfterInstructions, FourBytes}) {
    Image.setEntry(4, ModeFrame, P2, Table);
    EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty())
        << "table at offset " << Table - TablesAddress;
  }
  // Not those of the C++ runtime: a call site or a landing pad after
  // the end of the function, call sites that are not in address
  // order, a table of call sites that ends inside one, a base of the
  // landing pads, also one that cannot be read, values of two bytes, and a
  // table that is not in a section.
  for (const uint64_t Table :
       {AfterEnd, TooLong, PadAfterEnd, Unordered, CutOff, WithBase,
        UnreadableBase, TwoBytes, NoSection}) {
    Image.setEntry(4, ModeFrame, P2, Table);
    EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P2}))
        << "table at offset " << Table - TablesAddress;
  }

  // The tables of one routine do not count for another one.
  Image.setEntry(5, ModeFrame, P3, WithPad);
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P2}));
  Image.Unwind.forgetFunction(*Image.Functions[4]);
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
}

using Personalities =
    SmallVector<uint64_t, MachOUnwindRewriter::MaxPersonalities>;

TEST(MachOUnwindRewriter, SelectedPersonalities) {
  // The unwind table of the input names P2 and P1, P2 twice.
  UnwindImage Image({{UnwindImage::getAddress(0), ModeFrame, P2, 0},
                     {UnwindImage::getAddress(1), ModeFrame, P1, 0},
                     {UnwindImage::getAddress(2), ModeFrame, P2, 0},
                     {UnwindImage::getAddress(3), ModeFrame, 0, 0}});
  ASSERT_TRUE(Image.IsValid);
  ASSERT_TRUE(Image.Unwind.hasInputTable());
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P2, P1}));

  // One more has room: that of the most functions, and of two with the
  // same number of functions that of the function that comes first.
  Image.setEntry(3, ModeFrame, P3);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P2, P1, P3}));
  Image.setEntry(4, ModeFrame, P4);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P2, P1, P3}));
  Image.setEntry(5, ModeFrame, P4);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P2, P1, P4}));
  Image.setEntry(6, ModeFrame, P3);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P2, P1, P3}));
  // A routine of the table is not added again, however many functions
  // name it.
  Image.setEntry(7, ModeFrame, P1);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P2, P1, P3}));
  UnwindImage Many({{UnwindImage::getAddress(0), ModeFrame, P2, 0}});
  ASSERT_TRUE(Many.IsValid);
  for (unsigned I = 0; I < 3; ++I)
    Many.setEntry(I, ModeFrame, P2);
  Many.setEntry(3, ModeFrame, P3);
  Many.setEntry(4, ModeFrame, P4);
  EXPECT_EQ(Many.Unwind.selectPersonalities(), Personalities({P2, P3, P4}));
}

TEST(MachOUnwindRewriter, SelectedPersonalitiesOfManyFunctions) {
  // Forty routines of one function each: those of the first functions.
  UnwindImage Image({}, "", 40);
  ASSERT_TRUE(Image.IsValid);
  for (unsigned I = 0; I < 40; ++I)
    Image.setEntry(I, ModeFrame, GotAddress + 8 * (39 - I));
  EXPECT_EQ(Image.Unwind.selectPersonalities(),
            Personalities({GotAddress + 8 * 39, GotAddress + 8 * 38,
                           GotAddress + 8 * 37}));
}

TEST(MachOUnwindRewriter, SelectedPersonalitiesWithoutTable) {
  // No unwind table: the three of the most functions, the function that
  // comes first for the same number.
  UnwindImage Image;
  ASSERT_TRUE(Image.IsValid);
  EXPECT_TRUE(Image.Unwind.selectPersonalities().empty());
  Image.setEntry(0, ModeFrame, P5);
  Image.setEntry(1, ModeFrame, P4);
  Image.setEntry(2, ModeFrame, P3);
  Image.setEntry(3, ModeFrame, P2);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P5, P4, P3}));
  Image.setEntry(4, ModeFrame, P2);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P2, P5, P4}));
  Image.setEntry(5, ModeFrame, P3);
  Image.setEntry(6, ModeFrame, P3);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P3, P2, P5}));
  // A function without a personality routine does not count.
  Image.setEntry(7, ModeFrame);
  EXPECT_EQ(Image.Unwind.selectPersonalities(), Personalities({P3, P2, P5}));

  UnwindImage Few;
  ASSERT_TRUE(Few.IsValid);
  for (unsigned I = 0; I < 3; ++I)
    Few.setEntry(I, ModeFrame);
  Few.setEntry(3, ModeFrame, P1);
  EXPECT_EQ(Few.Unwind.selectPersonalities(), Personalities({P1}));
}

/// The address of the new code.
constexpr uint64_t NewSegmentAddress = ImageBase + 0x100000;

using TableBudget = MachOUnwindRewriter::TableBudget;
using Indices = std::vector<unsigned>;

/// An image whose functions have their instructions and blocks, as they do
/// when the passes run, and are emitted in the order \p Order.
class BudgetImage : public UnwindImage {
public:
  /// The functions \p WithoutBlocks are not disassembled.
  explicit BudgetImage(ArrayRef<unsigned> Order,
                       ArrayRef<unsigned> WithoutBlocks = {},
                       unsigned NumFunctions = 8,
                       ArrayRef<CompactUnwindEntry> Entries = {})
      : UnwindImage(Entries, "", NumFunctions) {
    if (!IsValid)
      return;
    BinaryFunctionListType Output;
    for (unsigned I = 0; I < Functions.size(); ++I) {
      if (is_contained(WithoutBlocks, I))
        continue;
      cantFail(Functions[I]->disassemble());
      cantFail(Functions[I]->buildCFG(/*AllocatorId=*/0));
    }
    for (const unsigned I : Order)
      Output.push_back(Functions[I]);
    Image.getBC().updateOutputBinaryFunctions(std::move(Output));
  }

  Indices getIndices(ArrayRef<const BinaryFunction *> List) {
    Indices Result;
    for (const BinaryFunction *Function : List)
      Result.push_back(llvm::find(Functions, Function) - Functions.begin());
    return Result;
  }

  /// Return the size that a budget for new code at \p Segment has for the
  /// functions \p Emitted: the size of the unwind table for code of the
  /// sizes of the functions, one after the other after the code of the
  /// input, and 16 bytes for every 16 MB of code.
  uint64_t getExpectedSize(ArrayRef<unsigned> Emitted,
                           uint64_t Segment = NewSegmentAddress) {
    const uint64_t Start =
        std::max(Segment, Unwind.getInputTable().getEndAddress());
    std::vector<MachOUnwindRewriter::UnwindRange> Ranges;
    uint64_t Address = Start;
    for (const unsigned I : Emitted) {
      CompactUnwindEntry Entry =
          Unwind.getFunctionEntries().lookup(Functions[I]);
      if (Entry.LSDA)
        Entry.LSDA = Address;
      const uint64_t End = Address + Functions[I]->getSize();
      Ranges.push_back({Address, End, Entry});
      Address = End;
    }
    Expected<std::string> Table =
        Unwind.buildUnwindInfo(std::move(Ranges), Segment);
    if (!Table) {
      ADD_FAILURE() << toString(Table.takeError());
      return 0;
    }
    return Table->size() + 16 * ((Address - Start) >> 24);
  }
};

TEST(MachOUnwindRewriter, BudgetCandidates) {
  // A candidate is emitted and has unwind information. The ones that
  // execute most come first, in the order of the output for the same count.
  BudgetImage Image({0, 1, 2, 3, 4, 5});
  ASSERT_TRUE(Image.IsValid);
  Image.setEntry(0, ModeFrame);
  Image.setEntry(1, 0);
  Image.setEntry(2, ModeFrame | 1);
  Image.setEntry(3, ModeFrame | 2);
  Image.setEntry(4, ModeFrame | 3);
  Image.setEntry(6, ModeFrame | 4);
  Image.Functions[0]->setExecutionCount(5);
  Image.Functions[2]->setExecutionCount(9);
  Image.Functions[3]->setExecutionCount(5);
  Image.Functions[4]->setExecutionCount(20);
  Image.Functions[4]->setIgnored();
  Image.Functions[6]->setExecutionCount(30);
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  EXPECT_EQ(Budget.getNumFunctions(), 3u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()), Indices({2, 0, 3}));
}

TEST(MachOUnwindRewriter, BudgetCandidatesOfManyFunctions) {
  // Forty functions that execute equally often stay in the order of the
  // output.
  Indices Order;
  for (unsigned I = 0; I < 40; ++I)
    Order.push_back(I * 7 % 40);
  BudgetImage Image(Order, {}, 40);
  ASSERT_TRUE(Image.IsValid);
  for (unsigned I = 0; I < 40; ++I)
    Image.setEntry(I, ModeFrame | 1);
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()), Order);
}

TEST(MachOUnwindRewriter, BudgetSizes) {
  BudgetImage Image({0, 1, 2, 3, 4, 5, 6, 7});
  ASSERT_TRUE(Image.IsValid);
  // Every function is unwound in its own way, so that every one of them
  // needs an entry. The function 7 has no unwind information: its new code
  // is emitted whichever functions the table has room for.
  for (unsigned I = 0; I < 7; ++I) {
    Image.setEntry(I, ModeFrame | (I + 1));
    Image.Functions[I]->setExecutionCount(100 - I);
  }
  Image.setEntry(7, 0);
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  ASSERT_EQ(Budget.getNumFunctions(), 7u);
  std::vector<uint64_t> Sizes;
  for (unsigned N = 0; N <= 7; ++N) {
    Indices Emitted;
    for (unsigned I = 0; I < N; ++I)
      Emitted.push_back(I);
    Emitted.push_back(7);
    Sizes.push_back(Budget.getSize(N));
    EXPECT_EQ(Sizes[N], Image.getExpectedSize(Emitted)) << N;
  }
  for (unsigned N = 0; N < 7; ++N)
    EXPECT_LT(Sizes[N], Sizes[N + 1]) << N;

  // As many functions as have room, starting with the ones that execute
  // most. The table has no room for all of them.
  for (unsigned N = 0; N < 7; ++N) {
    EXPECT_EQ(Budget.fit(Sizes[N]), N);
    EXPECT_EQ(Budget.fit(Sizes[N + 1] - 1), N);
  }
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({0, 1, 2, 3, 4, 5, 6}));
}

TEST(MachOUnwindRewriter, BudgetOfOtherCode) {
  // Functions that are not emitted (3 is not simple and has its blocks, 4
  // is ignored), a function without blocks (5) and one without an unwind
  // description (6) add nothing.
  {
    BudgetImage Image({0, 1, 2, 3, 4, 5, 6, 7}, {5});
    ASSERT_TRUE(Image.IsValid);
    for (unsigned I = 0; I < 7; ++I) {
      Image.setEntry(I, ModeFrame | (I + 1));
      Image.Functions[I]->setExecutionCount(100 - I);
    }
    Image.Functions[3]->setSimple(false);
    Image.Functions[4]->setIgnored();
    Image.Unwind.forgetFunction(*Image.Functions[6]);
    Image.setEntry(7, 0);
    TableBudget Budget(Image.Unwind, NewSegmentAddress);
    EXPECT_EQ(Image.getIndices(Budget.getFunctions()), Indices({0, 1, 2, 5}));
    EXPECT_EQ(Budget.getSize(0), Image.getExpectedSize({7}));
    EXPECT_EQ(Budget.getSize(3), Image.getExpectedSize({0, 1, 2, 7}));
    EXPECT_EQ(Budget.getSize(4), Image.getExpectedSize({0, 1, 2, 7}));
  }

  // New code with an exception table needs an entry for the table.
  {
    BudgetImage Image({0, 1, 7});
    ASSERT_TRUE(Image.IsValid);
    Image.setEntry(0, ModeFrame | 1, P1, TablesAddress);
    Image.setEntry(1, ModeFrame | 2, P1);
    Image.setEntry(7, 0);
    const uint64_t WithTable =
        TableBudget(Image.Unwind, NewSegmentAddress).getSize(2);
    EXPECT_EQ(WithTable, Image.getExpectedSize({0, 1, 7}));
    Image.setEntry(0, ModeFrame | 1, P1);
    EXPECT_GT(WithTable,
              TableBudget(Image.Unwind, NewSegmentAddress).getSize(2));
  }

  // No table names four personality routines: there is no size for it.
  {
    BudgetImage Image({0, 1, 2, 3});
    ASSERT_TRUE(Image.IsValid);
    for (unsigned I = 0; I < 4; ++I)
      Image.setEntry(I, ModeFrame, GotAddress + 8 * I);
    TableBudget Budget(Image.Unwind, NewSegmentAddress);
    EXPECT_EQ(Budget.getSize(3), Image.getExpectedSize({0, 1, 2}));
    EXPECT_EQ(Budget.getSize(4), UINT64_MAX);
  }

  // 16 bytes more for every 16 MB of new code. The image does not have that
  // much code: the function is given the size.
  {
    BudgetImage Image({0, 7});
    ASSERT_TRUE(Image.IsValid);
    Image.setEntry(0, ModeFrame | 1);
    Image.setEntry(7, 0);
    TableBudget Small(Image.Unwind, NewSegmentAddress);
    Image.Functions[0]->setSize(uint64_t(1) << 24);
    TableBudget Large(Image.Unwind, NewSegmentAddress);
    EXPECT_EQ(Large.getSize(1), Image.getExpectedSize({0, 7}));
    EXPECT_GE(Large.getSize(1), Small.getSize(1) + 16);
  }

  // The new code is after all code that the unwind table of the input
  // describes.
  {
    BudgetImage Image({0, 7}, {}, 8,
                      {{UnwindImage::getAddress(0), ModeFrame, 0, 0}});
    ASSERT_TRUE(Image.IsValid);
    Image.setEntry(0, ModeFrame | 1);
    Image.setEntry(7, 0);
    TableBudget Budget(Image.Unwind, TextAddress);
    EXPECT_EQ(Budget.getSize(1), Image.getExpectedSize({0, 7}, TextAddress));
    EXPECT_LT(Budget.getSize(1), UINT32_MAX);
  }
}

TEST(MachOUnwindRewriter, BudgetOrder) {
  // The functions are emitted in the order 0, 4, 1, 5, 2, 6: alternately
  // one with each of two encodings. New code that is unwound the same way
  // shares an entry if it is consecutive, so the first three by address
  // need one entry and the first three of the output need three.
  BudgetImage Image({0, 4, 1, 5, 2, 6});
  ASSERT_TRUE(Image.IsValid);
  for (unsigned I = 0; I < 3; ++I) {
    Image.setEntry(I, ModeFrame | 1);
    Image.setEntry(4 + I, ModeFrame | 2);
  }
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  ASSERT_EQ(Budget.getNumFunctions(), 6u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({0, 4, 1, 5, 2, 6}));
  const uint64_t OneEntry = Budget.getSize(1);
  ASSERT_LT(OneEntry, Budget.getSize(2));
  EXPECT_EQ(Budget.fit(OneEntry), 3u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({0, 1, 2, 4, 5, 6}));
  // The sizes are those of the new order.
  EXPECT_EQ(Budget.getSize(3), OneEntry);
  EXPECT_EQ(Budget.getSize(4), Image.getExpectedSize({0, 4, 1, 2}));

  // The order of the addresses is used if it has room for more functions.
  // Otherwise the order and the sizes stay.
  TableBudget SameFit(Image.Unwind, NewSegmentAddress);
  std::vector<uint64_t> Sizes;
  for (unsigned N = 0; N <= 6; ++N)
    Sizes.push_back(SameFit.getSize(N));
  EXPECT_EQ(SameFit.fit(Sizes[4]), 4u);
  EXPECT_EQ(Image.getIndices(SameFit.getFunctions()),
            Indices({0, 4, 1, 5, 2, 6}));
  for (unsigned N = 0; N <= 6; ++N)
    EXPECT_EQ(SameFit.getSize(N), Sizes[N]) << N;

  // It is the order of functions that execute equally often.
  Image.Functions[4]->setExecutionCount(7);
  TableBudget ByCount(Image.Unwind, NewSegmentAddress);
  EXPECT_EQ(Image.getIndices(ByCount.getFunctions()),
            Indices({4, 0, 1, 5, 2, 6}));
  EXPECT_EQ(ByCount.fit(OneEntry), 1u);
  EXPECT_EQ(Image.getIndices(ByCount.getFunctions()),
            Indices({4, 0, 1, 5, 2, 6}));
}

} // namespace
