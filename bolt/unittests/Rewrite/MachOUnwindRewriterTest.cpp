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
// name, the functions that the table has room for, and the entries of the input
// that a table without room leaves out. The images are code and data at chosen
// addresses, not Mach-O files.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "AArch64TestImage.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Passes/FarStubSafety.h"
#include "bolt/Utils/CommandLineOpts.h"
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
#include <climits>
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
  /// input, 64 bytes for the startup code and for each of \p NumExitStubs
  /// wrappers of exit routines, and 16 bytes for every 16 MB of code.
  ///
  /// With \p LiveEntries, the table has these entries for the code of the
  /// input and is built for its size. The size of the code of a function
  /// is then the bound of the size of its new code, and the table has 24
  /// bytes more, and 24 for every 16 MB of code.
  uint64_t getExpectedSize(
      ArrayRef<unsigned> Emitted, unsigned NumExitStubs = 0,
      uint64_t Segment = NewSegmentAddress,
      const std::vector<CompactUnwindEntry> *LiveEntries = nullptr) {
    const uint64_t Start =
        std::max(Segment, Unwind.getInputTable().getEndAddress());
    std::vector<MachOUnwindRewriter::UnwindRange> Ranges;
    uint64_t Address = Start;
    for (const unsigned I : Emitted) {
      CompactUnwindEntry Entry =
          Unwind.getFunctionEntries().lookup(Functions[I]);
      if (Entry.LSDA)
        Entry.LSDA = Address;
      const uint64_t End =
          Address +
          (LiveEntries
               ? alignTo(FarStubSafety::getMaxNewCodeSize(*Functions[I]), 4)
               : Functions[I]->getSize());
      Ranges.push_back({Address, End, Entry});
      Address = End;
    }
    Expected<std::string> Table =
        Unwind.buildUnwindInfo(std::move(Ranges), Segment, {}, LiveEntries);
    if (!Table) {
      ADD_FAILURE() << toString(Table.takeError());
      return 0;
    }
    const uint64_t NumPieces = (Address - Start) >> 24;
    return Table->size() + 64 * (1 + NumExitStubs) +
           (LiveEntries ? 24 * (1 + NumPieces) : 16 * NumPieces);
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
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0);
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
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0);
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
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0);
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

  // Room for the startup code and for every wrapper of an exit routine.
  TableBudget WithHooks(Image.Unwind, NewSegmentAddress, 2);
  for (unsigned N = 0; N <= 7; ++N)
    EXPECT_EQ(WithHooks.getSize(N), Sizes[N] + 128) << N;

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
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0);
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
        TableBudget(Image.Unwind, NewSegmentAddress, 0).getSize(2);
    EXPECT_EQ(WithTable, Image.getExpectedSize({0, 1, 7}));
    Image.setEntry(0, ModeFrame | 1, P1);
    EXPECT_GT(WithTable,
              TableBudget(Image.Unwind, NewSegmentAddress, 0).getSize(2));
  }

  // No table names four personality routines: there is no size for it.
  {
    BudgetImage Image({0, 1, 2, 3});
    ASSERT_TRUE(Image.IsValid);
    for (unsigned I = 0; I < 4; ++I)
      Image.setEntry(I, ModeFrame, GotAddress + 8 * I);
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0);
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
    TableBudget Small(Image.Unwind, NewSegmentAddress, 0);
    Image.Functions[0]->setSize(uint64_t(1) << 24);
    TableBudget Large(Image.Unwind, NewSegmentAddress, 0);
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
    TableBudget Budget(Image.Unwind, TextAddress, 0);
    EXPECT_EQ(Budget.getSize(1), Image.getExpectedSize({0, 7}, 0, TextAddress));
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
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0);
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
  TableBudget SameFit(Image.Unwind, NewSegmentAddress, 0);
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
  TableBudget ByCount(Image.Unwind, NewSegmentAddress, 0);
  EXPECT_EQ(Image.getIndices(ByCount.getFunctions()),
            Indices({4, 0, 1, 5, 2, 6}));
  EXPECT_EQ(ByCount.fit(OneEntry), 1u);
  EXPECT_EQ(Image.getIndices(ByCount.getFunctions()),
            Indices({4, 0, 1, 5, 2, 6}));
}

using DeadCode = MachOUnwindRewriter::DeadCode;
using Rows = std::vector<std::array<uint64_t, 4>>;

/// An image whose functions have the entries of the unwind table of the
/// input. The first \p NumEmitted functions are emitted into the first
/// section of the new code, the other ones are not emitted.
class ReuseImage : public BudgetImage {
public:
  ReuseImage(ArrayRef<unsigned> Order, ArrayRef<CompactUnwindEntry> Entries,
             unsigned NumFunctions = 16, unsigned NumEmitted = 8)
      : BudgetImage(Order, {}, NumFunctions, Entries) {
    if (!IsValid)
      return;
    for (unsigned I = 0; I < NumFunctions; ++I) {
      Functions[I]->setCodeSectionName(Image.getBC().getMainCodeSectionName());
      if (I >= NumEmitted)
        Functions[I]->setIgnored();
      if (const CompactUnwindEntry *Entry =
              Unwind.getInputTable().getEntryFor(getAddress(I)))
        setEntry(I, Entry->Encoding, Entry->Personality, Entry->LSDA);
    }
  }

  /// An entry for each one of 16 functions. The first 8 ones have an
  /// encoding each. The encodings of the other ones make the size of a table
  /// easy to compute: all but the last one of the 8 are encodings of two
  /// entries, which the table has 4 bytes for wherever they are used, and no
  /// entry is unwound like the one before it.
  static std::vector<CompactUnwindEntry> getOwnEntries() {
    std::vector<CompactUnwindEntry> Entries;
    for (unsigned I = 0; I < 8; ++I)
      Entries.push_back({getAddress(I), ModeFrame | (I + 1), 0, 0});
    Entries.push_back({getAddress(8), ModeFrame | 10, 0, 0});
    for (unsigned I = 0; I < 7; ++I)
      Entries.push_back({getAddress(9 + I), ModeFrame | (I + 1), 0, 0});
    return Entries;
  }

  /// The entries of the input that are left if the code of the functions
  /// \p Dead does not run.
  std::vector<CompactUnwindEntry> getLiveEntries(ArrayRef<unsigned> Dead) {
    return Unwind.getLiveInputEntries(
        Unwind.getEntryFunctions(), [&](const BinaryFunction &Function) {
          return is_contained(Dead, llvm::find(Functions, &Function) -
                                        Functions.begin());
        });
  }

  /// The address in the code, the encoding, the personality routine and
  /// the exception table of \p Entries.
  static Rows getRows(ArrayRef<CompactUnwindEntry> Entries) {
    Rows Result;
    for (const CompactUnwindEntry &Entry : Entries)
      Result.push_back({Entry.Address - TextAddress, Entry.Encoding,
                        Entry.Personality, Entry.LSDA});
    return Result;
  }

  Rows getLiveRows(ArrayRef<unsigned> Dead) {
    return getRows(getLiveEntries(Dead));
  }

  DenseSet<const BinaryFunction *> getSet(ArrayRef<unsigned> Indices) {
    DenseSet<const BinaryFunction *> Set;
    for (const unsigned I : Indices)
      Set.insert(Functions[I]);
    return Set;
  }
};

/// The row of the entry of the function \p I, and of an entry without unwind
/// information there.
std::array<uint64_t, 4> row(unsigned I, uint32_t Encoding,
                            uint64_t Personality = 0, uint64_t LSDA = 0) {
  return {uint64_t(64) * I, Encoding, Personality, LSDA};
}
std::array<uint64_t, 4> none(unsigned I) { return row(I, 0); }

/// The results of forEachInputLandingPad() for an image.
struct InputLandingPads {
  bool AreRead = false;
  std::vector<std::pair<uint64_t, uint64_t>> LandingPads;
  DenseSet<uint64_t> Personalities;
};

