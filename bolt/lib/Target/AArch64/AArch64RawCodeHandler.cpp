//===- AArch64RawCodeHandler.cpp - AArch64 instruction words --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the AArch64 handler of code that BOLT reads as
// instruction words.
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/RawCodeHandler.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <iterator>

using namespace llvm;
using namespace bolt;

namespace {

class AArch64RawCodeHandler final : public RawCodeHandler {
public:
  InstInfo classify(uint32_t Word) const override;
  InstInfo classify(uint32_t Word, unsigned Reg) const override;
  bool readsFarStubRegWithNext(uint32_t Word,
                               std::optional<uint32_t> Next) const override;

  std::optional<AddressInfo> matchAddress(uint32_t Word,
                                          uint64_t PC) const override;
  std::optional<AddImmediate> matchAddImmediate(uint32_t Word) const override;
  std::optional<uint64_t> matchThunk(ArrayRef<uint8_t> Code,
                                     uint64_t PC) const override;

  std::optional<PCRelativeLoad> matchPCRelativeLoad(uint32_t Word,
                                                    uint64_t PC) const override;
  uint64_t getPCRelativeLoadRange() const override { return 1ULL << 20; }
  bool hasRegisterOffset(uint32_t Word) const override;
  void findLoads(ArrayRef<uint8_t> Code, uint64_t Address,
                 SmallVectorImpl<LoadedBytes> &Loads) const override;
  void
  findLoadsAcrossBranch(ArrayRef<uint8_t> BranchCode,
                        uint64_t BranchCodeAddress,
                        ArrayRef<uint8_t> TargetCode, uint64_t TargetAddress,
                        SmallVectorImpl<LoadedBytes> &Loads) const override;
  Padding getTrailingPadding(ArrayRef<uint8_t> Code) const override;

  BranchRange getBranchRange() const override;
  std::optional<uint32_t> encodeBranch(uint64_t From,
                                       uint64_t To) const override;
  const RedirectLayout &getRedirectLayout() const override;
  std::optional<SmallVector<uint32_t, 4>>
  encodeIsland(uint64_t Island, uint64_t Landing) const override;
  std::optional<SmallVector<uint32_t, 2>>
  encodeLanding(uint64_t Landing, uint64_t Copy) const override;

private:
  /// The addresses that instructions put into registers, and the positions of
  /// these instructions in the code that is read. The code at the target of a
  /// branch is counted as if it followed the code before the branch.
  struct RegisterAddresses {
    static constexpr uint64_t Unknown = ~0ULL;
    uint64_t Values[32];
    uint64_t Offsets[32];
    RegisterAddresses() {
      std::fill(std::begin(Offsets), std::end(Offsets), Unknown);
    }
  };

