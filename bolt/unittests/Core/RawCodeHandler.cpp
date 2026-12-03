//===- bolt/unittests/Core/RawCodeHandler.cpp -----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/RawCodeHandler.h"
#include "AArch64TestImage.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"
#include "gtest/gtest.h"
#include <tuple>

using namespace llvm;
using namespace llvm::bolt;

namespace {

#ifdef AARCH64_AVAILABLE

using InstKind = RawCodeHandler::InstKind;

constexpr uint32_t Nop = 0xd503201f;
constexpr uint32_t Ret = 0xd65f03c0;
constexpr uint32_t RetX1 = 0xd65f0020;
constexpr uint32_t RetAA = 0xd65f0bff;
constexpr uint32_t RetAB = 0xd65f0fff;
/// retaasppc and retabsppc with the address of the instruction 8 bytes before
/// them.
constexpr uint32_t RetAASPPC = 0x5500005f;
constexpr uint32_t RetABSPPC = 0x5520005f;
constexpr uint32_t BrX16 = 0xd61f0200;
constexpr uint32_t BraaX16 = 0xd71f0a10;
constexpr uint32_t BlrX8 = 0xd63f0100;
constexpr uint32_t Brk1 = 0xd4200020;
constexpr uint32_t Hlt = 0xd4400000;
constexpr uint32_t Svc = 0xd4001001;
constexpr uint32_t Udf = 0x0000dead;
constexpr uint32_t AddX0X0X1 = 0x8b010000;
/// cbgt x0, x1, with the destination 16 bytes on.
constexpr uint32_t CompareAndBranch = 0xf4010080;
/// The trap of __builtin_debugtrap(), brk #0xf000.
constexpr uint32_t DebuggerTrap = 0xd43e0000;

/// The instruction \p Opcode with a destination \p Offset bytes on, in a
/// field of \p Bits bits that starts at bit \p Shift.
uint32_t branch(uint32_t Opcode, int64_t Offset, unsigned Bits,
                unsigned Shift) {
  return Opcode |
         ((static_cast<uint64_t>(Offset / 4) & maskTrailingOnes<uint64_t>(Bits))
          << Shift);
}
uint32_t b(int64_t Offset) { return branch(0x14000000, Offset, 26, 0); }
uint32_t bl(int64_t Offset) { return branch(0x94000000, Offset, 26, 0); }
uint32_t bne(int64_t Offset) { return branch(0x54000001, Offset, 19, 5); }
uint32_t bcne(int64_t Offset) { return branch(0x54000011, Offset, 19, 5); }
uint32_t cbz(int64_t Offset) { return branch(0xb4000000, Offset, 19, 5); }
uint32_t cbnzw(int64_t Offset) { return branch(0x35000003, Offset, 19, 5); }
uint32_t tbz(int64_t Offset) { return branch(0x36180000, Offset, 14, 5); }
uint32_t tbnz(int64_t Offset) { return branch(0xb7f80001, Offset, 14, 5); }

const RawCodeHandler &handler() {
  static const std::unique_ptr<RawCodeHandler> Handler =
      createAArch64RawCodeHandler();
  return *Handler;
}

RawCodeHandler::InstInfo classify(uint32_t Word) {
  return handler().classify(Word);
}

InstKind kind(uint32_t Word) { return classify(Word).Kind; }

// The queries of the analyses about a word.
std::optional<uint64_t> directBranchTarget(uint32_t Word, uint64_t PC) {
  return classify(Word).getDirectTarget(PC);
}
bool isTrap(uint32_t Word) { return classify(Word).isTrap(); }
bool isEndOfExecution(uint32_t Word) {
  return classify(Word).isEndOfExecution();
}
bool isControlTransfer(uint32_t Word) {
  return classify(Word).isControlTransfer();
}

TEST(AArch64RawCodeHandlerTest, DirectBranchTarget) {
  const uint64_t PC = 0x100000000ULL;
  EXPECT_EQ(directBranchTarget(b(0), PC), PC);
  EXPECT_EQ(directBranchTarget(b(8), PC), PC + 8);
  EXPECT_EQ(directBranchTarget(b(-8), PC), PC - 8);
  EXPECT_EQ(directBranchTarget(bl(-4), PC), PC - 4);
  // The limits of the fields.
  EXPECT_EQ(directBranchTarget(b((1 << 27) - 4), PC), PC + (1 << 27) - 4);
  EXPECT_EQ(directBranchTarget(bl(-(1 << 27)), PC), PC - (1 << 27));
  EXPECT_EQ(directBranchTarget(bne((1 << 20) - 4), PC), PC + (1 << 20) - 4);
  EXPECT_EQ(directBranchTarget(bne(-(1 << 20)), PC), PC - (1 << 20));
  EXPECT_EQ(directBranchTarget(cbz(12), PC), PC + 12);
  EXPECT_EQ(directBranchTarget(cbnzw(-(1 << 20)), PC), PC - (1 << 20));
  EXPECT_EQ(directBranchTarget(tbz((1 << 15) - 4), PC), PC + (1 << 15) - 4);
  EXPECT_EQ(directBranchTarget(tbnz(-(1 << 15)), PC), PC - (1 << 15));
  // Instructions that are not branches with a destination in the word.
  for (uint32_t Word :
       {Nop, Ret, BrX16, BlrX8, Brk1, Udf, AddX0X0X1, CompareAndBranch})
    EXPECT_EQ(directBranchTarget(Word, PC), std::nullopt) << Word;
  // The address space is a ring.
  EXPECT_EQ(directBranchTarget(b(-8), 4), 0xfffffffffffffffcULL);
  EXPECT_EQ(directBranchTarget(bl(8), 0xfffffffffffffffcULL), 4u);
}

TEST(AArch64RawCodeHandlerTest, IsTrap) {
  EXPECT_TRUE(isTrap(Brk1));
  EXPECT_TRUE(isTrap(0xd4200000));
  EXPECT_TRUE(isTrap(Udf));
  EXPECT_TRUE(isTrap(0));
  // A debugger continues after the trap of __builtin_debugtrap().
  EXPECT_FALSE(isTrap(DebuggerTrap));
  EXPECT_EQ(DebuggerTrap, 0xd4200000u | (0xf000u << 5));
  EXPECT_FALSE(isTrap(Hlt));
  EXPECT_FALSE(isTrap(Svc));
  EXPECT_FALSE(isTrap(0x00010000));
  for (uint32_t Word : {Nop, Ret, BrX16, BlrX8, AddX0X0X1, b(8), bl(8)})
    EXPECT_FALSE(isTrap(Word)) << Word;
}

TEST(AArch64RawCodeHandlerTest, IsEndOfExecution) {
  for (uint32_t Word :
       {Ret, RetX1, RetAA, RetAB, BrX16, b(8), b(-8), Brk1, Udf})
    EXPECT_TRUE(isEndOfExecution(Word)) << Word;
  // Execution can continue after a call, a conditional branch and a trap
  // that a debugger continues after. The branches that check a pointer and
  // the returns that check theirs with the address of an instruction are
  // not in the list.
  for (uint32_t Word :
       {Nop, BlrX8, bl(8), bne(8), cbz(8), tbz(8), DebuggerTrap, AddX0X0X1,
        BraaX16, RetAASPPC, RetABSPPC, CompareAndBranch})
    EXPECT_FALSE(isEndOfExecution(Word)) << Word;
}

TEST(AArch64RawCodeHandlerTest, IsControlTransfer) {
  for (uint32_t Word : {Ret, RetX1, RetAA, RetAASPPC, RetABSPPC, BrX16, BraaX16,
                        BlrX8, b(8), bl(8), bne(8), cbz(8), cbnzw(8), tbz(8),
                        tbnz(8), Brk1, Udf, CompareAndBranch})
    EXPECT_TRUE(isControlTransfer(Word)) << Word;
  for (uint32_t Word : {Nop, AddX0X0X1, DebuggerTrap, Hlt, Svc})
    EXPECT_FALSE(isControlTransfer(Word)) << Word;
}

TEST(AArch64RawCodeHandlerTest, BranchKinds) {
  EXPECT_EQ(kind(b(8)), InstKind::Branch);
  EXPECT_EQ(kind(b(-(1 << 27))), InstKind::Branch);
  EXPECT_EQ(kind(bl(8)), InstKind::Call);
  EXPECT_EQ(classify(bl(-(1 << 27))).Displacement, -(1 << 27));
  EXPECT_EQ(classify(b((1 << 27) - 4)).Displacement, (1 << 27) - 4);
  for (uint32_t Word : {bne(8), cbz(8), cbnzw(8), tbz(8), tbnz(8)}) {
    EXPECT_EQ(kind(Word), InstKind::ConditionalBranch) << Word;
    EXPECT_EQ(classify(Word).Displacement, 8) << Word;
    EXPECT_TRUE(classify(Word).isConditionalBranch()) << Word;
  }
  EXPECT_EQ(classify(bne(-(1 << 20))).Displacement, -(1 << 20));
  EXPECT_EQ(classify(tbnz(-(1 << 15))).Displacement, -(1 << 15));
  // bc.ne: a conditional branch with a destination that BOLT does not emit.
  EXPECT_EQ(kind(bcne(8)), InstKind::HintedConditionalBranch);
  EXPECT_TRUE(classify(bcne(8)).isConditionalBranch());
  EXPECT_TRUE(classify(bcne(8)).isControlTransfer());
  EXPECT_EQ(directBranchTarget(bcne(-8), 0x1000), 0xff8u);
  // Compare and branch, with 64 and with 32 bits, with a register and with
  // a number.
  for (uint32_t Word :
       {CompareAndBranch, 0x74010080u, 0xf5010080u, 0x75010080u})
    EXPECT_EQ(kind(Word), InstKind::CompareAndBranch) << Word;
  EXPECT_FALSE(classify(CompareAndBranch).isConditionalBranch());
  // The bit next to the operation code of b.cond is not a part of it.
  EXPECT_EQ(kind(0x55000001), InstKind::Other);
  for (uint32_t Word : {Nop, AddX0X0X1, BrX16, BlrX8, Ret, Svc, Brk1})
    EXPECT_FALSE(classify(Word).isConditionalBranch()) << Word;
}

TEST(AArch64RawCodeHandlerTest, IndirectKinds) {
  EXPECT_EQ(kind(BrX16), InstKind::IndirectBranch);
  EXPECT_EQ(classify(BrX16).Reg, 16);
  EXPECT_EQ(kind(BlrX8), InstKind::IndirectCall);
  EXPECT_EQ(classify(BlrX8).Reg, 8);
  EXPECT_EQ(kind(Ret), InstKind::Return);
  EXPECT_EQ(classify(Ret).Reg, 30);
  EXPECT_EQ(kind(RetX1), InstKind::Return);
  EXPECT_EQ(classify(RetX1).Reg, 1);
  // The register 31 of these instructions is the zero register.
  EXPECT_EQ(kind(0xd61f03e0), InstKind::IndirectBranch);
  EXPECT_EQ(classify(0xd61f03e0).Reg, 31);

  // blraaz x8, blrabz x8, blraa x8, x9 and blrab x8, sp.
  for (uint32_t Word : {0xd63f091fu, 0xd63f0d1fu, 0xd73f0909u, 0xd73f0d1fu}) {
    EXPECT_EQ(kind(Word), InstKind::AuthIndirectCall) << Word;
    EXPECT_EQ(classify(Word).Reg, 8) << Word;
  }
  // Words with the operation code of blr that are not instructions.
  for (uint32_t Word : {0xd63e0100u, 0xd63f1100u, 0xd73e0100u, 0xd62f0100u}) {
    EXPECT_EQ(kind(Word), InstKind::UnknownIndirectCall) << Word;
    EXPECT_EQ(classify(Word).Reg, 8) << Word;
  }
  // retaa and retab: they name no register.
  for (uint32_t Word : {RetAA, RetAB}) {
    EXPECT_EQ(kind(Word), InstKind::AuthReturn) << Word;
    EXPECT_EQ(classify(Word).Reg, 0) << Word;
  }
  // braa x16, x16, braaz x16, eret, eretaa, drps, and words with the
  // operation codes of br and ret that are not instructions.
  for (uint32_t Word :
       {BraaX16, 0xd61f0a1fu, 0xd69f03e0u, 0xd69f0bffu, 0xd6bf03e0u,
        0xd61e0200u, 0xd65f03c1u, 0xd6df03c0u, 0xd7ff0000u})
    EXPECT_EQ(kind(Word), InstKind::OtherIndirect) << Word;
  // The words that differ from retaa in one bit: retaasppcr x30, which
  // checks the address with a register as well, and three that are not
  // instructions.
  for (uint32_t Word : {0xd65f0bfeu, 0xd65f0bdfu, 0xd65f03ffu, 0xd65f0b7fu})
    EXPECT_EQ(kind(Word), InstKind::OtherIndirect) << Word;

  // The returns that check the address with the address of an instruction,
  // which is in the word: with both keys, and with the smallest and the
  // largest distance. They name no register.
  for (uint32_t Word :
       {RetAASPPC, RetABSPPC, 0x5500001fu, 0x551fffffu, 0x553fffffu}) {
    EXPECT_EQ(kind(Word), InstKind::OtherIndirect) << Word;
    EXPECT_EQ(classify(Word).Reg, 0) << Word;
    EXPECT_EQ(directBranchTarget(Word, 0x1000), std::nullopt) << Word;
  }
  // Words that differ from them in the bits that these instructions have
  // as zeros and as ones are none of the kinds.
  for (uint32_t Word : {0x5540001fu, 0x5580001fu, 0x5500001eu, 0x5500001du,
                        0x5500001bu, 0x55000017u, 0x5500000fu, 0x5700001fu})
    EXPECT_EQ(kind(Word), InstKind::Other) << Word;

  for (uint32_t Word : {BrX16, BlrX8, Ret, 0xd63f091fu, 0xd63e0100u, RetAA,
                        RetAASPPC, RetABSPPC}) {
    EXPECT_TRUE(classify(Word).isIndirect()) << Word;
    EXPECT_TRUE(classify(Word).isControlTransfer()) << Word;
  }
  for (uint32_t Word : {Nop, b(8), bl(8), bne(8), Brk1, Svc, 0xd5000000u})
    EXPECT_FALSE(classify(Word).isIndirect()) << Word;

  // The calls, and the words with the operation code of blr.
  for (uint32_t Word : {bl(8), BlrX8, 0xd63f091fu, 0xd73f0909u})
    EXPECT_TRUE(classify(Word).isCall()) << Word;
  for (uint32_t Word :
       {b(8), BrX16, Ret, 0xd63e0100u, BraaX16, RetAASPPC, Svc, Nop})
    EXPECT_FALSE(classify(Word).isCall()) << Word;
  for (uint32_t Word : {BlrX8, 0xd63f091fu, 0xd73f0909u, 0xd63e0100u})
    EXPECT_TRUE(classify(Word).hasIndirectCallOpcode()) << Word;
  for (uint32_t Word :
       {bl(8), BrX16, Ret, BraaX16, RetAA, RetAASPPC, 0xd69f03e0u})
    EXPECT_FALSE(classify(Word).hasIndirectCallOpcode()) << Word;
}

TEST(AArch64RawCodeHandlerTest, ExceptionAndSystemKinds) {
  EXPECT_EQ(kind(Svc), InstKind::SystemCall);
  EXPECT_EQ(kind(0xd4000001), InstKind::SystemCall);
  // hvc #0 and smc #0x10.
  EXPECT_EQ(kind(0xd4000002), InstKind::HypervisorCall);
  EXPECT_EQ(kind(0xd4000203), InstKind::HypervisorCall);
  EXPECT_EQ(kind(Brk1), InstKind::Trap);
  EXPECT_EQ(kind(0xd4200000), InstKind::Trap);
  EXPECT_EQ(kind(0xd43e0020), InstKind::Trap);
  EXPECT_EQ(kind(DebuggerTrap), InstKind::DebuggerTrap);
  // hlt and dcps1 are none of the kinds, and neither is a word with another
  // value in the bits that these instructions have as zero.
  for (uint32_t Word : {Hlt, 0xd4a00001u, 0xd4000004u, 0xd4200001u})
    EXPECT_EQ(kind(Word), InstKind::Other) << Word;

  EXPECT_EQ(kind(Udf), InstKind::Undefined);
  EXPECT_EQ(kind(0), InstKind::Undefined);
  EXPECT_EQ(kind(0x0000ffff), InstKind::Undefined);
  EXPECT_EQ(kind(0x00010000), InstKind::Other);

  EXPECT_EQ(kind(Nop), InstKind::NoOp);
  // yield, paciasp, bti c and pacia1716 are hints, not no-ops.
  for (uint32_t Word : {0xd503203fu, 0xd503233fu, 0xd503245fu, 0xd503211fu})
    EXPECT_EQ(kind(Word), InstKind::Other) << Word;

  // sysl x4, #3, c1, c2, #1, and the lowest and highest words of sysl.
  for (uint32_t Word : {0xd52b1224u, 0xd5280000u, 0xd52fffffu})
    EXPECT_EQ(kind(Word), InstKind::SystemResult) << Word;
  // sys, msr and mrs.
  for (uint32_t Word : {0xd5087620u, 0xd51bd040u, 0xd53bd040u, 0xd5300000u})
    EXPECT_EQ(kind(Word), InstKind::Other) << Word;

  // add x0, x0, x1, mov x0, x1, mov x0, #0 and ldr x0, [x1]. Words that
  // are not udf because of bit 16 or bit 29, and words whose bits 28 to 26
  // are not those of the branches.
  for (uint32_t Word :
       {AddX0X0X1, a64::mov(0, 1), a64::movImm(0, 0), a64::ldr(0, 1),
        0x00010000u, 0x20000000u, 0x0c000000u, 0x1e000000u, 0xffffffffu})
    EXPECT_EQ(kind(Word), InstKind::Other) << Word;
}

TEST(AArch64RawCodeHandlerTest, RegistersWithoutNames) {
  const RawCodeHandler &Handler = handler();
  auto mayUse = [&](uint32_t Word, unsigned Reg) {
    return Handler.classify(Word, Reg).MayUseQueriedReg;
  };
  // pacia171615, pacib171615, autia171615 and autib171615 sign and check x17
  // with x16 and x15. None of their words names x16 or x17; that of autib171615
  // has the number of x15 in one of the positions where instructions name
  // registers.
  for (uint32_t Word : {0xdac18bfeu, 0xdac18ffeu, 0xdac1bbfeu, 0xdac1bffeu}) {
    for (unsigned Reg : {15u, 16u, 17u})
      EXPECT_TRUE(mayUse(Word, Reg)) << Word << ' ' << Reg;
    for (unsigned Reg : {0u, 13u, 18u})
      EXPECT_FALSE(mayUse(Word, Reg)) << Word << ' ' << Reg;
  }
  // Not the words next to them: paciasppc, and two that are not instructions.
  for (uint32_t Word : {0xdac1a3feu, 0xdac19bfeu, 0xdac1abfeu})
    EXPECT_FALSE(mayUse(Word, 16)) << Word;
}

TEST(AArch64RawCodeHandlerTest, ReadsFarStubRegWithNext) {
  const RawCodeHandler &Handler = handler();
  constexpr uint32_t Pacm = 0xd50324ff;
  constexpr uint32_t Paciasp = 0xd503233f;
  constexpr uint32_t Pacibsp = 0xd503237f;
  constexpr uint32_t Autiasp = 0xd50323bf;
  constexpr uint32_t Autibsp = 0xd50323ff;
  // pacm makes an instruction that checks the return address with the
  // stack pointer check it with the address in x16 as well.
  for (uint32_t Next : {Autiasp, Autibsp, RetAA, RetAB})
    EXPECT_TRUE(Handler.readsFarStubRegWithNext(Pacm, Next)) << Next;
  // Not an instruction that signs the return address, and no other one.
  // autia1716 and autib1716 read x16 with and without pacm: their own
  // descriptions have the register.
  for (uint32_t Next : {Paciasp, Pacibsp, Pacm, Nop, Ret, BrX16, AddX0X0X1,
                        0xd503219fu, 0xd50321dfu})
    EXPECT_FALSE(Handler.readsFarStubRegWithNext(Pacm, Next)) << Next;
  // No other instruction before the check.
  for (uint32_t Word : {Nop, Paciasp, Autiasp, 0xd50324dfu, 0xd50320ffu})
    EXPECT_FALSE(Handler.readsFarStubRegWithNext(Word, Autiasp)) << Word;
  // Without the instruction that follows: it can.
  EXPECT_TRUE(Handler.readsFarStubRegWithNext(Pacm, std::nullopt));
  EXPECT_FALSE(Handler.readsFarStubRegWithNext(Nop, std::nullopt));
}

TEST(AArch64RawCodeHandlerTest, RegisterUse) {
  const RawCodeHandler &Handler = handler();
  auto mayUse = [&](uint32_t Word, unsigned Reg) {
    return Handler.classify(Word, Reg).MayUseQueriedReg;
  };
  // x16 in each of the four places: mov x16, x0; ldr x0, [x16];
  // add x0, x1, x16; ldp x0, x16, [sp].
  for (uint32_t Word : {a64::mov(16, 0), a64::ldr(0, 16), a64::addReg(0, 1, 16),
                        a64::ldp(0, 16, 31)}) {
    EXPECT_TRUE(mayUse(Word, 16)) << Word;
    EXPECT_FALSE(mayUse(Word, 17)) << Word;
  }
  // add x0, x1, x2 names three registers; the fourth place has 0.
  for (unsigned Reg : {0u, 1u, 2u})
    EXPECT_TRUE(mayUse(a64::addReg(0, 1, 2), Reg)) << Reg;
  for (unsigned Reg : {3u, 16u, 30u, 31u})
    EXPECT_FALSE(mayUse(a64::addReg(0, 1, 2), Reg)) << Reg;
  // pacia1716, autia1716, paciasp and bti c name no register.
  for (uint32_t Word : {0xd503211fu, 0xd503219fu, 0xd503233fu, 0xd503245fu})
    for (unsigned Reg : {0u, 16u, 17u, 30u})
      EXPECT_TRUE(mayUse(Word, Reg)) << Word << ' ' << Reg;
  // nop does not use a register. Its bits name 0, 3, 8 and 31.
  EXPECT_FALSE(mayUse(Nop, 16));
  EXPECT_FALSE(mayUse(Nop, 17));
  EXPECT_TRUE(mayUse(Nop, 31));
  // svc #0x80, ret and b name no register 16 either, and br x16 does.
  for (uint32_t Word : {Svc, Ret, b(8)})
    EXPECT_FALSE(mayUse(Word, 16)) << Word;
  EXPECT_TRUE(mayUse(BrX16, 16));

  // The rest of the result is that of classify(Word).
  for (uint32_t Word :
       {Nop, Ret, BrX16, BlrX8, Brk1, Svc, Udf, AddX0X0X1, b(-8), bl(8), bne(8),
        tbz(8), CompareAndBranch, RetAASPPC}) {
    const RawCodeHandler::InstInfo With = Handler.classify(Word, 16);
    const RawCodeHandler::InstInfo Without = Handler.classify(Word);
    EXPECT_EQ(With.Kind, Without.Kind) << Word;
    EXPECT_EQ(With.Reg, Without.Reg) << Word;
    EXPECT_EQ(With.Displacement, Without.Displacement) << Word;
    // Without a queried register, nothing is known not to be used.
    EXPECT_TRUE(Without.MayUseQueriedReg) << Word;
  }
}

TEST(AArch64RawCodeHandlerTest, MatchAddress) {
  const RawCodeHandler &Handler = handler();
  const uint64_t PC = 0x100003ff8ULL;
  // adr x3: an address, up to 1 MiB away.
  for (int64_t Offset : {0x1234, 0, -4, -1, 3, (1 << 20) - 1, -(1 << 20)}) {
    const uint32_t Word = a64::adr(3, PC, PC + Offset);
    EXPECT_EQ(kind(Word), InstKind::Address) << Offset;
    const auto Address = Handler.matchAddress(Word, PC);
    ASSERT_TRUE(Address) << Offset;
    EXPECT_EQ(Address->Reg, 3) << Offset;
    EXPECT_EQ(Address->Value, PC + Offset) << Offset;
    EXPECT_EQ(Address->Size, 1u) << Offset;
    EXPECT_FALSE(Address->isPage()) << Offset;
  }
  // adrp x5: the address of a page of 4 KiB, up to 4 GiB away. The page of
  // the instruction counts, not the instruction.
  for (int64_t Pages : {0, 1, -1, 0xa001, (1 << 20) - 1, -(1 << 20)}) {
    const uint64_t Page =
        (PC & ~0xfffULL) + (static_cast<uint64_t>(Pages) << 12);
    const uint32_t Word = a64::adrp(5, PC, Page + 0xabc);
    EXPECT_EQ(kind(Word), InstKind::Address) << Pages;
    const auto Address = Handler.matchAddress(Word, PC);
    ASSERT_TRUE(Address) << Pages;
    EXPECT_EQ(Address->Reg, 5) << Pages;
    EXPECT_EQ(Address->Value, Page) << Pages;
    EXPECT_EQ(Address->Size, 0x1000u) << Pages;
    EXPECT_TRUE(Address->isPage()) << Pages;
  }
  // The address space is a ring.
  EXPECT_EQ(Handler.matchAddress(a64::adr(0, 4, 0), 0)->Value,
            0xfffffffffffffffcULL);
  EXPECT_EQ(Handler.matchAddress(a64::adrp(0, 0x1000, 0), 0)->Value,
            0xfffffffffffff000ULL);
  // The zero register is not a destination.
  EXPECT_EQ(Handler.matchAddress(a64::adr(31, PC, PC + 8), PC)->Reg,
            RawCodeHandler::NoRegister);
  EXPECT_EQ(Handler.matchAddress(a64::adrp(31, PC, PC), PC)->Reg,
            RawCodeHandler::NoRegister);
  EXPECT_EQ(Handler.matchAddress(a64::adr(30, PC, PC + 8), PC)->Reg, 30);

  // add, a load of a literal, b, and words with another value in the bits
  // next to the operation code of adr.
  for (uint32_t Word : {a64::addImm(0, 0, 8), a64::ldrLiteral(0, PC, PC + 8),
                        b(8), Nop, 0x11000000u, 0x14000000u, 0x12000000u}) {
    EXPECT_NE(kind(Word), InstKind::Address) << Word;
    EXPECT_FALSE(Handler.matchAddress(Word, PC)) << Word;
  }
}

TEST(AArch64RawCodeHandlerTest, MatchAddImmediate) {
  const RawCodeHandler &Handler = handler();
  // add x1, x2, #0x123
  auto Add = Handler.matchAddImmediate(a64::addImm(1, 2, 0x123));
  ASSERT_TRUE(Add);
  EXPECT_EQ(Add->Rd, 1);
  EXPECT_EQ(Add->Rn, 2);
  EXPECT_EQ(Add->Imm, 0x123u);
  EXPECT_FALSE(Add->IsShifted);
  // add x1, x2, #0xfff, lsl #12
  Add = Handler.matchAddImmediate(a64::addImm(1, 2, 0xfff) | 0x00400000);
  ASSERT_TRUE(Add);
  EXPECT_EQ(Add->Imm, 0xfff000u);
  EXPECT_TRUE(Add->IsShifted);
  // add x1, x2, #0, lsl #12
  Add = Handler.matchAddImmediate(a64::addImm(1, 2, 0) | 0x00400000);
  ASSERT_TRUE(Add);
  EXPECT_EQ(Add->Imm, 0u);
  EXPECT_TRUE(Add->IsShifted);
  // add sp, sp, #16 and add x29, sp, #16: 31 is the stack pointer here.
  Add = Handler.matchAddImmediate(a64::addImm(31, 31, 16));
  ASSERT_TRUE(Add);
  EXPECT_EQ(Add->Rd, RawCodeHandler::NoRegister);
  EXPECT_EQ(Add->Rn, RawCodeHandler::NoRegister);
  EXPECT_EQ(Add->Imm, 16u);
  Add = Handler.matchAddImmediate(a64::addImm(29, 31, 16));
  ASSERT_TRUE(Add);
  EXPECT_EQ(Add->Rd, 29);
  EXPECT_EQ(Add->Rn, RawCodeHandler::NoRegister);

  // add w1, w2, #1; adds, sub and subs x1, x2, #1; a word with the bit
  // above the shift set; add x1, x2, x3; adr.
  for (uint32_t Word : {0x11000441u, 0xb1000441u, 0xd1000441u, 0xf1000441u,
                        0x91800441u, a64::addReg(1, 2, 3), a64::adr(1, 0, 8)})
    EXPECT_FALSE(Handler.matchAddImmediate(Word)) << Word;
}

/// The bytes of the instructions \p Words.
std::vector<uint8_t> bytes(std::initializer_list<uint32_t> Words) {
  std::vector<uint8_t> Bytes(4 * Words.size());
  size_t I = 0;
  for (uint32_t Word : Words)
    support::endian::write32le(Bytes.data() + 4 * I++, Word);
  return Bytes;
}

TEST(AArch64RawCodeHandlerTest, MatchThunk) {
  const RawCodeHandler &Handler = handler();
  const uint64_t PC = 0x100003ff8ULL;
  auto match = [&](std::initializer_list<uint32_t> Words) {
    return Handler.matchThunk(bytes(Words), PC);
  };
  // adrp x16, target@PAGE; add x16, x16, target@PAGEOFF; br x16, to a
  // higher and to a lower page.
  for (uint64_t Target : {0x10a004abcULL, 0xf0000010ULL, 0x100003000ULL}) {
    EXPECT_EQ(match({a64::adrp(16, PC, Target),
                     a64::addImm(16, 16, Target & 0xfff), a64::br(16)}),
              Target);
    // What follows does not matter.
    EXPECT_EQ(match({a64::adrp(16, PC, Target),
                     a64::addImm(16, 16, Target & 0xfff), a64::br(16), Nop}),
              Target);
  }
  const uint64_t Target = 0x10a004abcULL;
  const uint32_t Adrp = a64::adrp(16, PC, Target);
  const uint32_t Add = a64::addImm(16, 16, Target & 0xfff);
  EXPECT_EQ(match({a64::adrp(17, PC, Target),
                   a64::addImm(17, 17, Target & 0xfff), a64::br(17)}),
            Target);
  // One register in all three instructions.
  EXPECT_FALSE(match({Adrp, a64::addImm(17, 16, 0xabc), a64::br(16)}));
  EXPECT_FALSE(match({Adrp, a64::addImm(16, 17, 0xabc), a64::br(16)}));
  EXPECT_FALSE(match({Adrp, Add, a64::br(17)}));
  // adr in place of adrp, an add with a shifted number, of 32 bits, and a
  // call or a return in place of the branch.
  EXPECT_FALSE(match({a64::adr(16, PC, PC + 8), Add, a64::br(16)}));
  EXPECT_FALSE(match({Adrp, Add | 0x00400000, a64::br(16)}));
  EXPECT_FALSE(match({Adrp, Add & 0x7fffffff, a64::br(16)}));
  EXPECT_FALSE(match({Adrp, Add, a64::blr(16)}));
  EXPECT_FALSE(match({Adrp, Add, a64::retReg(16)}));
  EXPECT_FALSE(match({Adrp, Add, BraaX16}));
  // Code that ends before the branch, or in it.
  EXPECT_FALSE(match({Adrp, Add}));
  EXPECT_FALSE(match({}));
  std::vector<uint8_t> Short = bytes({Adrp, Add, a64::br(16)});
  Short.pop_back();
  EXPECT_FALSE(Handler.matchThunk(Short, PC));
}

TEST(AArch64RawCodeHandlerTest, MatchPCRelativeLoad) {
  const RawCodeHandler &Handler = handler();
  using DestKind = RawCodeHandler::PCRelativeLoad::DestKind;
  const uint64_t PC = 0x100003ff8ULL;
  struct Case {
    uint32_t Word;
    DestKind Dest;
    uint64_t Size;
  };
  // The address is up to 1 MiB away, in steps of 4 bytes.
  for (int64_t Offset : {8, 0, -4, (1 << 20) - 4, -(1 << 20)}) {
    const uint64_t Target = PC + Offset;
    const Case Cases[] = {
        // ldr x1, ldr w1, ldrsw x1 and ldr x30.
        {a64::ldrLiteral(1, PC, Target), DestKind::AddressRegister, 8},
        {a64::ldrLiteral(1, PC, Target, 4), DestKind::AddressRegister, 4},
        {a64::ldrswLiteral(1, PC, Target), DestKind::AddressRegister, 4},
        {a64::ldrLiteral(30, PC, Target), DestKind::AddressRegister, 8},
        // ldr xzr, ldr wzr and ldrsw xzr.
        {a64::ldrLiteral(31, PC, Target), DestKind::ZeroRegister, 8},
        {a64::ldrLiteral(31, PC, Target, 4), DestKind::ZeroRegister, 4},
        {a64::ldrswLiteral(31, PC, Target), DestKind::ZeroRegister, 4},
        // prfm: the number in the position of the register is an operation.
        {a64::prfmLiteral(PC, Target), DestKind::None, 0},
        {a64::prfmLiteral(PC, Target) | 31, DestKind::None, 0},
        // ldr s0, ldr d31 and ldr q2.
        {a64::ldrLiteralVector(0, PC, Target, 4), DestKind::DataRegister, 4},
        {a64::ldrLiteralVector(31, PC, Target, 8), DestKind::DataRegister, 8},
        {a64::ldrLiteralVector(2, PC, Target, 16), DestKind::DataRegister, 16},
        // No instruction: the size after that of ldr q2.
        {0xdc000000u | a64::literalField(PC, Target), DestKind::Undefined, 32},
    };
    for (const Case &C : Cases) {
      EXPECT_EQ(kind(C.Word), InstKind::PCRelativeLoad) << C.Word;
      const auto Load = Handler.matchPCRelativeLoad(C.Word, PC);
      ASSERT_TRUE(Load) << C.Word;
      EXPECT_EQ(Load->Dest, C.Dest) << C.Word;
      EXPECT_EQ(Load->Address, Target) << C.Word;
      EXPECT_EQ(Load->Size, C.Size) << C.Word;
    }
  }
  // The address space is a ring.
  EXPECT_EQ(Handler.matchPCRelativeLoad(a64::ldrLiteral(0, 4, 0), 0)->Address,
            0xfffffffffffffffcULL);
  EXPECT_EQ(Handler.getPCRelativeLoadRange(), 1u << 20);

  // Loads through a register, among them the ones that differ from a
  // PC-relative load in one bit; adr, add, b and nop.
  for (uint32_t Word :
       {a64::ldr(0, 1), a64::ldur(0, 1, 8), a64::ldrPostIndex(0, 1, 8),
        a64::ldrIndexed(0, 1, 2), a64::ldp(0, 2, 1), a64::ld1(0, 1),
        a64::ldrLiteral(0, PC, PC + 8) | 0x20000000,
        a64::ldrLiteral(0, PC, PC + 8) | 0x01000000,
        a64::ldrLiteral(0, PC, PC + 8) ^ 0x10000000,
        a64::ldrLiteral(0, PC, PC + 8) ^ 0x08000000,
        a64::ldrLiteral(0, PC, PC + 8) | 0x02000000, a64::adr(0, PC, PC + 8),
        a64::addImm(0, 0, 1), b(8), Nop}) {
    EXPECT_NE(kind(Word), InstKind::PCRelativeLoad) << Word;
    EXPECT_FALSE(Handler.matchPCRelativeLoad(Word, PC)) << Word;
  }
}

TEST(AArch64RawCodeHandlerTest, HasRegisterOffset) {
  const RawCodeHandler &Handler = handler();
  // ldr x0, [x1, x2, lsl #3]; ldrb w0, [x1, x2]; str x0, [x1, x2];
  // ldr d0, [x1, x2]; prfm pldl1keep, [x1, x2]
  for (uint32_t Word : {a64::ldrIndexed(0, 1, 2), a64::ldrbIndexed(0, 1, 2),
                        0xf8226820u, 0xfc626820u, 0xf8a26820u})
    EXPECT_TRUE(Handler.hasRegisterOffset(Word)) << Word;
  // Loads with a number as the offset, among them one whose number has
  // the bits that a load with a register as the offset has in that position
  // (ldr x0, [x1, #16400]), of a pair, and PC-relative;
  // ldtrb w0, [x1]; ldaddal x2, x0, [x1]; ldraa x0, [x1]; add x0, x1, x2
  for (uint32_t Word :
       {a64::ldr(0, 1, 8), a64::ldr(0, 1, 16400), a64::ldrb(0, 1, 2),
        a64::ldur(0, 1, 8), a64::ldrPostIndex(0, 1, 8), 0xf8408c20u,
        a64::ldp(0, 2, 1), a64::ldrLiteral(0, 0, 8), 0x38400820u, 0xf8e20020u,
        0xf8200420u, a64::addReg(0, 1, 2)})
    EXPECT_FALSE(Handler.hasRegisterOffset(Word)) << Word;
}

/// The first byte, the number of bytes and the table of a load.
using Load = std::tuple<uint64_t, uint64_t, std::optional<uint64_t>>;
using Loads = std::vector<Load>;

/// The loads that the handler finds in the instructions \p Words at
/// \p Address.
Loads findLoads(std::initializer_list<uint32_t> Words, uint64_t Address) {
  SmallVector<RawCodeHandler::LoadedBytes, 4> Found;
  handler().findLoads(bytes(Words), Address, Found);
  Loads Result;
  for (const RawCodeHandler::LoadedBytes &L : Found)
    Result.emplace_back(L.Address, L.Size, L.Table);
  return Result;
}

/// A load of \p Size bytes at \p Address that is not an access to a table.
Load load(uint64_t Address, uint64_t Size) {
  return Load(Address, Size, std::nullopt);
}

/// The code of the tests of findLoads() and the address that it forms.
constexpr uint64_t Code = 0x100004000ULL;
constexpr uint64_t Data = 0x100008010ULL;
constexpr uint64_t DataPage = 0x100008000ULL;

TEST(AArch64RawCodeHandlerTest, FindPCRelativeLoads) {
  EXPECT_EQ(findLoads({a64::ldrLiteral(0, Code, Data)}, Code),
            Loads{load(Data, 8)});
  // The second instruction has its own address.
  EXPECT_EQ(findLoads({Nop, a64::ldrLiteral(0, Code + 4, Data, 4),
                       a64::ldrswLiteral(1, Code + 8, Data + 4),
                       a64::ldrLiteralVector(2, Code + 12, Data + 16, 16),
                       a64::ldrLiteral(31, Code + 16, Data + 32)},
                      Code),
            (Loads{load(Data, 4), load(Data + 4, 4), load(Data + 16, 16),
                   load(Data + 32, 8)}));
  // A prefetch is not a load. A word of the group that is not an instruction
  // counts with the size that its bits stand for.
  EXPECT_EQ(findLoads({a64::prfmLiteral(Code, Data)}, Code), Loads{});
  EXPECT_EQ(findLoads({0xdc000000u | a64::literalField(Code, Data)}, Code),
            Loads{load(Data, 32)});
  // Bytes that are not a whole instruction are not read.
  std::vector<uint8_t> Bytes = bytes({Nop, a64::ldrLiteral(0, Code + 4, Data)});
  SmallVector<RawCodeHandler::LoadedBytes, 4> Found;
  handler().findLoads(ArrayRef<uint8_t>(Bytes).drop_back(1), Code, Found);
  EXPECT_TRUE(Found.empty());
  // The loads are added to the ones that the caller has.
  handler().findLoads(Bytes, Code, Found);
  handler().findLoads(Bytes, Code, Found);
  EXPECT_EQ(Found.size(), 2u);
}

TEST(AArch64RawCodeHandlerTest, FindLoadsThroughRegister) {
  // adrp x1, Data@PAGE and loads with the rest of the address: ldr x0,
  // ldrb w0, ldrh w0, ldrsw x0, ldrsb w0, ldr b0, ldr d0 and ldr q0.
  const uint32_t Adrp = a64::adrp(1, Code, Data);
  EXPECT_EQ(findLoads({Adrp, a64::ldr(0, 1, 0x18), a64::ldrb(0, 1, 3),
                       0x79400020, 0xb9800020},
                      Code),
            (Loads{load(DataPage + 0x18, 8), load(DataPage + 3, 1),
                   load(DataPage, 2), load(DataPage, 4)}));
  EXPECT_EQ(
      findLoads({Adrp, 0x39c00020, 0x3d400020, 0xfd400020, 0x3dc00020}, Code),
      (Loads{load(DataPage, 1), load(DataPage, 1), load(DataPage, 8),
             load(DataPage, 16)}));
  // adr x1, Data; ldr x2, [x1]
  const uint32_t Adr = a64::adr(1, Code, Data);
  EXPECT_EQ(findLoads({Adr, a64::ldr(2, 1)}, Code), Loads{load(Data, 8)});
  // str x0, [x1]; str q0, [x1]; prfm pldl1keep, [x1]
  EXPECT_EQ(findLoads({Adr, a64::str(0, 1), 0x3d800020, 0xf9800020}, Code),
            Loads{});
  // A register other than the one with the address, and the stack pointer.
  EXPECT_EQ(findLoads({Adr, a64::ldr(0, 2), a64::ldr(0, 31, 8)}, Code),
            Loads{});
  EXPECT_EQ(findLoads({a64::adr(31, Code, Data), a64::ldr(0, 31)}, Code),
            Loads{});
  // No address is known where the code starts.
  EXPECT_EQ(findLoads({a64::ldr(0, 1)}, Code), Loads{});
  // The address 2^64 - 1 stands for an address that is not known: adr x1
  // to the last 8 bytes of the address space; ldrb w0, [x1, #6] and
  // ldrb w0, [x1, #7]
  const uint32_t AdrOfEnd = a64::adr(1, 0x1000, 0xfffffffffffffff8ULL);
  EXPECT_EQ(findLoads({AdrOfEnd, a64::ldrb(0, 1, 6)}, 0x1000),
            Loads{load(0xfffffffffffffffeULL, 1)});
  EXPECT_EQ(findLoads({AdrOfEnd, a64::ldrb(0, 1, 7)}, 0x1000), Loads{});
}

TEST(AArch64RawCodeHandlerTest, FindLoadsAfterAdd) {
  const uint32_t Adrp = a64::adrp(1, Code, Data);
  // add x1, x1, #0x10; ldr x0, [x1, #8]
  EXPECT_EQ(findLoads({Adrp, a64::addImm(1, 1, 0x10), a64::ldr(0, 1, 8)}, Code),
            Loads{load(DataPage + 0x18, 8)});
  // add x2, x1, #0x10: both registers have an address then.
  EXPECT_EQ(
      findLoads({Adrp, a64::addImm(2, 1, 0x10), a64::ldr(0, 2), a64::ldr(0, 1)},
                Code),
      (Loads{load(DataPage + 0x10, 8), load(DataPage, 8)}));
  // add x1, x1, #2, lsl #12
  EXPECT_EQ(findLoads({Adrp, a64::addImm(1, 1, 2) | 0x00400000, a64::ldr(0, 1)},
                      Code),
            Loads{load(DataPage + 0x2000, 8)});
  // An add to a register without a known address, of 32 bits (add w1, w1,
  // #16), and a subtraction (sub x1, x1, #16) leave what is known.
  EXPECT_EQ(findLoads({a64::addImm(1, 3, 8), a64::ldr(0, 1)}, Code), Loads{});
  EXPECT_EQ(findLoads({Adrp, 0x11004021, 0xd1004021, a64::ldr(0, 1)}, Code),
            Loads{load(DataPage, 8)});
  // add sp, x1, #0 and add x2, sp, #0: the stack pointer has no address
  // that is followed.
  EXPECT_EQ(findLoads({Adrp, a64::addImm(31, 1, 0), a64::addImm(2, 31, 0),
                       a64::ldr(0, 31), a64::ldr(0, 2)},
                      Code),
            Loads{});
}

TEST(AArch64RawCodeHandlerTest, FindLoadsWithinFourInstructions) {
  const uint32_t Adr = a64::adr(1, Code, Data);
  EXPECT_EQ(findLoads({Adr, Nop, Nop, Nop, a64::ldr(0, 1)}, Code),
            Loads{load(Data, 8)});
  EXPECT_EQ(findLoads({Adr, Nop, Nop, Nop, Nop, a64::ldr(0, 1)}, Code),
            Loads{});
  // An add counts from itself, if the address is still known at it.
  EXPECT_EQ(findLoads({Adr, Nop, Nop, Nop, a64::addImm(1, 1, 8), Nop, Nop, Nop,
                       a64::ldr(0, 1)},
                      Code),
            Loads{load(Data + 8, 8)});
  EXPECT_EQ(
      findLoads({Adr, Nop, Nop, Nop, Nop, a64::addImm(1, 1, 8), a64::ldr(0, 1)},
                Code),
      Loads{});
  // A load does not count.
  EXPECT_EQ(
      findLoads({Adr, Nop, a64::ldr(0, 1), Nop, Nop, a64::ldr(0, 1)}, Code),
      Loads{load(Data, 8)});
}

TEST(AArch64RawCodeHandlerTest, FindLoadsOfOtherForms) {
  const uint32_t Adr = a64::adr(1, Code, Data);
  // ldur x0, [x1, #-8]; ldr x0, [x1, #8]!; ldur q0, [x1, #16]
  EXPECT_EQ(findLoads({Adr, a64::ldur(0, 1, -8), 0xf8408c20, 0x3cc10020}, Code),
            (Loads{load(Data - 8, 8), load(Data + 8, 8), load(Data + 16, 16)}));
  // stur x0, [x1, #8]
  EXPECT_EQ(findLoads({Adr, 0xf8008020}, Code), Loads{});
  // ldp x0, x2, [x1, #16]; ldp w0, w2, [x1]; ldpsw x0, x2, [x1];
  // ldp q0, q2, [x1]
  EXPECT_EQ(findLoads({Adr, a64::ldp(0, 2, 1, 16), 0x29400820, 0x69400820,
                       0xad400820},
                      Code),
            (Loads{load(Data + 16, 16), load(Data, 8), load(Data, 8),
                   load(Data, 32)}));
  // stp x0, x2, [x1]
  EXPECT_EQ(findLoads({Adr, 0xa9000820}, Code), Loads{});
  // ldxr x0, [x1]; ldxr w0, [x1]; cas x0, x2, [x1]: twice the size of the
  // register.
  EXPECT_EQ(findLoads({Adr, a64::ldxr(0, 1), 0x885f7c20, 0xc8a07c22}, Code),
            (Loads{load(Data, 16), load(Data, 8), load(Data, 16)}));
  // ld1 {v0.16b}, [x1]: the size of the four registers that such an
  // instruction can load.
  EXPECT_EQ(findLoads({Adr, a64::ld1(0, 1)}, Code), Loads{load(Data, 64)});
}

TEST(AArch64RawCodeHandlerTest, FindLoadsOfTableElements) {
  const uint32_t Adr = a64::adr(1, Code, Data);
  // ldr x0, [x1, x2, lsl #3]; ldrb w0, [x1, x2]; ldaddal x2, x0, [x1]
  EXPECT_EQ(
      findLoads({Adr, a64::ldrIndexed(0, 1, 2), a64::ldrbIndexed(0, 1, 2),
                 0xf8e20020},
                Code),
      (Loads{Load(Data, 8, Data), Load(Data, 1, Data), Load(Data, 8, Data)}));
  // The register with the address is the first one: ldr x0, [x2, x1, lsl
  // #3]
  EXPECT_EQ(findLoads({Adr, a64::ldrIndexed(0, 2, 1)}, Code), Loads{});
  // ldr x0, [x1], #8; ldp x0, x2, [x1], #16; ld1 {v0.16b}, [x1], #16
  EXPECT_EQ(
      findLoads({Adr, a64::ldrPostIndex(0, 1, 8), 0xa8c10820, 0x4cdf7020},
                Code),
      (Loads{Load(Data, 8, Data), Load(Data, 16, Data), Load(Data, 64, Data)}));
  // The table is where the register points, also after an add.
  EXPECT_EQ(findLoads({a64::adrp(1, Code, Data), a64::addImm(1, 1, 0x10),
                       a64::ldrIndexed(0, 1, 2)},
                      Code),
            Loads{Load(Data, 8, Data)});
  // A store with a register as the offset is not distinguished from a load:
  // str x0, [x1, x2]
  EXPECT_EQ(findLoads({Adr, 0xf8226820}, Code), Loads{Load(Data, 8, Data)});
}

/// The loads that the handler finds in the instructions \p TargetCode at
/// \p TargetAddress as the code after the instructions \p BranchCode at
/// \p BranchCodeAddress.
Loads findLoadsAcrossBranch(std::initializer_list<uint32_t> BranchCode,
                            uint64_t BranchCodeAddress,
                            std::initializer_list<uint32_t> TargetCode,
                            uint64_t TargetAddress) {
  SmallVector<RawCodeHandler::LoadedBytes, 4> Found;
  handler().findLoadsAcrossBranch(bytes(BranchCode), BranchCodeAddress,
                                  bytes(TargetCode), TargetAddress, Found);
  Loads Result;
  for (const RawCodeHandler::LoadedBytes &L : Found)
    Result.emplace_back(L.Address, L.Size, L.Table);
  return Result;
}

/// The address of the code at the target of the branch in the tests of
/// findLoadsAcrossBranch().
constexpr uint64_t Target = 0x100006000ULL;

TEST(AArch64RawCodeHandlerTest, FindLoadsAcrossBranch) {
  const uint32_t Adr = a64::adr(1, Code, Data);
  // cbz x0, Target as the second instruction.
  const uint32_t Branch = a64::cbz(0, Code + 4, Target);
  const Loads One{load(Data, 8)};
  // The register has the address at the target of the branch.
  EXPECT_EQ(
      findLoadsAcrossBranch({Adr, Branch}, Code, {a64::ldr(0, 1)}, Target),
      One);
  // The loads before the branch are not among the loads.
  EXPECT_EQ(findLoadsAcrossBranch(
                {Adr, a64::ldr(0, 1, 8), a64::cbz(0, Code + 8, Target)}, Code,
                {a64::ldr(0, 1)}, Target),
            One);
  // The page before the branch, and the rest of the address after it.
  EXPECT_EQ(findLoadsAcrossBranch({a64::adrp(1, Code, Data), Branch}, Code,
                                  {a64::addImm(1, 1, 0x10), a64::ldr(0, 1)},
                                  Target),
            One);
  // An instruction after the branch that has a PC-relative address
  // is at the target.
  EXPECT_EQ(findLoadsAcrossBranch(
                {Adr, Branch}, Code,
                {a64::adr(2, Target, Target + 0x100), a64::ldr(0, 2),
                 a64::ldrLiteral(3, Target + 8, Target + 0x200)},
                Target),
            (Loads{load(Target + 0x100, 8), load(Target + 0x200, 8)}));
  // The branch is one of the four instructions after the one that sets the
  // register.
  EXPECT_EQ(findLoadsAcrossBranch({Adr, Branch}, Code,
                                  {Nop, Nop, a64::ldr(0, 1)}, Target),
            One);
  EXPECT_EQ(findLoadsAcrossBranch({Adr, Branch}, Code,
                                  {Nop, Nop, Nop, a64::ldr(0, 1)}, Target),
            Loads{});
  EXPECT_EQ(
      findLoadsAcrossBranch({Adr, Nop, Nop, a64::cbz(0, Code + 12, Target)},
                            Code, {a64::ldr(0, 1)}, Target),
      One);
  EXPECT_EQ(findLoadsAcrossBranch(
                {Adr, Nop, Nop, Nop, a64::cbz(0, Code + 16, Target)}, Code,
                {a64::ldr(0, 1)}, Target),
            Loads{});
  // No code before the branch, and none after it.
  EXPECT_EQ(findLoadsAcrossBranch({}, Code, {a64::ldr(0, 1)}, Target), Loads{});
  EXPECT_EQ(findLoadsAcrossBranch({Adr, Branch}, Code, {}, Target), Loads{});
}

TEST(AArch64RawCodeHandlerTest, FindLoadsAcrossBranchKeepsAddresses) {
  const uint32_t Adr = a64::adr(1, Code, Data);
  const uint32_t Branch = a64::cbz(0, Code + 4, Target);
  auto loadsAtTarget = [&](std::initializer_list<uint32_t> TargetCode) {
    return findLoadsAcrossBranch({Adr, Branch}, Code, TargetCode, Target);
  };
  const Loads One{load(Data, 8)};
  const uint32_t Load = a64::ldr(0, 1);
  // Nothing but its age ends the address of a register, as in findLoads().
  // An instruction that gives the register another value can be one that a
  // branch skips: cbz x3, <the load>; mov x1, x2
  EXPECT_EQ(
      loadsAtTarget({a64::cbz(3, Target, Target + 8), a64::mov(1, 2), Load}),
      One);
  // The value can be the address again, from a copy that the code before
  // the branch made: add x2, x1, #0 and mov x1, x2
  EXPECT_EQ(findLoadsAcrossBranch(
                {Adr, a64::addImm(2, 1, 0), a64::cbz(0, Code + 8, Target)},
                Code, {a64::mov(1, 2), Load}, Target),
            One);
  // A load into the register, a move of another register or of a number,
  // an addition of a number and another register: ldr x1, [x2];
  // ldp x1, x3, [x2]; mov x1, x2; mov x1, #1; add x1, x2, #8
  for (uint32_t Word : {a64::ldr(1, 2), a64::ldp(1, 3, 2), a64::mov(1, 2),
                        a64::movImm(1, 1), a64::addImm(1, 2, 8)})
    EXPECT_EQ(loadsAtTarget({Word, Load}), One) << Word;
  // The same before the branch.
  EXPECT_EQ(findLoadsAcrossBranch(
                {Adr, a64::ldr(1, 2), a64::cbz(0, Code + 8, Target)}, Code,
                {Load}, Target),
            One);
  // Another address in the register takes the place of the address, also
  // where a branch can skip the instruction that sets it: a register has
  // one address, and it is followed over one branch.
  EXPECT_EQ(loadsAtTarget({a64::adr(1, Target, Target + 0x100), Load}),
            Loads{load(Target + 0x100, 8)});
  EXPECT_EQ(loadsAtTarget({a64::cbz(3, Target, Target + 8),
                           a64::adr(1, Target + 4, Target + 0x100), Load}),
            Loads{load(Target + 0x100, 8)});
}

TEST(AArch64RawCodeHandlerTest, FindLoadsAcrossBranchInCompiledCode) {
  // Compiled code that has the address of a function in a register before
  // a branch and uses the register for something else after it: the
  // load after the branch is treated as a load of the code of the function,
  // which is skipped for it.
  //
  // Code of sqlite3 that stores the address of a function. After the
  // branch the register is loaded with something else:
  //   adrp x10, ...; add x10, x10, #0x784; strh w9, [sp, #0x34];
  //   stp x4, x10, [sp, #0x10]; adrp x9, ...; add x9, x9, #0x95c;
  //   str x9, [sp, #0x20]; cbz x21, ...
  //   ldur x9, [x25, #-0x58]; ldrb w9, [x9]; cmp w9, #0xb1; b.ne ...
  const std::initializer_list<uint32_t> Stores = {
      0xf000012a, 0x911e114a, 0x79006be9, 0xa9012be4,
      0xf0000129, 0x91257129, 0xf90013e9, 0xb4000135};
  EXPECT_EQ(
      findLoadsAcrossBranch(Stores, 0x1000775e4ULL,
                            {0xf85a8329, 0x39400129, 0x7102c53f, 0x54009aa1},
                            0x100077624ULL),
      Loads{load(0x10009e95cULL, 1)});
  // Code of clang that compares a pointer with the address of a function:
  //   stp x29, x30, [sp, #0x10]; add x29, sp, #0x10; adrp x8, ...;
  //   ldr x1, [x8, #0x758]; adrp x8, ...; add x8, x8, #0x630; cmp x1, x8;
  //   b.eq ...
  //   ldr x8, [x0, #0x18]; ldr x9, [x8]; ldr x9, [x9, #0x28]; mov x1, x0
  EXPECT_EQ(
      findLoadsAcrossBranch({0xa9017bfd, 0x910043fd, 0xb002d1c8, 0xf943ad01,
                             0x90000008, 0x9118c108, 0xeb08003f, 0x54000080},
                            0x10105376cULL,
                            {0xf9400c08, 0xf9400109, 0xf9401529, 0xaa0003e1},
                            0x101053798ULL),
      Loads{load(0x101053630ULL, 8)});
}

TEST(AArch64RawCodeHandlerTest, TrailingPadding) {
  // The number of bytes of padding, and of zeros at the end.
  using Padding = std::pair<uint64_t, uint64_t>;
  auto padding = [](ArrayRef<uint8_t> Code) {
    const RawCodeHandler::Padding P = handler().getTrailingPadding(Code);
    return Padding(P.Size, P.NumZeroBytes);
  };
  auto paddingOf = [&](std::initializer_list<uint32_t> Words) {
    return padding(bytes(Words));
  };
  EXPECT_EQ(paddingOf({Ret}), Padding(0, 0));
  EXPECT_EQ(paddingOf({}), Padding(0, 0));
  // Zeros.
  EXPECT_EQ(paddingOf({Ret, 0}), Padding(4, 4));
  EXPECT_EQ(paddingOf({Ret, 0, 0, 0}), Padding(12, 12));
  // nop.
  EXPECT_EQ(paddingOf({Ret, Nop}), Padding(4, 0));
  EXPECT_EQ(paddingOf({Ret, Nop, Nop}), Padding(8, 0));
  // Both: only the zeros that are the last bytes count as zeros.
  EXPECT_EQ(paddingOf({Ret, Nop, 0, 0}), Padding(12, 8));
  EXPECT_EQ(paddingOf({Ret, 0, Nop, 0}), Padding(12, 4));
  EXPECT_EQ(paddingOf({Ret, 0, Nop}), Padding(8, 0));
  // Code that is padding from its start.
  EXPECT_EQ(paddingOf({0, Nop, 0}), Padding(12, 4));
  EXPECT_EQ(paddingOf({Nop}), Padding(4, 0));
  EXPECT_EQ(paddingOf({0}), Padding(4, 4));
  // Padding before code is code.
  EXPECT_EQ(paddingOf({0, Nop, Ret}), Padding(0, 0));
  // udf #1, a word with zeros in its low half, bti c and yield, which are
  // in the space of the hints like nop, and brk #1.
  for (uint32_t Word :
       {0x00000001u, 0x00010000u, 0xd503245fu, 0xd503203fu, Brk1}) {
    EXPECT_EQ(paddingOf({Ret, Word, 0, Nop}), Padding(8, 0)) << Word;
    EXPECT_EQ(paddingOf({Ret, Word, 0}), Padding(4, 4)) << Word;
  }
  // The words are the ones that end where the code ends: with a byte before
  // them, and with bytes of zeros that are not a whole word.
  std::vector<uint8_t> Bytes = bytes({Ret, Nop, 0});
  Bytes.insert(Bytes.begin(), 0xff);
  EXPECT_EQ(padding(Bytes), Padding(8, 4));
  EXPECT_EQ(padding(ArrayRef<uint8_t>(Bytes).drop_back(1)), Padding(0, 0));
  const uint8_t Zeros[7] = {};
  EXPECT_EQ(padding(Zeros), Padding(4, 4));
  EXPECT_EQ(padding(ArrayRef<uint8_t>(Zeros, 3)), Padding(0, 0));
}

TEST(AArch64RawCodeHandlerTest, EncodeBranch) {
  const RawCodeHandler &Handler = handler();
  // b backward by one instruction and forward by the longest distance.
  EXPECT_EQ(Handler.encodeBranch(0x1000, 0xffc), 0x17ffffffu);
  EXPECT_EQ(Handler.encodeBranch(0x1000, 0x1000 + 0x7fffffc), 0x15ffffffu);
  // The longest distance backward, and a branch to itself.
  EXPECT_EQ(Handler.encodeBranch(0x8001000, 0x1000), 0x16000000u);
  EXPECT_EQ(Handler.encodeBranch(0x1000, 0x1000), 0x14000000u);
  EXPECT_EQ(Handler.getBranchRange().Backward, 0x8000000u);
  EXPECT_EQ(Handler.getBranchRange().Forward, 0x7fffffcu);

  // One instruction more in either direction.
  EXPECT_FALSE(Handler.encodeBranch(0x1000, 0x1000 + 0x8000000));
  EXPECT_FALSE(Handler.encodeBranch(0x8001004, 0x1000));
  // Addresses that are not multiples of 4.
  EXPECT_FALSE(Handler.encodeBranch(0x1002, 0x2000));
  EXPECT_FALSE(Handler.encodeBranch(0x1000, 0x2002));
  // The address space is not a ring for a branch.
  EXPECT_FALSE(Handler.encodeBranch(0xfffffffffffffffcULL, 0));
  EXPECT_FALSE(Handler.encodeBranch(0, 0xfffffffffffffffcULL));
  EXPECT_EQ(Handler.encodeBranch(0xfffffffffffffffcULL, 0xfffffffffffffff0ULL),
            0x17fffffdu);

  // The handler reads the branches that it writes.
  for (uint64_t From : {0x1000ULL, 0x100003ff8ULL, 0xfffffffff0000000ULL})
    for (int64_t Offset : {4, -4, 0x7fffffc, -0x8000000, 0x123458}) {
      const uint64_t To = From + Offset;
      const std::optional<uint32_t> Branch = Handler.encodeBranch(From, To);
      const bool IsAddress = Offset < 0 ? To < From : To > From;
      ASSERT_EQ(Branch.has_value(), IsAddress) << From << ' ' << Offset;
      if (!Branch)
        continue;
      EXPECT_EQ(kind(*Branch), InstKind::Branch) << From << ' ' << Offset;
      EXPECT_EQ(directBranchTarget(*Branch, From), To) << From << ' ' << Offset;
    }
}

TEST(AArch64RawCodeHandlerTest, RedirectLayout) {
  const RawCodeHandler::RedirectLayout &Layout = handler().getRedirectLayout();
  EXPECT_EQ(Layout.IslandSize, 16u);
  EXPECT_EQ(Layout.LandingSize, 8u);
  EXPECT_EQ(Layout.StackAdjustment, 144u);
  EXPECT_EQ(Layout.LandingBranchOffset, 4u);
  EXPECT_EQ(Layout.PageSize, 4096u);
  EXPECT_EQ(Layout.IslandPageOffset, 4u);
  EXPECT_EQ(Layout.PagesBackward, 1u << 20);
  EXPECT_EQ(Layout.PagesForward, (1u << 20) - 1);
}

TEST(AArch64RawCodeHandlerTest, EncodeIsland) {
  const RawCodeHandler &Handler = handler();
  const RawCodeHandler::RedirectLayout &Layout = Handler.getRedirectLayout();
  // The words that an assembler produces for the instructions.
  const auto Island = Handler.encodeIsland(0x100003ff0, 0x10a004abc);
  ASSERT_TRUE(Island);
  ASSERT_EQ(4 * Island->size(), Layout.IslandSize);
  // stp x16, x17, [sp, #-144]!
  EXPECT_EQ((*Island)[0], 0xa9b747f0u);
  // adrp x16, 0x10a004000 from 0x100003ff4: 0xa001 pages.
  EXPECT_EQ((*Island)[1], 0x90000010u | (1u << 29) | (0x2800u << 5));
  // add x16, x16, #0xabc
  EXPECT_EQ((*Island)[2], 0x91000210u | (0xabcu << 10));
  // br x16
  EXPECT_EQ((*Island)[3], 0xd61f0200u);

  // The handler reads the address that the last three instructions form.
  auto continuesAt = [&](uint64_t At, uint64_t Landing) {
    const auto Code = Handler.encodeIsland(At, Landing);
    if (!Code)
      return false;
    EXPECT_EQ(Handler.matchThunk(bytes({(*Code)[1], (*Code)[2], (*Code)[3]}),
                                 At + Layout.IslandPageOffset),
              Landing);
    return true;
  };
  EXPECT_TRUE(continuesAt(0x100003ff0, 0x10a004abc));
  // A landing on a lower page: the preceding page, and one far away.
  EXPECT_TRUE(continuesAt(0x100003ff0, 0x100002abc));
  EXPECT_TRUE(continuesAt(0x100003ff0, 0xf0000abc));
  // The pages count from the page of the second instruction: 2^20 - 1
  // pages forward and 2^20 pages backward.
  for (uint64_t At : {0x100003ff0ULL, 0x100003ffcULL, 0x100004000ULL}) {
    const uint64_t Page = (At + 4) & ~0xfffULL;
    EXPECT_TRUE(continuesAt(At, Page + 0xfffffffcULL)) << At;
    EXPECT_FALSE(continuesAt(At, Page + 0x100000000ULL)) << At;
    EXPECT_TRUE(continuesAt(At, Page - 0x100000000ULL)) << At;
    EXPECT_FALSE(continuesAt(At, Page - 0x100000004ULL)) << At;
  }
  // Addresses that are not multiples of 4, and a branch island or a landing
  // that does not end in the address space.
  EXPECT_FALSE(continuesAt(0x100003ff2, 0x10a004abc));
  EXPECT_FALSE(continuesAt(0x100003ff0, 0x10a004abe));
  EXPECT_TRUE(continuesAt(0xfffffffffffffff0ULL, 0xfffffffffffffff8ULL));
  EXPECT_FALSE(continuesAt(0xfffffffffffffff4ULL, 0xfffffffffffffff0ULL));
  EXPECT_FALSE(continuesAt(0xfffffffffffffff0ULL, 0xfffffffffffffffcULL));
}

TEST(AArch64RawCodeHandlerTest, EncodeLanding) {
  const RawCodeHandler &Handler = handler();
  const RawCodeHandler::RedirectLayout &Layout = Handler.getRedirectLayout();
  const auto Landing = Handler.encodeLanding(0x200000000, 0x200000100);
  ASSERT_TRUE(Landing);
  ASSERT_EQ(4 * Landing->size(), Layout.LandingSize);
  // ldp x16, x17, [sp], #144
  EXPECT_EQ((*Landing)[0], 0xa8c947f0u);
  // b from 0x200000004 to 0x200000100
  EXPECT_EQ((*Landing)[1], 0x14000000u | ((0x100 - 4) / 4));

  // The branch is the instruction at LandingBranchOffset, and its range is
  // the range of a branch from there.
  const uint64_t At = 0x300000000;
  const uint64_t Branch = At + Layout.LandingBranchOffset;
  for (int64_t Offset :
       {4, 0, -4, 0x7fffffc, -0x8000000, 0x8000000, -0x8000004, 2}) {
    const uint64_t Copy = Branch + Offset;
    const auto Code = Handler.encodeLanding(At, Copy);
    const std::optional<uint32_t> Expected = Handler.encodeBranch(Branch, Copy);
    ASSERT_EQ(Code.has_value(), Expected.has_value()) << Offset;
    if (Code)
      EXPECT_EQ((*Code)[Layout.LandingBranchOffset / 4], *Expected) << Offset;
  }
  // A landing that is not at a multiple of 4 or does not end in the
  // address space.
  EXPECT_FALSE(Handler.encodeLanding(0x1002, 0x2000));
  EXPECT_TRUE(
      Handler.encodeLanding(0xfffffffffffffff8ULL, 0xfffffffffffffff0ULL));
  EXPECT_FALSE(
      Handler.encodeLanding(0xfffffffffffffffcULL, 0xfffffffffffffff0ULL));
  // Its branch would be at the address 0, in the range of the new code.
  EXPECT_FALSE(Handler.encodeLanding(0xfffffffffffffffcULL, 0x100));
}

#endif // AARCH64_AVAILABLE

} // namespace