/// Read the landing pads of an image with the function \p F, whose FDE
/// names the exception table \p Table, and with a second FDE that has no
/// exception table. With \p IsTableInEHFrame the FDE names a copy of the
/// table that is in the section of the FDEs, after the entry that ends
/// them.
InputLandingPads readLandingPads(const DwarfFunction &F,
                                 const std::string &Table,
                                 bool IsTableInEHFrame = false) {
  AArch64TestImage Image;
  AArch64TestImage::Section &Text =
      Image.addSection("__TEXT,__text", TextAddress);
  for (const uint32_t Word : F.Code)
    Text.emit(Word);
  while (Text.here() < TextAddress + 64)
    Text.emit(a64::brk(1));
  Text.emit(a64::ret());
  addData(Image, "__DATA,__got", GotAddress, std::string(16, '\0'));
  addData(Image, "__TEXT,__gcc_except_tab", TablesAddress, Table);
  auto getEHFrame = [&](uint64_t LSDA) {
    EHFrameBuilder EHFrame;
    const uint64_t CIE = EHFrame.add(F.CIE);
    const bool HasLSDA = StringRef(F.CIE.Augmentation).contains('L');
    EHFrame.addFDE(CIE, TextAddress, 4 * F.Code.size(), F.Program, HasLSDA,
                   LSDA);
    EHFrame.addFDE(CIE, TextAddress + 64, 4, "", HasLSDA);
    return EHFrame.get();
  };
  std::string EHFrame = getEHFrame(F.LSDA);
  if (IsTableInEHFrame)
    EHFrame = getEHFrame(EHFrameAddress + EHFrame.size()) + Table;
  addData(Image, "__TEXT,__eh_frame", EHFrameAddress, EHFrame);
  InputLandingPads Result;
  if (!Image.create()) {
    ADD_FAILURE() << "no image";
    return Result;
  }
  Image.addFunction("function", TextAddress, F.Code.size());
  MachOUnwindRewriter Unwind;
  if (Error E = Unwind.read(Image.getBC(), ImageBase)) {
    ADD_FAILURE() << toString(std::move(E));
    return Result;
  }
  Result.AreRead = Unwind.forEachInputLandingPad(
      [&](uint64_t Address, uint64_t LandingPad) {
        Result.LandingPads.emplace_back(Address, LandingPad);
      },
      Result.Personalities);
  return Result;
}

TEST(MachOUnwindRewriter, InputLandingPads) {
  using LandingPads = std::vector<std::pair<uint64_t, uint64_t>>;
  // Two call sites: the first instruction, with a landing pad 12 bytes
  // after the start of the function, and the second one, without one.
  const std::string Table("\xff\xff\x01\x08\x00\x04\x0c\x00\x04\x04\x00\x00",
                          12);
  DwarfFunction F;
  F.CIE.Augmentation = "zPLR";
  F.CIE.Personality = GotAddress;
  F.LSDA = TablesAddress;
  {
    const InputLandingPads Found = readLandingPads(F, Table);
    EXPECT_TRUE(Found.AreRead);
    EXPECT_EQ(Found.LandingPads,
              LandingPads({{TextAddress, TextAddress + 12}}));
    EXPECT_EQ(Found.Personalities, DenseSet<uint64_t>({GotAddress}));
  }
  // A table in the section of the FDEs: the pointer to it is not that of an FDE
  // without a table, which is 0.
  {
    const InputLandingPads Found =
        readLandingPads(F, Table, /*IsTableInEHFrame=*/true);
    EXPECT_TRUE(Found.AreRead);
    EXPECT_EQ(Found.LandingPads,
              LandingPads({{TextAddress, TextAddress + 12}}));
  }
  // Bytes that are not an exception table: call sites in no encoding, and a
  // base of the landing pads in none.
  EXPECT_FALSE(readLandingPads(F, std::string(16, '\xff')).AreRead);
  EXPECT_FALSE(readLandingPads(F, "\x50" + std::string(15, '\0')).AreRead);
  // Landing pads relative to an address that the table has a pointer to,
  // and call sites that are not unsigned numbers: the reader does not read
  // these as the runtime does.
  EXPECT_FALSE(
      readLandingPads(
          F,
          std::string("\x9b\x00\x10\x00\x00\xff\x01\x04\x00\x04\x0c\x00", 12))
          .AreRead);
  EXPECT_FALSE(readLandingPads(F, std::string("\xff\xff\x0b\x0d", 4) +
                                      std::string("\x00\x00\x00\x00", 4) +
                                      std::string("\x04\x00\x00\x00", 4) +
                                      std::string("\x0c\x00\x00\x00", 4) +
                                      std::string("\x00", 1))
                   .AreRead);
  // An exception table that is in no section.
  {
    DwarfFunction Outside = F;
    Outside.LSDA = ImageBase + 0x20000;
    EXPECT_FALSE(readLandingPads(Outside, Table).AreRead);
  }
  // A pointer to the exception table that the reader does not follow.
  {
    DwarfFunction Indirect = F;
    Indirect.CIE.LSDAEncoding = dwarf::DW_EH_PE_indirect | PCRel8;
    EXPECT_FALSE(readLandingPads(Indirect, Table).AreRead);
  }
  // The address of the personality routine instead of the address of a
  // pointer to it.
  {
    DwarfFunction Direct = F;
    Direct.CIE.PersonalityEncoding =
        dwarf::DW_EH_PE_pcrel | dwarf::DW_EH_PE_sdata4;
    EXPECT_FALSE(readLandingPads(Direct, Table).AreRead);
  }
  // No personality routine.
  {
    DwarfFunction Plain = F;
    Plain.CIE.Augmentation = "zLR";
    const InputLandingPads Found = readLandingPads(Plain, Table);
    EXPECT_TRUE(Found.AreRead);
    EXPECT_EQ(Found.LandingPads,
              LandingPads({{TextAddress, TextAddress + 12}}));
    EXPECT_TRUE(Found.Personalities.empty());
  }
  // No exception table: nothing to read.
  {
    DwarfFunction Without = F;
    Without.LSDA = 0;
    const InputLandingPads Found = readLandingPads(Without, Table);
    EXPECT_TRUE(Found.AreRead);
    EXPECT_TRUE(Found.LandingPads.empty());
    EXPECT_TRUE(Found.Personalities.empty());
  }
}

TEST(MachOUnwindRewriter, EntryFunctions) {
  // An entry for two functions, one that starts inside a function and
  // one for the rest of the code.
  // The last one starts in the padding after the code of the function 5.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7},
                   {{UnwindImage::getAddress(0), ModeFrame | 1, 0, 0},
                    {UnwindImage::getAddress(2), ModeFrame | 2, 0, 0},
                    {UnwindImage::getAddress(2) + 8, ModeFrame | 3, 0, 0},
                    {UnwindImage::getAddress(3), ModeFrame | 4, 0, 0},
                    {UnwindImage::getAddress(5) + 32, ModeFrame | 5, 0, 0}},
                   8);
  ASSERT_TRUE(Image.IsValid);
  using Ranges = std::vector<std::pair<uint32_t, uint32_t>>;
  {
    const MachOUnwindRewriter::EntryFunctions Found =
        Image.Unwind.getEntryFunctions();
    EXPECT_EQ(Image.getIndices(Found.Functions),
              Indices({0, 1, 2, 2, 3, 4, 5, 5, 6, 7}));
    EXPECT_EQ(Found.Ranges, Ranges({{0, 2}, {2, 3}, {3, 4}, {4, 7}, {7, 10}}));
  }

  // The code of the functions is not all that the first entry describes:
  // bytes follow the first function that are not code of a function. The
  // other entries end where the code of a function ends.
  Image.Functions[0]->setMaxSize(60);
  Image.Functions[7]->setMaxSize(60);
  {
    const MachOUnwindRewriter::EntryFunctions Found =
        Image.Unwind.getEntryFunctions();
    EXPECT_EQ(Image.getIndices(Found.Functions), Indices({2, 2, 3, 4, 5}));
    EXPECT_EQ(Found.Ranges, Ranges({{0, 0}, {0, 1}, {1, 2}, {2, 5}, {5, 5}}));
  }
}