  /// Read the code \p Code at \p CodeAddress the way findLoads() does. Code
  /// of \p Position bytes was read before it with \p Addresses. The
  /// loads are appended to \p Loads if it is given.
  void scanLoads(ArrayRef<uint8_t> Code, uint64_t CodeAddress,
                 uint64_t Position, RegisterAddresses &Addresses,
                 SmallVectorImpl<LoadedBytes> *Loads) const;
};

using InstKind = RawCodeHandler::InstKind;
using InstInfo = RawCodeHandler::InstInfo;

/// The trap of __builtin_debugtrap(), `brk #0xf000`: a debugger can continue
/// after it.
constexpr uint32_t DebuggerTrap = 0xd43e0000;

/// nop. With other values in bits 5 to 11, the word is another instruction
/// of the space of the hints.
constexpr uint32_t Nop = 0xd503201f;

/// Return true for pacia171615, pacib171615, autia171615 and autib171615
/// (FEAT_PAuth_LR): they sign and check x17 with x16 and x15, and none of
/// their words names x16 or x17.
bool signsOrChecksX17(uint32_t Word) {
  return (Word & 0xfffffbff) == 0xdac18bfe || (Word & 0xfffffbff) == 0xdac1bbfe;
}

/// The number that stands for a register in the results: 31 is the zero
/// register in some instructions and the stack pointer in others.
uint8_t getRegister(unsigned Encoding) {
  return Encoding == 31 ? RawCodeHandler::NoRegister : Encoding;
}

InstInfo makeInfo(InstKind Kind) {
  InstInfo Info;
  Info.Kind = Kind;
  return Info;
}

/// A branch or a call of the kind \p Kind to an address in the word: its
/// distance is the field of \p Bits bits of \p Word that starts at bit
/// \p Shift, in instructions.
template <unsigned Bits>
InstInfo makeDirect(InstKind Kind, uint32_t Word, unsigned Shift) {
  InstInfo Info;
  Info.Kind = Kind;
  Info.Displacement = SignExtend32<Bits + 2>(
      ((Word >> Shift) & maskTrailingOnes<uint32_t>(Bits)) << 2);
  return Info;
}

/// A word of the kind \p Kind of the group of the branches, calls and
/// returns through a register.
InstInfo makeIndirect(InstKind Kind, uint32_t Word) {
  InstInfo Info;
  Info.Kind = Kind;
  Info.Reg = (Word >> 5) & 0x1f;
  return Info;
}

/// Classify a word of the group of the branches, the instructions that raise
/// an exception and the system instructions.
LLVM_ATTRIBUTE_ALWAYS_INLINE InstInfo classifyBranchOrSystem(uint32_t Word) {
  // b and bl.
  if ((Word & 0x7c000000) == 0x14000000)
    return makeDirect<26>(
        (Word & 0x80000000) ? InstKind::Call : InstKind::Branch, Word, 0);
  // b.cond, and bc.cond, which has a hint for the branch predictor.
  if ((Word & 0xff000000) == 0x54000000)
    return makeDirect<19>((Word & 0x00000010)
                              ? InstKind::HintedConditionalBranch
                              : InstKind::ConditionalBranch,
                          Word, 5);
  // cbz and cbnz.
  if ((Word & 0x7e000000) == 0x34000000)
    return makeDirect<19>(InstKind::ConditionalBranch, Word, 5);
  // tbz and tbnz.
  if ((Word & 0x7e000000) == 0x36000000)
    return makeDirect<14>(InstKind::ConditionalBranch, Word, 5);
  // The branches that compare two registers or a register and a number.
  if ((Word & 0x7e000000) == 0x74000000)
    return makeInfo(InstKind::CompareAndBranch);
  // br, blr, ret and the like.
  if ((Word & 0xfe000000) == 0xd6000000) {
    if ((Word & 0xfffffc1f) == 0xd61f0000)
      return makeIndirect(InstKind::IndirectBranch, Word);
    if ((Word & 0xfffffc1f) == 0xd63f0000)
      return makeIndirect(InstKind::IndirectCall, Word);
    if ((Word & 0xfffffc1f) == 0xd65f0000)
      return makeIndirect(InstKind::Return, Word);
    // retaa and retab.
    if ((Word & 0xfffffbff) == 0xd65f0bff)
      return makeInfo(InstKind::AuthReturn);
    // blraa, blrab, blraaz and blrabz.
    if ((Word & 0xfefff000) == 0xd63f0000)
      return makeIndirect(InstKind::AuthIndirectCall, Word);
    // The operation code of blr.
    if (((Word >> 21) & 7) == 1)
      return makeIndirect(InstKind::UnknownIndirectCall, Word);
    // braa, eret and others.
    return makeIndirect(InstKind::OtherIndirect, Word);
  }
  // retaasppc and retabsppc with a label: returns that check the address
  // with the address of an instruction. The word names no register.
  if ((Word & 0xffc0001f) == 0x5500001f)
    return makeInfo(InstKind::OtherIndirect);
  switch (Word & 0xffe0001f) {
  case 0xd4000001: // svc
    return makeInfo(InstKind::SystemCall);
  case 0xd4000002: // hvc
  case 0xd4000003: // smc
    return makeInfo(InstKind::HypervisorCall);
  case 0xd4200000: // brk
    return makeInfo(Word == DebuggerTrap ? InstKind::DebuggerTrap
                                         : InstKind::Trap);
  default:
    break;
  }
  if (Word == Nop)
    return makeInfo(InstKind::NoOp);
  // sysl.
  if ((Word & 0xfff80000) == 0xd5280000)
    return makeInfo(InstKind::SystemResult);
  return makeInfo(InstKind::Other);
}

/// Classify a word. The analyses classify instruction words frequently, some
/// words more than once, so the two tests that most words end with come first.
LLVM_ATTRIBUTE_ALWAYS_INLINE InstInfo classifyWord(uint32_t Word) {
  // The branches, the instructions that raise an exception and the system
  // instructions: bits 28 to 26 are 101.
  if ((Word & 0x1c000000) == 0x14000000)
    return classifyBranchOrSystem(Word);
  // The other words with a kind have zeros in bits 25 and 24.
  if (Word & 0x03000000)
    return makeInfo(InstKind::Other);
  // adr and adrp.
  if ((Word & 0x1f000000) == 0x10000000)
    return makeInfo(InstKind::Address);
  // The loads of a literal.
  if ((Word & 0x3b000000) == 0x18000000)
    return makeInfo(InstKind::PCRelativeLoad);
  // udf.
  if ((Word >> 16) == 0)
    return makeInfo(InstKind::Undefined);
  return makeInfo(InstKind::Other);
}

} // namespace

InstInfo AArch64RawCodeHandler::classify(uint32_t Word) const {
  return classifyWord(Word);
}

InstInfo AArch64RawCodeHandler::classify(uint32_t Word, unsigned Reg) const {
  InstInfo Info = classifyWord(Word);
  // Instructions name a register in one of four places. Some use registers
  // that they do not name: instructions in the space of the hints other
  // than nop sign or check x17 with x16, and four other instructions sign
  // or check x17 with x16 and x15.
  Info.MayUseQueriedReg = (Word & 0x1f) == Reg || ((Word >> 5) & 0x1f) == Reg ||
                          ((Word >> 10) & 0x1f) == Reg ||
                          ((Word >> 16) & 0x1f) == Reg ||
                          ((Word & 0xfffff01f) == Nop && Word != Nop) ||
                          (Reg >= 15 && Reg <= 17 && signsOrChecksX17(Word));
  return Info;
}

bool AArch64RawCodeHandler::readsFarStubRegWithNext(
    uint32_t Word, std::optional<uint32_t> Next) const {
  // The register of the stubs is x16. pacm before an instruction that
  // checks the return address with the stack pointer (autiasp, autibsp,
  // retaa, retab): the instruction then also checks it with the address of
  // the instruction that signed it, which x16 has (FEAT_PAuth_LR). Before
  // autia1716 and autib1716, pacm adds x15 to what they read;
  // their own descriptions have x16.
  if (Word != 0xd50324ff)
    return false;
  return !Next || *Next == 0xd50323bf || *Next == 0xd50323ff ||
         *Next == 0xd65f0bff || *Next == 0xd65f0fff;
}

std::optional<RawCodeHandler::AddressInfo>
AArch64RawCodeHandler::matchAddress(uint32_t Word, uint64_t PC) const {
  // adr and adrp.
  if ((Word & 0x1f000000) != 0x10000000)
    return std::nullopt;
  const uint64_t Imm = SignExtend64<21>((uint64_t((Word >> 5) & 0x7ffff) << 2) |
                                        ((Word >> 29) & 3));
  const uint8_t Reg = getRegister(Word & 31);
  // adrp has the number of pages of 4 KiB.
  if (Word & 0x80000000)
    return AddressInfo{Reg, (PC & ~0xfffULL) + (Imm << 12), 0x1000};
  return AddressInfo{Reg, PC + Imm, 1};
}

std::optional<RawCodeHandler::AddImmediate>
AArch64RawCodeHandler::matchAddImmediate(uint32_t Word) const {
  // add of an immediate to a 64-bit register.
  if ((Word & 0xff800000) != 0x91000000)
    return std::nullopt;
  const uint64_t Imm = (Word >> 10) & 0xfff;
  const bool IsShifted = Word & 0x00400000;
  return AddImmediate{getRegister(Word & 31), getRegister((Word >> 5) & 31),
                      IsShifted ? Imm << 12 : Imm, IsShifted};
}

std::optional<uint64_t>
AArch64RawCodeHandler::matchThunk(ArrayRef<uint8_t> Code, uint64_t PC) const {
  // adrp Reg, page; add Reg, Reg, #offset; br Reg
  if (Code.size() < 12)
    return std::nullopt;
  const uint32_t Adrp = support::endian::read32le(Code.data());
  const uint32_t Add = support::endian::read32le(Code.data() + 4);
  const uint32_t Br = support::endian::read32le(Code.data() + 8);
  const unsigned Reg = Adrp & 0x1f;
  if ((Adrp & 0x9f000000) != 0x90000000 || (Add & 0xffc00000) != 0x91000000 ||
      (Add & 0x1f) != Reg || ((Add >> 5) & 0x1f) != Reg ||
      Br != (0xd61f0000 | (Reg << 5)))
    return std::nullopt;
  const uint64_t Pages = ((Adrp >> 5 & 0x7ffff) << 2) | (Adrp >> 29 & 3);
  return (PC & ~0xfffULL) + (uint64_t(SignExtend64<21>(Pages)) << 12) +
         ((Add >> 10) & 0xfff);
}