TEST(MachOUnwindRewriter, LiveInputEntries) {
  // The functions 2 and 3 have one entry, 4 has DWARF unwind information
  // and 5 an exception table.
  const std::vector<CompactUnwindEntry> Entries = {
      {UnwindImage::getAddress(0), ModeFrame | 1, 0, 0},
      {UnwindImage::getAddress(1), ModeFrame | 2, 0, 0},
      {UnwindImage::getAddress(2), ModeFrame | 3, 0, 0},
      {UnwindImage::getAddress(4), ModeDwarf | 0x40, 0, 0},
      {UnwindImage::getAddress(5), ModeFrame | 4, P1, TablesAddress},
      {UnwindImage::getAddress(6), ModeFrame | 5, 0, 0},
      {UnwindImage::getAddress(7), ModeFrame | 1, 0, 0}};
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries, 8);
  ASSERT_TRUE(Image.IsValid);
  const auto E0 = row(0, ModeFrame | 1), E1 = row(1, ModeFrame | 2),
             E2 = row(2, ModeFrame | 3), E4 = row(4, ModeDwarf | 0x40),
             E5 = row(5, ModeFrame | 4, P1, TablesAddress),
             E6 = row(6, ModeFrame | 5), E7 = row(7, ModeFrame | 1);

  // All the code can run: the entries of the input.
  EXPECT_EQ(Image.getLiveRows({}), Rows({E0, E1, E2, E4, E5, E6, E7}));

  // The entry before a dead one extends over the dead code.
  EXPECT_EQ(Image.getLiveRows({1}), Rows({E0, E2, E4, E5, E6, E7}));
  EXPECT_EQ(Image.getLiveRows({6}), Rows({E0, E1, E2, E4, E5, E7}));
  // With its exception table and its personality routine.
  EXPECT_EQ(Image.getLiveRows({4, 5}), Rows({E0, E1, E2, E6, E7}));

  // The table starts where it started.
  EXPECT_EQ(Image.getLiveRows({0}), Rows({none(0), E1, E2, E4, E5, E6, E7}));
  EXPECT_EQ(Image.getLiveRows({0, 1}), Rows({none(0), E2, E4, E5, E6, E7}));

  // An entry is dead if all its functions are.
  EXPECT_EQ(Image.getLiveRows({2}), Rows({E0, E1, E2, E4, E5, E6, E7}));
  EXPECT_EQ(Image.getLiveRows({3}), Rows({E0, E1, E2, E4, E5, E6, E7}));
  EXPECT_EQ(Image.getLiveRows({2, 3}), Rows({E0, E1, E4, E5, E6, E7}));

  // An entry that names an FDE is for the code of the FDE only: dead code
  // after it has no unwind information, in one entry.
  EXPECT_EQ(Image.getLiveRows({5}), Rows({E0, E1, E2, E4, none(5), E6, E7}));
  EXPECT_EQ(Image.getLiveRows({5, 6}), Rows({E0, E1, E2, E4, none(5), E7}));
  EXPECT_EQ(Image.getLiveRows({5, 6, 7}), Rows({E0, E1, E2, E4, none(5)}));
  // The entry that names the FDE is dead like any other one.
  EXPECT_EQ(Image.getLiveRows({4}), Rows({E0, E1, E2, E5, E6, E7}));

  // The entries that are left are merged like a linker merges them.
  EXPECT_EQ(Image.getLiveRows({1, 2, 3, 4, 5, 6}), Rows({E0}));
  EXPECT_EQ(Image.getLiveRows({0, 1, 2, 3, 4, 5, 6, 7}), Rows({none(0)}));

  // Code that is not the code of a function is not known to be dead.
  Image.Functions[1]->setMaxSize(32);
  EXPECT_EQ(Image.getLiveRows({0, 1, 2, 3, 4, 5, 6, 7}), Rows({none(0), E1}));
  EXPECT_EQ(Image.getLiveRows({0, 1, 2, 3, 5, 6, 7}),
            Rows({none(0), E1, E4, none(5)}));
}

TEST(MachOUnwindRewriter, LiveInputEntriesThatShareNothing) {
  // An entry with an exception table or a personality routine stays an
  // entry of its own, and so does the one after it; entries without unwind
  // information are one. All entries but the last one have one encoding.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7},
                   {{UnwindImage::getAddress(0), ModeFrame, 0, 0},
                    {UnwindImage::getAddress(1), ModeFrame, 0, TablesAddress},
                    {UnwindImage::getAddress(2), ModeFrame, 0, 0},
                    {UnwindImage::getAddress(3), ModeFrame, P1, 0},
                    {UnwindImage::getAddress(4), ModeFrame, 0, 0},
                    {UnwindImage::getAddress(5), ModeFrame, 0, 0},
                    {UnwindImage::getAddress(6), ModeFrame | 1, 0, 0},
                    {UnwindImage::getAddress(7), 0, 0, 0}},
                   8);
  ASSERT_TRUE(Image.IsValid);
  EXPECT_EQ(Image.getLiveRows({}),
            Rows({row(0, ModeFrame), row(1, ModeFrame, 0, TablesAddress),
                  row(2, ModeFrame), row(3, ModeFrame, P1), row(4, ModeFrame),
                  row(6, ModeFrame | 1), none(7)}));
  EXPECT_EQ(Image.getLiveRows({6}),
            Rows({row(0, ModeFrame), row(1, ModeFrame, 0, TablesAddress),
                  row(2, ModeFrame), row(3, ModeFrame, P1), row(4, ModeFrame),
                  none(7)}));
  EXPECT_EQ(Image.getLiveRows({1, 2, 3}),
            Rows({row(0, ModeFrame), row(6, ModeFrame | 1), none(7)}));
  EXPECT_EQ(Image.getLiveRows({0, 1, 2, 3, 4, 5, 6}), Rows({none(0)}));

  // An entry that starts inside a function is dead with the function.
  ReuseImage Inside({0, 1, 2, 3, 4, 5, 6, 7},
                    {{UnwindImage::getAddress(0), ModeFrame | 1, 0, 0},
                     {UnwindImage::getAddress(1), ModeFrame | 2, 0, 0},
                     {UnwindImage::getAddress(1) + 8, ModeFrame | 3, 0, 0},
                     {UnwindImage::getAddress(2), ModeFrame | 4, 0, 0}},
                    8);
  ASSERT_TRUE(Inside.IsValid);
  EXPECT_EQ(Inside.getLiveRows({1}),
            Rows({row(0, ModeFrame | 1), row(2, ModeFrame | 4)}));
  EXPECT_EQ(
      Inside.getLiveRows({0, 2, 3, 4, 5, 6, 7}),
      Rows({none(0), row(1, ModeFrame | 2), {64 + 8, ModeFrame | 3, 0, 0}}));
  EXPECT_EQ(Inside.getLiveRows({0, 2, 3, 4, 5, 6}),
            Rows({none(0),
                  row(1, ModeFrame | 2),
                  {64 + 8, ModeFrame | 3, 0, 0},
                  row(2, ModeFrame | 4)}));
}

TEST(MachOUnwindRewriter, TableWithLiveInputEntries) {
  // The table for new code has the given entries for the code of the input.
  std::vector<CompactUnwindEntry> Entries;
  for (unsigned I = 0; I < 8; ++I)
    Entries.push_back({UnwindImage::getAddress(I), ModeFrame | (I + 1), 0, 0});
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries, 8);
  ASSERT_TRUE(Image.IsValid);
  const std::vector<CompactUnwindEntry> Live = Image.getLiveEntries({0, 2, 3});
  const CompactUnwindEntry New = {0, ModeFrame | 3, 0, 0};
  Expected<std::string> Table = Image.Unwind.buildUnwindInfo(
      {{NewSegmentAddress, NewSegmentAddress + 20, New}}, NewSegmentAddress, {},
      &Live);
  ASSERT_TRUE(static_cast<bool>(Table)) << toString(Table.takeError());
  MachOUnwindInfo Parsed;
  ASSERT_FALSE(errorToBool(Parsed.parse(*Table, ImageBase)));
  EXPECT_EQ(ReuseImage::getRows(Parsed.entries()),
            Rows({none(0),
                  row(1, ModeFrame | 2),
                  row(4, ModeFrame | 5),
                  row(5, ModeFrame | 6),
                  row(6, ModeFrame | 7),
                  row(7, ModeFrame | 8),
                  none(8),
                  {NewSegmentAddress - TextAddress, ModeFrame | 3, 0, 0}}));
  EXPECT_EQ(Parsed.getEndAddress(), NewSegmentAddress + 20);
}

TEST(MachOUnwindRewriter, TableWithFewestBytes) {
  // New code with 127 encodings that all pages have, and 80 encodings for
  // two ranges each. A page that starts with the entries of the input
  // reaches the first ranges of these 80 and not the second ones. The
  // estimate has pages that are full: 80 of the ranges are in its first
  // page and the encodings are in two pages. The table ends the first page
  // before these ranges.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, ReuseImage::getOwnEntries());
  ASSERT_TRUE(Image.IsValid);
  const std::vector<CompactUnwindEntry> Live = Image.getLiveEntries({});
  std::vector<MachOUnwindRewriter::UnwindRange> Ranges;
  uint64_t Address = NewSegmentAddress;
  auto addRange = [&](uint32_t Encoding) {
    Ranges.push_back({Address, Address + 16, {0, ModeFrame | Encoding, 0, 0}});
    Address += 16;
  };
  for (uint32_t I = 0; I != 3 * 127; ++I)
    addRange(0x100 + I % 127);
  Address += 12 << 20;
  for (uint32_t I = 0; I != 80; ++I)
    addRange(0x200 + I);
  Address += 8 << 20;
  for (uint32_t I = 0; I != 80; ++I)
    addRange(0x200 + I);
  Expected<std::string> Table =
      Image.Unwind.buildUnwindInfo(Ranges, NewSegmentAddress, {}, &Live);
  ASSERT_TRUE(static_cast<bool>(Table)) << toString(Table.takeError());
  Expected<std::string> Estimate = Image.Unwind.buildUnwindInfo(
      Ranges, NewSegmentAddress, {}, &Live, /*IsEstimate=*/true);
  ASSERT_TRUE(static_cast<bool>(Estimate)) << toString(Estimate.takeError());
  // 80 entries and 80 encodings in the first page, and a regular page of
  // 80 entries, in place of a compressed page of 160 entries.
  EXPECT_EQ(Estimate->size(), Table->size() + 80 * 4 + 80 * 4 + (8 + 80 * 8) -
                                  (12 + 160 * 4 + 80 * 4));
  // The two tables say the same.
  MachOUnwindInfo Parsed, ParsedEstimate;
  ASSERT_FALSE(errorToBool(Parsed.parse(*Table, ImageBase)));
  ASSERT_FALSE(errorToBool(ParsedEstimate.parse(*Estimate, ImageBase)));
  EXPECT_EQ(Parsed.getEndAddress(), Address);
  EXPECT_EQ(ParsedEstimate.getEndAddress(), Address);
  EXPECT_EQ(ReuseImage::getRows(Parsed.entries()),
            ReuseImage::getRows(ParsedEstimate.entries()));
  EXPECT_GE(Parsed.entries().size(), 3u * 127 + 160);
}

TEST(MachOUnwindRewriter, ReuseBudgetSizes) {
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, ReuseImage::getOwnEntries());
  ASSERT_TRUE(Image.IsValid);
  const DeadCode Dead;
  TableBudget Keep(Image.Unwind, NewSegmentAddress, 0);
  TableBudget Reuse(Image.Unwind, NewSegmentAddress, 0, &Dead);
  ASSERT_EQ(Reuse.getNumFunctions(), 8u);
  EXPECT_EQ(Image.getIndices(Reuse.getFunctions()),
            Indices({0, 1, 2, 3, 4, 5, 6, 7}));

  // The table for new code and the entries of the input that are left. The
  // first function has its entry in both tables: the first entry of the
  // input stays, without unwind information.
  Indices Emitted;
  for (unsigned N = 0; N <= 8; ++N) {
    const std::vector<CompactUnwindEntry> Live = Image.getLiveEntries(Emitted);
    EXPECT_EQ(Reuse.getSize(N),
              Image.getExpectedSize(Emitted, 0, NewSegmentAddress, &Live))
        << N;
    EXPECT_EQ(Reuse.getNumReused(N), N);
    Emitted.push_back(N);
  }
  // 24 bytes more than the table that keeps the entries of the input has
  // for the same entries.
  EXPECT_EQ(Reuse.getSize(0), Keep.getSize(0) + 24);
  EXPECT_EQ(Reuse.getSize(1), Keep.getSize(1) + 24);
  // The new code of every other function takes the room of its entry.
  for (unsigned N = 2; N <= 8; ++N) {
    EXPECT_EQ(Reuse.getSize(N), Reuse.getSize(1)) << N;
    EXPECT_EQ(Keep.getSize(N), Keep.getSize(1) + 4 * (N - 1)) << N;
  }
  EXPECT_EQ(Keep.getNumReused(8), 0u);

  // Room for the startup code and for every wrapper of an exit routine.
  TableBudget WithHooks(Image.Unwind, NewSegmentAddress, 2, &Dead);
  EXPECT_EQ(WithHooks.getSize(8), Reuse.getSize(8) + 128);

  // The size of the code of the input does not matter for the pages: the
  // new code is as far apart as the bounds of its sizes say.
  Image.Functions[1]->setSize(uint64_t(1) << 24);
  TableBudget Large(Image.Unwind, NewSegmentAddress, 0, &Dead);
  EXPECT_EQ(Large.getSize(2), Reuse.getSize(2));
  EXPECT_EQ(TableBudget(Image.Unwind, NewSegmentAddress, 0).getSize(2),
            Keep.getSize(2) + 16);
}

TEST(MachOUnwindRewriter, ReuseBudgetLargeCode) {
  // 24 bytes more for every 16 MB of new code: a page more is its header
  // and its entry of the index.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, ReuseImage::getOwnEntries());
  ASSERT_TRUE(Image.IsValid);
  const std::vector<CompactUnwindEntry> Live = Image.getLiveEntries({0, 1});
  const CompactUnwindEntry Entry =
      Image.Unwind.getFunctionEntries().lookup(Image.Functions[0]);
  auto getSize = [&](uint64_t CodeSize, bool BuiltForSize) {
    std::vector<
        std::pair<const BinaryFunction *, MachOUnwindRewriter::UnwindRange>>
        Ranges;
    Ranges.push_back({Image.Functions[0], {0, CodeSize, Entry}});
    return Image.Unwind.estimateUnwindInfoSize(
        Ranges, [](const BinaryFunction &) { return true; }, NewSegmentAddress,
        0, BuiltForSize ? &Live : nullptr);
  };
  const uint64_t Piece = uint64_t(1) << 24;
  EXPECT_EQ(getSize(2 * Piece, true), getSize(Piece - 4, true) + 2 * 24);
  EXPECT_EQ(getSize(3 * Piece - 4, true), getSize(Piece - 4, true) + 2 * 24);
  EXPECT_EQ(getSize(2 * Piece, false), getSize(Piece - 4, false) + 2 * 16);
}