std::optional<RawCodeHandler::PCRelativeLoad>
AArch64RawCodeHandler::matchPCRelativeLoad(uint32_t Word, uint64_t PC) const {
  // ldr, ldrsw and prfm of a literal.
  if ((Word & 0x3b000000) != 0x18000000)
    return std::nullopt;
  using DestKind = PCRelativeLoad::DestKind;
  const bool IsVector = Word & 0x04000000;
  const unsigned Opc = Word >> 30;
  const uint64_t Address =
      PC + SignExtend64<21>(uint64_t((Word >> 5) & 0x7ffff) << 2);
  // A register of 4, 8 or 16 bytes for floating-point numbers and vectors.
  if (IsVector)
    return PCRelativeLoad{Opc == 3 ? DestKind::Undefined
                                   : DestKind::DataRegister,
                          Address, 4ULL << Opc};
  // prfm.
  if (Opc == 3)
    return PCRelativeLoad{DestKind::None, Address, 0};
  // ldr of 4 or of 8 bytes, and ldrsw.
  return PCRelativeLoad{(Word & 31) == 31 ? DestKind::ZeroRegister
                                          : DestKind::AddressRegister,
                        Address, Opc == 1 ? 8u : 4u};
}

bool AArch64RawCodeHandler::hasRegisterOffset(uint32_t Word) const {
  return (Word & 0x3b200c00) == 0x38200800;
}

void AArch64RawCodeHandler::findLoads(
    ArrayRef<uint8_t> Code, uint64_t CodeAddress,
    SmallVectorImpl<LoadedBytes> &Loads) const {
  RegisterAddresses Addresses;
  scanLoads(Code, CodeAddress, /*Position=*/0, Addresses, &Loads);
}

void AArch64RawCodeHandler::findLoadsAcrossBranch(
    ArrayRef<uint8_t> BranchCode, uint64_t BranchCodeAddress,
    ArrayRef<uint8_t> TargetCode, uint64_t TargetAddress,
    SmallVectorImpl<LoadedBytes> &Loads) const {
  RegisterAddresses Addresses;
  scanLoads(BranchCode, BranchCodeAddress, /*Position=*/0, Addresses,
            /*Loads=*/nullptr);
  scanLoads(TargetCode, TargetAddress, alignDown(BranchCode.size(), 4),
            Addresses, &Loads);
}

void AArch64RawCodeHandler::scanLoads(
    ArrayRef<uint8_t> Code, uint64_t CodeAddress, uint64_t Position,
    RegisterAddresses &Addresses, SmallVectorImpl<LoadedBytes> *Loads) const {
  constexpr uint64_t Unknown = RegisterAddresses::Unknown;
  // Addresses that the last instructions computed, by register, and the
  // offsets of these instructions.
  uint64_t *const Values = Addresses.Values;
  uint64_t *const ValueOffsets = Addresses.Offsets;
  // A register has its address for the four instructions that follow the
  // one that set it.
  auto getValue = [&](uint8_t Reg, uint64_t Offset) {
    if (Reg == NoRegister || ValueOffsets[Reg] == Unknown ||
        Offset - ValueOffsets[Reg] > 4 * NumInstructionsWithAddress)
      return Unknown;
    return Values[Reg];
  };
  auto addLoad = [&](uint64_t Address, uint64_t Size) {
    if (Loads && Address != Unknown)
      Loads->push_back({Address, Size, std::nullopt});
  };

  for (uint64_t CodeOffset = 0; CodeOffset + 4 <= Code.size();
       CodeOffset += 4) {
    const uint32_t Insn = support::endian::read32le(Code.data() + CodeOffset);
    const uint64_t Address = CodeAddress + CodeOffset;
    // The position of the instruction in the code that is read, see above.
    const uint64_t Offset = Position + CodeOffset;

    if (const std::optional<PCRelativeLoad> Load =
            matchPCRelativeLoad(Insn, Address)) {
      // A PC-relative load, unless it is a prefetch.
      if (Load->Dest != PCRelativeLoad::DestKind::None)
        addLoad(Load->Address, Load->Size);
      continue;
    }
    if (const std::optional<AddressInfo> Set = matchAddress(Insn, Address)) {
      if (Set->Reg != NoRegister) {
        Values[Set->Reg] = Set->Value;
        ValueOffsets[Set->Reg] = Offset;
      }
      continue;
    }
    if (const std::optional<AddImmediate> Add = matchAddImmediate(Insn)) {
      const uint64_t Value = getValue(Add->Rn, Offset);
      if (Value != Unknown && Add->Rd != NoRegister) {
        Values[Add->Rd] = Value + Add->Imm;
        ValueOffsets[Add->Rd] = Offset;
      }
      continue;
    }

    const uint8_t Rn = getRegister((Insn >> 5) & 31);
    const bool IsVector = Insn & 0x04000000;
    if ((Insn & 0x3b000000) == 0x39000000) {
      // A load or a store with an unsigned offset.
      const unsigned Opc = (Insn >> 22) & 3;
      const unsigned Size = Insn >> 30;
      const unsigned Scale = IsVector && Opc >= 2 ? 4 : Size;
      const bool IsLoad =
          IsVector ? (Opc & 1) : Opc != 0 && !(Size == 3 && Opc == 2);
      const uint64_t Value = getValue(Rn, Offset);
      if (IsLoad && Value != Unknown)
        addLoad(Value + (uint64_t((Insn >> 10) & 0xfff) << Scale),
                1ULL << Scale);
    } else if ((Insn & 0x3b200000) == 0x38000000 ||
               (Insn & 0x3b200400) == 0x38200000 ||
               (Insn & 0x3a400000) == 0x28400000 ||
               (Insn & 0x3f400000) == 0x08400000 ||
               (Insn & 0x3fa07c00) == 0x08a07c00 ||
               (Insn & 0xbe400000) == 0x0c400000) {
      // Other loads: with a signed offset, with an offset in a register,
      // atomic and exclusive ones, compare and swap, of a pair of
      // registers, of vectors.
      const uint64_t Value = getValue(Rn, Offset);
      if (Value == Unknown)
        continue;
      // The first byte that is read and the number of bytes.
      uint64_t First = Value;
      uint64_t Size = 1ULL << (Insn >> 30);
      // True for the accesses to the elements of a table.
      bool IsElement = false;
      if ((Insn & 0x3b200000) == 0x38000000) {
        if (((Insn >> 22) & 3) == 0 && !(IsVector && (Insn & 0x00800000)))
          continue;
        if (IsVector && (Insn & 0x00800000))
          Size = 16;
        const unsigned Mode = (Insn >> 10) & 3;
        if (Mode == 1)
          IsElement = true;
        else
          First += SignExtend64<9>((Insn >> 12) & 0x1ff);
      } else if ((Insn & 0x3a400000) == 0x28400000) {
        const unsigned Opc = Insn >> 30;
        const unsigned Scale = IsVector ? 2 + Opc : 2 + (Opc >> 1);
        Size = 2ULL << Scale;
        if (((Insn >> 23) & 3) == 1)
          IsElement = true;
        else
          First += uint64_t(SignExtend64<7>((Insn >> 15) & 0x7f)) << Scale;
      } else if ((Insn & 0x3f000000) == 0x08000000) {
        // The exclusive loads of a pair read two registers.
        Size *= 2;
      } else if ((Insn & 0xbe400000) == 0x0c400000) {
        // Up to four vectors.
        Size = 64;
        IsElement = Insn & 0x00800000;
      } else {
        IsElement = true;
      }
      if (Loads)
        Loads->push_back(
            {First, Size,
             IsElement ? std::optional<uint64_t>(Value) : std::nullopt});
    }
  }
}

RawCodeHandler::Padding
AArch64RawCodeHandler::getTrailingPadding(ArrayRef<uint8_t> Code) const {
  // The last word of the first \p Size bytes of the code.
  auto getLastWord = [&](uint64_t Size) {
    return support::endian::read32le(Code.data() + Size - 4);
  };
  uint64_t Size = Code.size();
  while (Size >= 4 && getLastWord(Size) == 0)
    Size -= 4;
  const uint64_t NumZeroBytes = Code.size() - Size;
  // Words of zeros and nop.
  while (Size >= 4 && (getLastWord(Size) == 0 || getLastWord(Size) == Nop))
    Size -= 4;
  return {Code.size() - Size, NumZeroBytes};
}