TEST(MachOUnwindRewriter, ReuseBudgetDeadCode) {
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, ReuseImage::getOwnEntries());
  ASSERT_TRUE(Image.IsValid);
  auto getNumReused = [&](const DeadCode &Dead,
                          uint64_t Segment = NewSegmentAddress) {
    return TableBudget(Image.Unwind, Segment, 0, &Dead).getNumReused(8);
  };
  auto getReused = [&](const DeadCode &Dead, unsigned I,
                       uint64_t Segment = NewSegmentAddress) {
    // The table for the function alone leaves out its entry or does not.
    Image.Functions[I]->setExecutionCount(1000);
    const size_t Num =
        TableBudget(Image.Unwind, Segment, 0, &Dead).getNumReused(1);
    Image.Functions[I]->setExecutionCount(0);
    return Num;
  };
  EXPECT_EQ(getNumReused(DeadCode()), 8u);

  // Code that can be entered at another address than its start is not dead.
  DeadCode Entered;
  Entered.EnteredInside = Image.getSet({2, 5});
  EXPECT_EQ(getNumReused(Entered), 6u);
  EXPECT_EQ(getReused(Entered, 2), 0u);
  EXPECT_EQ(getReused(Entered, 3), 1u);
  {
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Entered);
    const std::vector<CompactUnwindEntry> Live =
        Image.getLiveEntries({0, 1, 3, 4, 6, 7});
    EXPECT_EQ(Budget.getSize(8),
              Image.getExpectedSize({0, 1, 2, 3, 4, 5, 6, 7}, 0,
                                    NewSegmentAddress, &Live));
  }

  // Code of a function that is not emitted is not dead.
  Image.Functions[4]->setIgnored();
  EXPECT_EQ(getNumReused(DeadCode()), 7u);

  // A branch at the start of the function has to reach the new code. The
  // new code of the first function starts the new segment.
  constexpr uint64_t Reach = 0x7fffffc;
  const uint64_t Far0 = UnwindImage::getAddress(0) + Reach;
  EXPECT_EQ(getReused(DeadCode(), 0, Far0), 1u);
  EXPECT_EQ(getReused(DeadCode(), 0, Far0 + 4), 0u);
  // After what is before the new code of the functions.
  DeadCode Front;
  Front.MaxFrontBytes = 6;
  EXPECT_EQ(getReused(Front, 0, Far0 - 8), 1u);
  EXPECT_EQ(getReused(Front, 0, Far0 - 4), 0u);
  // The new code of a function is after the new code of the functions before
  // it, which has the size of getMaxNewCodeSize() at most.
  Image.Functions[0]->setMaxAlignmentBytes(5);
  const uint64_t Size0 =
      alignTo(FarStubSafety::getMaxNewCodeSize(*Image.Functions[0]), 4);
  const uint64_t Size1 =
      alignTo(FarStubSafety::getMaxNewCodeSize(*Image.Functions[1]), 4);
  ASSERT_GT(Size0, 64u);
  ASSERT_NE(Size0, FarStubSafety::getMaxNewCodeSize(*Image.Functions[0]));
  const uint64_t Far2 = UnwindImage::getAddress(2) + Reach - Size0 - Size1;
  EXPECT_EQ(getReused(DeadCode(), 2, Far2), 1u);
  EXPECT_EQ(getReused(DeadCode(), 2, Far2 + 4), 0u);
  EXPECT_EQ(getNumReused(DeadCode(), Far2), 3u);
  // A function that is not emitted has no new code.
  const uint64_t Far5 =
      UnwindImage::getAddress(5) + Reach - Size0 - Size1 -
      alignTo(FarStubSafety::getMaxNewCodeSize(*Image.Functions[2]), 4) -
      alignTo(FarStubSafety::getMaxNewCodeSize(*Image.Functions[3]), 4);
  EXPECT_EQ(getReused(DeadCode(), 5, Far5), 1u);
  EXPECT_EQ(getReused(DeadCode(), 5, Far5 + 4), 0u);

  // The sizes bound the address of new code that is after the code of the
  // input.
  EXPECT_EQ(getNumReused(DeadCode(), UnwindImage::getAddress(8)), 7u);
  EXPECT_EQ(getNumReused(DeadCode(), UnwindImage::getAddress(3)), 3u);

  // The main fragments of the functions of the first section start the new
  // segment, unless the hottest functions are the last ones.
  Image.Functions[6]->setCodeSectionName(".text.other");
  EXPECT_EQ(getNumReused(DeadCode()), 6u);
  opts::HotFunctionsAtEnd = true;
  EXPECT_EQ(getNumReused(DeadCode()), 0u);
  opts::HotFunctionsAtEnd = false;
  // The bound of the size of the new code is one of code whose blocks are
  // not aligned.
  Image.Image.getBC().AlignBlocks = true;
  EXPECT_EQ(getNumReused(DeadCode()), 0u);
  Image.Image.getBC().AlignBlocks = false;
  Image.Image.getBC().PreserveBlocksAlignment = true;
  EXPECT_EQ(getNumReused(DeadCode()), 0u);
  Image.Image.getBC().PreserveBlocksAlignment = false;
  EXPECT_EQ(getNumReused(DeadCode()), 6u);

  // A function without an entry of its own in the unwind information that
  // can be emitted keeps the entry of its code.
  Image.Unwind.forgetFunction(*Image.Functions[1]);
  EXPECT_EQ(getNumReused(DeadCode()), 5u);
}

TEST(MachOUnwindRewriter, ReuseBudgetFit) {
  // The new code of a function whose code in the input can be entered
  // inside needs room; the new code of the other ones takes the room of
  // their entries. The other ones come first.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, ReuseImage::getOwnEntries());
  ASSERT_TRUE(Image.IsValid);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({0, 1, 2, 3});
  const uint64_t Size0 =
      TableBudget(Image.Unwind, NewSegmentAddress, 0, &Dead).getSize(0);
  {
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(Budget.getSize(8), Size0 + 8 + 16);
    EXPECT_EQ(Budget.fit(Size0 + 8 + 8), 6u);
    EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
              Indices({4, 5, 6, 7, 0, 1, 2, 3}));
    // The sizes are those of the new order.
    EXPECT_EQ(Budget.getSize(4), Size0 + 8);
    EXPECT_EQ(Budget.getSize(6), Size0 + 8 + 8);
    EXPECT_EQ(Budget.getSize(7), Size0 + 8 + 12);
    EXPECT_EQ(Budget.getNumReused(6), 4u);
    EXPECT_EQ(Budget.getNumReused(3), 3u);

    // The table that keeps the entries of the input has no room for more
    // than two functions in as many bytes.
    TableBudget Keep(Image.Unwind, NewSegmentAddress, 0);
    EXPECT_EQ(Keep.fit(Keep.getSize(0) + 8 + 8), 2u);
  }
  {
    // As many as have room, and as few as do not.
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(Budget.fit(Size0 + 8 + 15), 7u);
    TableBudget Exact(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(Exact.fit(Size0 + 8 + 12), 7u);
    TableBudget Small(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(Small.fit(Size0 + 8), 4u);
    TableBudget None(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(None.fit(Size0 + 7), 0u);
  }

  // Of the functions whose new code needs room, the ones that execute most
  // come first.
  Image.Functions[1]->setExecutionCount(100);
  Image.Functions[2]->setExecutionCount(50);
  {
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
              Indices({1, 2, 0, 3, 4, 5, 6, 7}));
    EXPECT_EQ(Budget.fit(Size0 + 8 + 8), 6u);
    EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
              Indices({4, 5, 6, 7, 1, 2, 0, 3}));
    EXPECT_EQ(Budget.getGain(6),
              std::make_pair(uint64_t(150), uint64_t(6 * 20)));
    EXPECT_EQ(Budget.getGain(4), std::make_pair(uint64_t(0), uint64_t(80)));
  }
  {
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(Budget.fit(Size0 + 8 + 4), 5u);
    EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
              Indices({4, 5, 6, 7, 1, 2, 0, 3}));
  }
  {
    // A function that executes and has no room.
    TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
    EXPECT_EQ(Budget.fit(Size0 + 8), 4u);
    EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
              Indices({4, 5, 6, 7, 1, 2, 0, 3}));
  }
}

TEST(MachOUnwindRewriter, ReuseBudgetFitOfSharedEntries) {
  // The functions 1 and 2 have one entry, and their new code has one if
  // nothing is emitted between them: the function 3 is. Its new code makes
  // the table larger although its entry is left out.
  const unsigned Encodings[16] = {9,  1, 1, 2, 3, 4, 5, 6,
                                  10, 9, 1, 2, 3, 4, 5, 6};
  std::vector<CompactUnwindEntry> Entries;
  for (unsigned I = 0; I < 16; ++I)
    if (I != 2)
      Entries.push_back(
          {UnwindImage::getAddress(I), ModeFrame | Encodings[I], 0, 0});
  ReuseImage Image({1, 3, 2, 4, 5, 6, 7, 0}, Entries);
  ASSERT_TRUE(Image.IsValid);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({0});
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
  const uint64_t Size0 = Budget.getSize(0);
  EXPECT_EQ(Budget.getSize(8), Size0 + 8 + 8);
  EXPECT_EQ(Budget.fit(Size0 + 8), 6u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({1, 2, 4, 5, 6, 7, 3, 0}));
  EXPECT_EQ(Budget.getSize(6), Size0 + 8);
  EXPECT_EQ(Budget.getSize(7), Size0 + 8 + 4);
  // The entry of the functions 1 and 2 is left out when both are emitted.
  EXPECT_EQ(Budget.getNumReused(1), 0u);
  EXPECT_EQ(Budget.getNumReused(2), 2u);
  EXPECT_EQ(Budget.getNumReused(7), 7u);

  // The table for the function 1 without the function 2 is larger than the one
  // for both: all the functions that need no room are considered together.
  ReuseImage Later({4, 5, 6, 1, 3, 2, 7, 0}, Entries);
  ASSERT_TRUE(Later.IsValid);
  DeadCode LaterDead;
  LaterDead.EnteredInside = Later.getSet({0});
  TableBudget LaterBudget(Later.Unwind, NewSegmentAddress, 0, &LaterDead);
  EXPECT_EQ(LaterBudget.fit(Size0 + 8), 6u);
  EXPECT_EQ(Later.getIndices(LaterBudget.getFunctions()),
            Indices({4, 5, 6, 1, 2, 7, 3, 0}));
  EXPECT_EQ(LaterBudget.getSize(4), Size0 + 8 + 4);
  EXPECT_EQ(LaterBudget.getSize(6), Size0 + 8);
}

TEST(MachOUnwindRewriter, ReuseBudgetFitAfterOtherEntries) {
  // The function 1 has DWARF unwind information and is not emitted. The
  // entry of the function 2 after it stays, without unwind information,
  // and so does the first entry of the table: the new code of the functions
  // 0 and 2 needs room. The function 3 has an exception table, which the
  // table of the output has for its new code only.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[1].Encoding = ModeDwarf | 0x40;
  Entries[3].Personality = P1;
  Entries[3].LSDA = TablesAddress;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  Image.Functions[1]->setIgnored();
  const DeadCode Dead;
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
  ASSERT_EQ(Budget.getNumFunctions(), 7u);
  const uint64_t Size0 = Budget.getSize(0);
  EXPECT_EQ(Budget.getSize(7), Size0 + 8 + 8);
  EXPECT_EQ(Budget.fit(Size0 + 8), 5u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({3, 4, 5, 6, 7, 0, 2}));
  EXPECT_EQ(Budget.getSize(5), Size0 + 8);
  EXPECT_EQ(Budget.getSize(6), Size0 + 8 + 4);
  EXPECT_EQ(Budget.getNumReused(7), 7u);

  TableBudget Keep(Image.Unwind, NewSegmentAddress, 0);
  EXPECT_EQ(Keep.getSize(0) + 24, Size0);
  EXPECT_EQ(Keep.fit(Keep.getSize(0) + 8), 0u);
}

/// Check the order of the functions of a budget for \p Image that leaves
/// out entries, and how many of them a table has room for that is \p Room
/// bytes larger than the one for no new code.
void checkReuseFit(ReuseImage &Image, const DeadCode &Dead, uint64_t Room,
                   size_t NumFit, const Indices &Order) {
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
  const uint64_t Capacity = Budget.getSize(0) + Room;
  ASSERT_GT(Budget.getSize(Budget.getNumFunctions()), Capacity);
  EXPECT_EQ(Budget.fit(Capacity), NumFit);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()), Order);
  EXPECT_EQ(Budget.getSize(NumFit), Capacity);
}

TEST(MachOUnwindRewriter, ReuseBudgetFitNextToOtherBytes) {
  // The entry of the function 1 describes bytes that are not code of a
  // function: it stays. It extends over the code of the function 2, which
  // is unwound the same way, whether that code is dead or not: the new code
  // of the function 2 needs room.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[2].Encoding = Entries[1].Encoding;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  Image.Functions[1]->setMaxSize(32);
  Image.Functions[1]->setIgnored();
  checkReuseFit(Image, DeadCode(), 8, 5, {3, 4, 5, 6, 7, 0, 2});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitOfAnFDE) {
  // The function 3 has DWARF unwind information in the input. If its code
  // can run and the code after it cannot, that code needs an entry without
  // unwind information: the new code of the function 3 makes the table
  // smaller by two entries. It is between the new code of two functions
  // that are unwound the same way, which need two entries that way. The
  // table without the entry of the FDE is without its encoding as well.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[3].Encoding = ModeDwarf | 0x40;
  Entries[4].Encoding = Entries[2].Encoding;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  Image.setEntry(3, ModeFrame | 4);
  checkReuseFit(Image, DeadCode(), 4, 7, {1, 2, 3, 4, 5, 6, 7, 0});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitBetweenLiveEntries) {
  // The code of the functions 1 and 3 can run and is unwound the same way.
  // One entry describes both if the code of the function 2 between them is
  // dead: its new code makes the table smaller by two entries and needs
  // one. The new code of the functions 1 and 3 needs room; they execute
  // most.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[3].Encoding = Entries[1].Encoding;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({1, 3});
  Image.Functions[1]->setExecutionCount(100);
  Image.Functions[3]->setExecutionCount(50);
  checkReuseFit(Image, Dead, 12, 7, {2, 4, 5, 6, 7, 1, 3, 0});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitOfFirstEntry) {
  // The first entry stays. Without the code of the function 0 it has no
  // exception table, which the new code needs: 8 bytes less and 12 more.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[0].Personality = P1;
  Entries[0].LSDA = TablesAddress;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  checkReuseFit(Image, DeadCode(), 8, 7, {1, 2, 3, 4, 5, 6, 7, 0});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitWithoutOtherNewCode) {
  // The code of the functions 1 and 2 can run. The new code of the function
  // 2 is between the new code of the functions 1 and 3, which are unwound
  // the same way: it needs two entries. Without it, the new code of the
  // function 1 needs none.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[3].Encoding = Entries[1].Encoding;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({1, 2});
  checkReuseFit(Image, Dead, 8, 6, {1, 3, 4, 5, 6, 7, 0, 2});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitOfSharedNewEntry) {
  // The functions 0 and 1 have the first entry, and the code of the
  // function 1 can run: the entry stays whether the code of the function 0
  // is dead or not. The new code of the function 0 follows that of the
  // function 1 and shares its entry, which needs room. So does the entry of
  // the new code of the function 7, for less code. The new code of the
  // functions 2 and 3 shares an entry too, which the dead code of the
  // function 2 makes room for.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries.erase(Entries.begin() + 1);
  Entries[2].Encoding = Entries[1].Encoding;
  ReuseImage Image({2, 3, 4, 5, 6, 7, 1, 0}, Entries);
  ASSERT_TRUE(Image.IsValid);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({1, 3, 7});
  checkReuseFit(Image, Dead, 16, 7, {2, 3, 4, 5, 6, 1, 0, 7});
  // Without room for either entry the functions are the same in both
  // orders.
  checkReuseFit(Image, Dead, 12, 5, {2, 3, 4, 5, 6, 1, 0, 7});

  // Unless the function 7 is the one that executes.
  Image.Functions[7]->setExecutionCount(100);
  checkReuseFit(Image, Dead, 16, 6, {2, 3, 4, 5, 6, 7, 1, 0});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitOfLiveEntry) {
  // The code of the function 3 can run. Its entry, which has an exception
  // table, stays whatever is emitted: the new code of the function needs
  // room for an entry and an exception table.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[3].Personality = P1;
  Entries[3].LSDA = TablesAddress;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({3});
  checkReuseFit(Image, Dead, 8, 6, {1, 2, 4, 5, 6, 7, 0, 3});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitOfDeadSharedEntry) {
  // The functions 1 and 2 have one entry. The new code of the function 2
  // is between the new code of the functions 3 and 5, which are unwound
  // the same way: it needs two entries, and is skipped. From then on
  // the entry of the functions 1 and 2 stays, and the new code of the
  // function 1 needs room as well.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[5].Encoding = Entries[3].Encoding;
  Entries.erase(Entries.begin() + 2);
  DeadCode Dead;
  {
    ReuseImage Image({1, 3, 2, 5, 4, 6, 7, 0}, Entries);
    ASSERT_TRUE(Image.IsValid);
    Dead.EnteredInside = Image.getSet({0});
    checkReuseFit(Image, Dead, 4, 5, {3, 5, 4, 6, 7, 1, 2, 0});
  }
  {
    // The same if the function 1 is the one between them and its turn is
    // after that of the function 2.
    ReuseImage Image({3, 1, 5, 4, 2, 6, 7, 0}, Entries);
    ASSERT_TRUE(Image.IsValid);
    Dead.EnteredInside = Image.getSet({0});
    checkReuseFit(Image, Dead, 4, 5, {3, 5, 4, 6, 7, 1, 2, 0});
  }
  {
    // And if the new code of the functions 6 and 7, whose code can run,
    // shares an entry that needs room: the table has that room only without
    // the new code of the function 2.
    Entries[6].Encoding = Entries[5].Encoding;
    ReuseImage Image({3, 1, 5, 4, 2, 6, 7, 0}, Entries);
    ASSERT_TRUE(Image.IsValid);
    Dead.EnteredInside = Image.getSet({0, 6, 7});
    checkReuseFit(Image, Dead, 8, 5, {3, 5, 4, 6, 7, 1, 2, 0});
  }
}