//===----------------------------------------------------------------------===//
// The code that leads from the entry of a function in the input to its new
// code (bolt/Passes/EntryRedirect.h).
//
// The original entry is replaced by one instruction:
//
//   b copy                          if the new code is in the range of b,
//   b island                        otherwise.
//
// A branch island is 16 bytes:
//
//   stp x16, x17, [sp, #-144]!
//   adrp x16, landing@PAGE          (pages of 4 KiB)
//   add x16, x16, landing@PAGEOFF
//   br x16
//
// A landing is 8 bytes:
//
//   ldp x16, x17, [sp], #144
//   b copy
//
// The new code is entered with every register, sp and the flags as they were
// at the original entry. x30 and x18 are not used. The only memory written is
// [sp - 144, sp - 128), below the 128 bytes under sp that a function may use
// without moving sp where the ABI has such a red zone. sp stays aligned to 16
// bytes.
//===----------------------------------------------------------------------===//

namespace {

/// Largest distances of b, backward and forward.
constexpr uint64_t BranchBackward = 1ULL << 27;
constexpr uint64_t BranchForward = (1ULL << 27) - 4;
/// Largest distances of adrp in pages of 4 KiB.
constexpr uint64_t AdrpBackward = 1ULL << 20;
constexpr uint64_t AdrpForward = (1ULL << 20) - 1;

constexpr RawCodeHandler::RedirectLayout Layout = {
    /*IslandSize=*/16,
    /*LandingSize=*/8,
    /*StackAdjustment=*/144,
    /*LandingBranchOffset=*/4,
    /*PageSize=*/4096,
    /*IslandPageOffset=*/4,
    /*PagesBackward=*/AdrpBackward,
    /*PagesForward=*/AdrpForward};

constexpr uint32_t StpX16X17 = 0xa9b747f0; // stp x16, x17, [sp, #-144]!
constexpr uint32_t LdpX16X17 = 0xa8c947f0; // ldp x16, x17, [sp], #144
constexpr uint32_t BrX16 = 0xd61f0200;     // br x16

} // namespace

RawCodeHandler::BranchRange AArch64RawCodeHandler::getBranchRange() const {
  return {BranchBackward, BranchForward};
}

std::optional<uint32_t> AArch64RawCodeHandler::encodeBranch(uint64_t From,
                                                            uint64_t To) const {
  if (From % 4 || To % 4)
    return std::nullopt;
  uint64_t Words;
  if (To >= From) {
    if (To - From > BranchForward)
      return std::nullopt;
    Words = (To - From) / 4;
  } else {
    if (From - To > BranchBackward)
      return std::nullopt;
    Words = 0 - (From - To) / 4;
  }
  return static_cast<uint32_t>(0x14000000 | (Words & 0x03ffffff));
}

const RawCodeHandler::RedirectLayout &
AArch64RawCodeHandler::getRedirectLayout() const {
  return Layout;
}

std::optional<SmallVector<uint32_t, 4>>
AArch64RawCodeHandler::encodeIsland(uint64_t Island, uint64_t Landing) const {
  if (Island % 4 || Landing % 4 ||
      Island > UINT64_MAX - Layout.IslandSize + 1 ||
      Landing > UINT64_MAX - Layout.LandingSize + 1)
    return std::nullopt;
  const uint64_t From = (Island + 4) >> 12;
  const uint64_t To = Landing >> 12;
  uint64_t Pages;
  if (To >= From) {
    if (To - From > AdrpForward)
      return std::nullopt;
    Pages = To - From;
  } else {
    if (From - To > AdrpBackward)
      return std::nullopt;
    Pages = 0 - (From - To);
  }
  const uint32_t Adrp =
      0x90000010 | ((Pages & 3) << 29) | (((Pages >> 2) & 0x7ffff) << 5);
  const uint32_t Add = 0x91000210 | ((Landing & 0xfff) << 10);
  return SmallVector<uint32_t, 4>{StpX16X17, Adrp, Add, BrX16};
}

std::optional<SmallVector<uint32_t, 2>>
AArch64RawCodeHandler::encodeLanding(uint64_t Landing, uint64_t Copy) const {
  if (Landing % 4 || Landing > UINT64_MAX - Layout.LandingSize + 1)
    return std::nullopt;
  std::optional<uint32_t> Branch = encodeBranch(Landing + 4, Copy);
  if (!Branch)
    return std::nullopt;
  return SmallVector<uint32_t, 2>{LdpX16X17, *Branch};
}

namespace llvm::bolt {

std::unique_ptr<RawCodeHandler> createAArch64RawCodeHandler() {
  return std::make_unique<AArch64RawCodeHandler>();
}

} // namespace llvm::bolt