TEST(MachOUnwindRewriter, ReuseBudgetFitAfterCodeThatLeft) {
  // The code of the functions 2 and 3 can run. The new code of the function
  // 2 is between the new code of the functions 1 and 3, which are unwound
  // the same way, and is skipped first. The new code of the function 3
  // then shares the entry of the function 1, whose dead code makes room for
  // it.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  Entries[3].Encoding = Entries[1].Encoding;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({2, 3});
  Image.Functions[1]->setExecutionCount(300);
  Image.Functions[3]->setExecutionCount(200);
  Image.Functions[2]->setExecutionCount(100);
  checkReuseFit(Image, Dead, 8, 6, {1, 3, 4, 5, 6, 7, 2, 0});
}

TEST(MachOUnwindRewriter, ReuseBudgetFitWithoutRoomForNoFunction) {
  // The functions 1, 3, 5 and 7 are unwound the same way and have an entry
  // each. Their new code has one entry if the functions between them are
  // skipped, and the table for it is smaller than the one for no function,
  // which has no entry that ends the code of the input. A table with room
  // for the smaller one only has room for them.
  std::vector<CompactUnwindEntry> Entries = ReuseImage::getOwnEntries();
  for (const unsigned I : {3, 5, 7})
    Entries[I].Encoding = Entries[1].Encoding;
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries);
  ASSERT_TRUE(Image.IsValid);
  const DeadCode Dead;
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
  const uint64_t Size0 = Budget.getSize(0);
  ASSERT_GT(Budget.getSize(8), Size0);
  EXPECT_EQ(Budget.fit(Size0 - 4), 4u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({1, 3, 5, 7, 0, 2, 4, 6}));
  EXPECT_EQ(Budget.getSize(4), Size0 - 4);

  // No room for any of these tables.
  TableBudget Small(Image.Unwind, NewSegmentAddress, 0, &Dead);
  EXPECT_EQ(Small.fit(Size0 - 8), 0u);
  EXPECT_GT(Small.getSize(0), Size0 - 8);
}

/// The ranges of the new code of the functions \p Emitted of \p Image, one
/// after the other, as a budget that leaves out entries has them: each is
/// as large as the bound of the size of the new code of its function, and
/// \p After more bytes follow the code of the function \p Before.
std::vector<std::pair<const BinaryFunction *, MachOUnwindRewriter::UnwindRange>>
getBoundedRanges(ReuseImage &Image, ArrayRef<unsigned> Emitted,
                 unsigned Before = UINT_MAX, uint64_t After = 0) {
  std::vector<
      std::pair<const BinaryFunction *, MachOUnwindRewriter::UnwindRange>>
      Ranges;
  for (const unsigned I : Emitted) {
    const BinaryFunction *Function = Image.Functions[I];
    const uint64_t Size =
        alignTo(FarStubSafety::getMaxNewCodeSize(*Function), 4) +
        (I == Before ? After : 0);
    Ranges.push_back(
        {Function,
         {0, Size, Image.Unwind.getFunctionEntries().lookup(Function)}});
  }
  return Ranges;
}

TEST(MachOUnwindRewriter, ReuseBudgetAfterCodeWithoutUnwindInfo) {
  // The function 0 has no unwind description: its new code, which is
  // emitted first, has no entry in the table. The entries of the new code
  // of the other functions start after the bound of its size.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, ReuseImage::getOwnEntries());
  ASSERT_TRUE(Image.IsValid);
  Image.Unwind.forgetFunction(*Image.Functions[0]);
  Image.Functions[0]->setMaxAlignmentBytes(32768);
  // No code of the input is dead: the table keeps every entry of the input.
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({0, 1, 2, 3, 4, 5, 6, 7});
  const std::vector<CompactUnwindEntry> Live = Image.getLiveEntries({});
  const uint64_t FrontSize =
      alignTo(FarStubSafety::getMaxNewCodeSize(*Image.Functions[0]), 4);
  // The new segment starts 8 KiB before the end of the 16 MiB that a
  // compressed page can describe from the first entry of the input on. The
  // code of the function 0 is larger: the entries of the new code are on a
  // page of their own, which is 24 bytes with its entry of the index.
  ASSERT_GT(FrontSize, 8192u);
  const uint64_t Segment =
      UnwindImage::getAddress(0) + (uint64_t(1) << 24) - 8192;
  const auto Ranges = getBoundedRanges(Image, {1, 2, 3, 4, 5, 6, 7});
  auto getSize = [&](uint64_t Address) {
    return Image.Unwind.estimateUnwindInfoSize(
        Ranges, [](const BinaryFunction &) { return true; }, Address, 0, &Live);
  };
  ASSERT_EQ(getSize(Segment + FrontSize), getSize(Segment) + 24);
  TableBudget Budget(Image.Unwind, Segment, 0, &Dead);
  ASSERT_EQ(Budget.getNumFunctions(), 7u);
  EXPECT_EQ(Budget.getSize(7), getSize(Segment + FrontSize));
}

TEST(MachOUnwindRewriter, ReuseBudgetAroundCodeWithoutUnwindInfo) {
  // The function 64 of 128 has no unwind description. Its new code is
  // emitted between the code of the functions 63 and 65 and has no entry in
  // the table: the entries of the new code after it are farther from the
  // ones before it by the bound of its size, as if the code of the function
  // 63 were that much larger.
  constexpr unsigned NumFunctions = 128;
  constexpr unsigned WithoutEntry = 64;
  Indices Order, WithEntry;
  std::vector<CompactUnwindEntry> Entries;
  for (unsigned I = 0; I < NumFunctions; ++I) {
    Order.push_back(I);
    if (I != WithoutEntry)
      WithEntry.push_back(I);
    Entries.push_back(
        {UnwindImage::getAddress(I), ModeFrame | (1 + I % 3), 0, 0});
  }
  ReuseImage Image(Order, Entries, NumFunctions, NumFunctions);
  ASSERT_TRUE(Image.IsValid);
  Image.Unwind.forgetFunction(*Image.Functions[WithoutEntry]);
  // No code of the input is dead, and the new code of every function can be
  // 64 KiB larger than the code of the input.
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet(Order);
  for (BinaryFunction *Function : Image.Functions) {
    Function->setMaxAlignmentBytes(UINT16_MAX);
    Function->setMaxColdAlignmentBytes(UINT16_MAX);
  }
  const std::vector<CompactUnwindEntry> Live = Image.getLiveEntries({});
  const uint64_t Size = alignTo(
      FarStubSafety::getMaxNewCodeSize(*Image.Functions[WithoutEntry]), 4);
  const uint64_t Segment =
      UnwindImage::getAddress(0) + (uint64_t(1) << 24) - 262144;
  auto getSize = [&](uint64_t After) {
    return Image.Unwind.estimateUnwindInfoSize(
        getBoundedRanges(Image, WithEntry, WithoutEntry - 1, After),
        [](const BinaryFunction &) { return true; }, Segment, 0, &Live);
  };
  // With that code between them, the entries of the new code need one more
  // page: 24 bytes with its entry of the index.
  ASSERT_EQ(getSize(Size), getSize(0) + 24);
  TableBudget Budget(Image.Unwind, Segment, 0, &Dead);
  ASSERT_EQ(Budget.getNumFunctions(), NumFunctions - 1);
  EXPECT_EQ(Budget.getSize(NumFunctions - 1), getSize(Size));
}

TEST(MachOUnwindRewriter, ReuseBudgetFitOfEqualProfiles) {
  // No function has an execution count, so the two orders of fit() have the
  // same profile in the functions that fit. In one order two functions fit,
  // with 108 bytes of code; in the other one three, with 136 bytes: that
  // order is the one to choose.
  const unsigned Encodings[8] = {1, 1, 1, 2, 1, 1, 3, 2};
  const unsigned Sizes[8] = {48, 36, 20, 52, 52, 40, 56, 28};
  std::vector<CompactUnwindEntry> Entries;
  for (unsigned I = 0; I < 8; ++I)
    Entries.push_back(
        {UnwindImage::getAddress(I), ModeFrame | Encodings[I], 0, 0});
  ReuseImage Image({0, 4, 6, 3, 2, 5, 7, 1}, Entries, 8, 8);
  ASSERT_TRUE(Image.IsValid);
  for (unsigned I = 0; I < 8; ++I)
    Image.Functions[I]->setSize(Sizes[I]);
  DeadCode Dead;
  Dead.EnteredInside = Image.getSet({2, 4, 5});
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
  ASSERT_GT(Budget.getSize(8), 188u);
  EXPECT_EQ(Budget.fit(188), 3u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({6, 3, 7, 0, 4, 2, 5, 1}));
  EXPECT_EQ(Budget.getGain(3),
            std::make_pair(uint64_t(0), uint64_t(56 + 52 + 28)));
}

TEST(MachOUnwindRewriter, ReuseBudgetCounts) {
  // The function 5 has code in two entries: it is one function whose
  // entries the table leaves out.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7},
                   {{UnwindImage::getAddress(0), ModeFrame | 1, 0, 0},
                    {UnwindImage::getAddress(3), ModeFrame | 4, 0, 0},
                    {UnwindImage::getAddress(5) + 32, ModeFrame | 5, 0, 0}},
                   8);
  ASSERT_TRUE(Image.IsValid);
  const DeadCode Dead;
  TableBudget Budget(Image.Unwind, NewSegmentAddress, 0, &Dead);
  EXPECT_EQ(Budget.getNumReused(8), 8u);
  EXPECT_EQ(Budget.getDeadIfEmitted(), Image.getSet({0, 1, 2, 3, 4, 5, 6, 7}));

  // What new code is worth: the execution counts, which do not wrap around,
  // then the size of the code.
  Image.Functions[0]->setExecutionCount(UINT64_MAX - 2);
  Image.Functions[1]->setExecutionCount(10);
  TableBudget Counted(Image.Unwind, NewSegmentAddress, 0, &Dead);
  EXPECT_EQ(Counted.getGain(1), std::make_pair(UINT64_MAX - 2, uint64_t(20)));
  EXPECT_EQ(Counted.getGain(2), std::make_pair(UINT64_MAX, uint64_t(40)));
  EXPECT_EQ(Counted.getGain(8), std::make_pair(UINT64_MAX, uint64_t(160)));
}

TEST(MachOUnwindRewriter, ReuseBudgetPages) {
  // Eight entries that have an encoding each take 8 bytes in a page of any
  // kind. A compressed page has the larger header: it is the page of the
  // table that keeps the entries of the input, and not of the one that is
  // built for its size.
  std::vector<CompactUnwindEntry> Entries;
  for (unsigned I = 0; I < 8; ++I)
    Entries.push_back({UnwindImage::getAddress(I), ModeFrame | (I + 1), 0, 0});
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, Entries, 8);
  ASSERT_TRUE(Image.IsValid);
  const DeadCode Dead;
  EXPECT_EQ(TableBudget(Image.Unwind, NewSegmentAddress, 0).getSize(0),
            28 + 2 * 12 + (12 + 8 * 8) + 64u);
  EXPECT_EQ(TableBudget(Image.Unwind, NewSegmentAddress, 0, &Dead).getSize(0),
            28 + 2 * 12 + (8 + 8 * 8) + 64u + 24u);
}

TEST(MachOUnwindRewriter, InputCodeIsDead) {
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7}, ReuseImage::getOwnEntries());
  ASSERT_TRUE(Image.IsValid);
  BinaryFunction &Function = *Image.Functions[2];
  const BinaryFunction &Entered = *Image.Functions[3];
  // The table keeps the entries of the input.
  Function.setOutputAddress(NewSegmentAddress);
  Function.setEmitted();
  EXPECT_FALSE(Image.Unwind.reusesDeadEntries());
  EXPECT_FALSE(Image.Unwind.isInputCodeDead(Function));

  // The code of the function 3 is not dead for the sizes of the budget.
  Image.Unwind.reuseDeadEntries(Image.getSet({0, 1, 2, 4, 5, 6, 7}));
  EXPECT_TRUE(Image.Unwind.reusesDeadEntries());
  EXPECT_TRUE(Image.Unwind.isInputCodeDead(Function));
  // Not emitted.
  Image.Functions[1]->setOutputAddress(NewSegmentAddress + 128);
  EXPECT_FALSE(Image.Unwind.isInputCodeDead(*Image.Functions[1]));
  // Not dead in the sizes.
  Image.Functions[3]->setOutputAddress(NewSegmentAddress + 64);
  Image.Functions[3]->setEmitted();
  EXPECT_FALSE(Image.Unwind.isInputCodeDead(Entered));
  // A branch reaches the new code or does not.
  Function.setOutputAddress(Function.getAddress() + 0x7fffffc);
  EXPECT_TRUE(Image.Unwind.isInputCodeDead(Function));
  Function.setOutputAddress(Function.getAddress() + 0x8000000);
  EXPECT_FALSE(Image.Unwind.isInputCodeDead(Function));
  // No unwind description of its own.
  Function.setOutputAddress(NewSegmentAddress);
  EXPECT_TRUE(Image.Unwind.isInputCodeDead(Function));
  Image.Unwind.forgetFunction(Function);
  EXPECT_FALSE(Image.Unwind.isInputCodeDead(Function));
}

TEST(MachOUnwindRewriter, LiveCodeWithoutEntry) {
  // An entry for the function 0, one for the functions 1 and 2, and one for
  // the other functions.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7},
                   {{UnwindImage::getAddress(0), ModeFrame | 1, 0, 0},
                    {UnwindImage::getAddress(1), ModeFrame | 2, 0, 0},
                    {UnwindImage::getAddress(3), ModeFrame | 3, 0, 0}},
                   8);
  ASSERT_TRUE(Image.IsValid);
  auto setReached = [&](unsigned I, bool IsReached) {
    BinaryFunction &Function = *Image.Functions[I];
    Function.setOutputAddress(IsReached ? NewSegmentAddress + 64 * I
                                        : Function.getAddress() + 0x8000000);
    Function.setEmitted();
  };
  for (unsigned I = 0; I < 8; ++I)
    setReached(I, false);
  // The table keeps the entries of the input.
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 0u);

  // A table that was planned without the entries of the functions 0, 1 and
  // 2: no branch reaches the new code of any of them.
  Image.Unwind.reuseDeadEntries(Image.getSet({0, 1, 2}));
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 3u);
  setReached(0, true);
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 2u);
  // The functions 1 and 2 keep their entry if the code of one of them is
  // in use.
  setReached(1, true);
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 1u);
  setReached(2, true);
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 0u);

  // The entry of the functions 1 and 2 was never to go if the code of the
  // function 2 was not to be dead: the function 1 counts no more.
  setReached(1, false);
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 1u);
  Image.Unwind.reuseDeadEntries(Image.getSet({0, 1}));
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 0u);
  setReached(0, false);
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 1u);
}

TEST(MachOUnwindRewriter, LiveCodeWithoutSharedEntry) {
  // An entry for the function 0, one for the functions 1 and 2, and one for
  // the other functions. The table was planned without the entry of the
  // functions 1 and 2.
  ReuseImage Image({0, 1, 2, 3, 4, 5, 6, 7},
                   {{UnwindImage::getAddress(0), ModeFrame | 1, 0, 0},
                    {UnwindImage::getAddress(1), ModeFrame | 2, 0, 0},
                    {UnwindImage::getAddress(3), ModeFrame | 3, 0, 0}},
                   8);
  ASSERT_TRUE(Image.IsValid);
  Image.Unwind.reuseDeadEntries(Image.getSet({1, 2}));
  // No direct branch reaches the new code of the function 1.
  BinaryFunction &Far = *Image.Functions[1];
  Far.setOutputAddress(Far.getAddress() + 0x8000000);
  Far.setEmitted();

  // The function 2 is not emitted after all: the table keeps the entry for
  // its original code, so the original code of the function 1 has it too.
  BinaryFunction &Other = *Image.Functions[2];
  Other.setOutputAddress(NewSegmentAddress);
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 0u);
  // The function 2 is emitted and a direct branch reaches its new code:
  // only the original code of the function 1 still needs the entry.
  Other.setEmitted();
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 1u);
  // The function 2 is forgotten, as a function that is skipped after the
  // plan is: the table keeps the entry for its original code.
  Image.Unwind.forgetFunction(Other);
  EXPECT_EQ(Image.Unwind.countLiveCodeWithoutEntry(), 0u);
}

} // namespace
