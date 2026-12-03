//===- bolt/unittests/Core/AArch64InstrumentationCode.cpp -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of the code that instrumentation inserts into AArch64 functions, for
// both procedure call standards and with and without the LSE atomic
// instructions.
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "../AArch64TestImage.h"
#include "MCTargetDesc/AArch64MCTargetDesc.h"
#include "bolt/Core/BinaryBasicBlock.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/MC/MCInstBuilder.h"
#include "gtest/gtest.h"
#include <map>
#include <optional>
#include <tuple>

using namespace llvm;
using namespace llvm::bolt;

namespace {

/// The registers and the stack of code that runs in a straight line. A
/// register or a slot of the stack holds the value that a register had when
/// the code started, or a value that is not known.
class StackModel {
public:
  using Value = std::optional<MCPhysReg>;

  /// \p RedZoneSize is the number of bytes below the stack pointer that hold
  /// data of the function when the code starts.
  StackModel(const BinaryContext &BC, int64_t RedZoneSize)
      : BC(BC), RedZoneSize(RedZoneSize) {}

  /// Run \p Insts without taking a branch. \p Callee runs at each call.
  void run(const InstructionListType &Insts, function_ref<void()> Callee) {
    for (const MCInst &Inst : Insts) {
      switch (Inst.getOpcode()) {
      case AArch64::STPXpre:
        expectStackPointer(Inst, 3);
        moveStackPointer(8 * Inst.getOperand(4).getImm());
        store(SP, Inst.getOperand(1).getReg());
        store(SP + 8, Inst.getOperand(2).getReg());
        continue;
      case AArch64::LDPXpost:
        expectStackPointer(Inst, 3);
        load(Inst.getOperand(1).getReg(), SP);
        load(Inst.getOperand(2).getReg(), SP + 8);
        moveStackPointer(8 * Inst.getOperand(4).getImm());
        continue;
      case AArch64::STRXpre:
        expectStackPointer(Inst, 2);
        moveStackPointer(Inst.getOperand(3).getImm());
        store(SP, Inst.getOperand(1).getReg());
        continue;
      case AArch64::LDRXpost:
        expectStackPointer(Inst, 2);
        load(Inst.getOperand(1).getReg(), SP);
        moveStackPointer(Inst.getOperand(3).getImm());
        continue;
      default:
        break;
      }

      for (const MCOperand &Operand : Inst)
        EXPECT_FALSE(Operand.isReg() && Operand.getReg() == AArch64::SP)
            << "unexpected use of the stack pointer";

      if (BC.MIB->isCall(Inst)) {
        // What the callee writes has to be below the red zone as well.
        EXPECT_LE(SP, -RedZoneSize);
        EXPECT_EQ(SP % 16, 0);
        Regs[AArch64::LR] = std::nullopt;
        Callee();
        continue;
      }
      if (BC.MIB->isBranch(Inst) || BC.MIB->isReturn(Inst))
        continue;

      BitVector Clobbered(BC.MRI->getNumRegs());
      BC.MIB->getClobberedRegs(Inst, Clobbered);
      for (unsigned Reg : Clobbered.set_bits())
        Regs[Reg] = std::nullopt;
      ChangedFlags |= Clobbered[AArch64::NZCV];
    }
  }

  /// The value of \p Reg.
  Value get(MCPhysReg Reg) const {
    auto It = Regs.find(Reg);
    return It == Regs.end() ? Value(Reg) : It->second;
  }

  /// The value that the code stored at the stack pointer.
  Value top() const {
    auto It = Stack.find(SP);
    return It == Stack.end() ? std::nullopt : It->second;
  }

  /// Expect that the stack pointer and the general purpose registers have
  /// the values that they had when the code started.
  void expectRestored() const {
    EXPECT_EQ(SP, 0);
    for (MCPhysReg Reg : BC.MRI->getRegClass(AArch64::GPR64commonRegClassID))
      EXPECT_EQ(get(Reg), Value(Reg)) << BC.MRI->getName(Reg);
  }

  /// The stack pointer, relative to its value when the code started.
  int64_t SP{0};

  /// True if an instruction changed the condition flags.
  bool ChangedFlags{false};

private:
  void expectStackPointer(const MCInst &Inst, unsigned BaseOperand) {
    EXPECT_EQ(Inst.getOperand(0).getReg(), AArch64::SP);
    EXPECT_EQ(Inst.getOperand(BaseOperand).getReg(), AArch64::SP);
  }

  /// Move the stack pointer by \p Delta bytes. What is below it is lost.
  void moveStackPointer(int64_t Delta) {
    SP += Delta;
    Stack.erase(Stack.begin(), Stack.lower_bound(SP));
  }

  void store(int64_t Offset, MCPhysReg Reg) {
    EXPECT_GE(Offset, SP);
    EXPECT_LE(Offset + 8, -RedZoneSize) << "store to the red zone or above";
    Stack[Offset] = get(Reg);
  }

  void load(MCPhysReg Reg, int64_t Offset) {
    auto It = Stack.find(Offset);
    EXPECT_TRUE(It != Stack.end())
        << "load of a slot that the code did not store";
    Regs[Reg] = It == Stack.end() ? std::nullopt : It->second;
  }

  const BinaryContext &BC;
  const int64_t RedZoneSize;
  /// The registers that no longer have the value of the start.
  std::map<unsigned, Value> Regs;
  /// The slots that the code stored, by their offset from the stack pointer
  /// of the start.
  std::map<int64_t, Value> Stack;
};

std::vector<unsigned> opcodesOf(const InstructionListType &Insts) {
  std::vector<unsigned> Opcodes;
  for (const MCInst &Inst : Insts)
    Opcodes.push_back(Inst.getOpcode());
  return Opcodes;
}

/// A BinaryContext for a Linux ELF image whose MCPlusBuilder was created for
/// the procedure call standard that the test names. Neither the format of the
/// input nor the triple selects the standard.
class AArch64InstrumentationCode
    : public testing::TestWithParam<std::tuple<AArch64PCS, bool>> {
protected:
  void SetUp() override {
    std::tie(PCS, NoLSE) = GetParam();
    SavedNoLSEAtomics = opts::NoLSEAtomics;
    opts::NoLSEAtomics = NoLSE;

    Image.addSection(".text", 0x1000).emit(a64::ret());
    ASSERT_TRUE(Image.create());
    BinaryContext &BC = Image.getBC();
    ASSERT_TRUE(BC.isELF());
    ASSERT_TRUE(BC.TheTriple->isOSLinux());
    BC.initializeTarget(std::unique_ptr<MCPlusBuilder>(
        createMCPlusBuilder(Triple::aarch64, BC.MIA.get(), BC.MII.get(),
                            BC.MRI.get(), BC.STI.get(), PCS)));
  }

  void TearDown() override { opts::NoLSEAtomics = SavedNoLSEAtomics; }

  bool isDarwin() const { return PCS == AArch64PCS::Darwin; }

  /// The number of bytes below the stack pointer that the code of a function
  /// may use.
  int64_t redZoneSize() const { return isDarwin() ? 128 : 0; }

  /// The number of bytes by which the first push of inserted code moves the
  /// stack pointer: a pair of registers below the red zone.
  int64_t firstPushSize() const { return redZoneSize() + 16; }

  /// Expect that \p Insts starts with a push of a pair of registers that
  /// moves the stack pointer by \p Size bytes and that \p Pop undoes it.
  void expectFrame(const InstructionListType &Insts, const MCInst &Pop,
                   int64_t Size) {
    ASSERT_FALSE(Insts.empty());
    ASSERT_EQ(Insts.front().getOpcode(), AArch64::STPXpre);
    EXPECT_EQ(8 * Insts.front().getOperand(4).getImm(), -Size);
    ASSERT_EQ(Pop.getOpcode(), AArch64::LDPXpost);
    EXPECT_EQ(8 * Pop.getOperand(4).getImm(), Size);
  }

  /// The instructions of the helper function of the counter increment, or
  /// nothing if there is no such function.
  InstructionListType getCounterIncrementHelper() {
    InstructionListType Insts;
    for (BinaryFunction *Function : Image.getBC().getInjectedBinaryFunctions())
      for (const BinaryBasicBlock &BB : *Function)
        Insts.insert(Insts.end(), BB.begin(), BB.end());
    return Insts;
  }

  /// Check the code that increments a counter in the middle of a function.
  void checkCounterIncrement() {
    BinaryContext &BC = Image.getBC();
    const InstructionListType Helper = getCounterIncrementHelper();
    EXPECT_EQ(Helper.empty(), !NoLSE);

    const InstructionListType Insts = BC.MIB->createInstrIncMemory(
        BC.Ctx->getOrCreateSymbol("counter"), BC.Ctx.get(), /*IsLeaf=*/true,
        /*CodePointerSize=*/8);
    EXPECT_EQ(Insts.size(), NoLSE ? 8u : 6u);
    expectFrame(Insts, Insts.back(), firstPushSize());

    unsigned NumCalls = 0;
    StackModel Model(BC, redZoneSize());
    Model.run(Insts, [&]() {
      ++NumCalls;
      // The helper does not call another function.
      Model.run(Helper, []() { ADD_FAILURE() << "unexpected call"; });
    });
    EXPECT_EQ(NumCalls, NoLSE ? 1u : 0u);
    Model.expectRestored();
    EXPECT_FALSE(Model.ChangedFlags);

    // With LSE one instruction of the inserted code updates the counter.
    // Without, the helper function does so in a loop.
    EXPECT_EQ(count(opcodesOf(Insts), AArch64::LDADDX), NoLSE ? 0 : 1);
    EXPECT_EQ(count(opcodesOf(Helper), AArch64::LDAXRX), NoLSE ? 1 : 0);
    EXPECT_EQ(count(opcodesOf(Helper), AArch64::STLXRX), NoLSE ? 1 : 0);

    // The update adds one to the counter whose address the inserted code
    // computes first.
    const auto Address = find_if(Insts, [](const MCInst &Inst) {
      return Inst.getOpcode() == AArch64::ADRP;
    });
    ASSERT_NE(Address, Insts.end());
    expectAddsOne(NoLSE ? Helper : Insts, Address->getOperand(0).getReg());
  }

  /// Expect that \p Insts adds one to the memory that \p Address points to:
  /// with LSE an atomic add of a register that was set to one, without LSE
  /// an add of one between an exclusive load and the store of its result.
  void expectAddsOne(const InstructionListType &Insts, MCRegister Address) {
    if (NoLSE) {
      ASSERT_GE(Insts.size(), 3u);
      const MCInst &Load = Insts[0], &Add = Insts[1], &Store = Insts[2];
      ASSERT_EQ(Load.getOpcode(), AArch64::LDAXRX);
      ASSERT_EQ(Add.getOpcode(), AArch64::ADDXri);
      ASSERT_EQ(Store.getOpcode(), AArch64::STLXRX);
      const MCRegister Value = Load.getOperand(0).getReg();
      EXPECT_EQ(Load.getOperand(1).getReg(), Address);
      EXPECT_EQ(Add.getOperand(0).getReg(), Value);
      EXPECT_EQ(Add.getOperand(1).getReg(), Value);
      EXPECT_EQ(Add.getOperand(2).getImm(), 1);
      EXPECT_EQ(Add.getOperand(3).getImm(), 0);
      EXPECT_EQ(Store.getOperand(1).getReg(), Value);
      EXPECT_EQ(Store.getOperand(2).getReg(), Address);
      return;
    }
    const auto Add = find_if(Insts, [](const MCInst &Inst) {
      return Inst.getOpcode() == AArch64::LDADDX;
    });
    ASSERT_NE(Add, Insts.end());
    ASSERT_NE(Add, Insts.begin());
    // The register that is added was set to one by the instruction before.
    const MCInst &Move = Add[-1];
    ASSERT_EQ(Move.getOpcode(), AArch64::MOVZXi);
    EXPECT_EQ(Move.getOperand(0).getReg(), Add->getOperand(1).getReg());
    EXPECT_EQ(Move.getOperand(1).getImm(), 1);
    EXPECT_EQ(Move.getOperand(2).getImm(), 0);
    EXPECT_EQ(Add->getOperand(2).getReg(), Address);
  }

  /// Check the code that replaces an indirect call, together with the function
  /// that it calls before the call.
  void checkIndirectCall(bool RewriterHooks) {
    BinaryContext &BC = Image.getBC();
    MCContext *Ctx = BC.Ctx.get();

    // The function that the inserted code calls. It calls a function of the
    // runtime library, which preserves the registers, if the library has set
    // its address.
    const InstructionListType Entry =
        BC.MIB->createInstrumentedIndCallHandlerEntryBB(
            Ctx->getOrCreateSymbol("trampoline"),
            Ctx->getOrCreateSymbol("exit"), Ctx, RewriterHooks);
    const InstructionListType Exit =
        BC.MIB->createInstrumentedIndCallHandlerExitBB();
    // Concurrent publication needs an acquire and a flag-preserving null
    // test. These belong to the entry hook, independently of the red zone.
    EXPECT_EQ(count(opcodesOf(Entry), AArch64::LDARX), RewriterHooks ? 1 : 0);
    EXPECT_EQ(count(opcodesOf(Entry), AArch64::CBZX), RewriterHooks ? 1 : 0);
    EXPECT_EQ(opcodesOf(Exit), std::vector<unsigned>({AArch64::RET}));

    // The first register is also the register that the inserted code would
    // use for the number of the call site otherwise.
    for (MCPhysReg Target : {AArch64::X0, AArch64::X8, AArch64::X16}) {
      SCOPED_TRACE(BC.MRI->getName(Target));
      const MCInst Call = MCInstBuilder(AArch64::BLR).addReg(Target);
      InstructionListType Insts = BC.MIB->createInstrumentedIndirectCall(
          MCInst(Call), Ctx->getOrCreateSymbol("handler"),
          /*CallSiteID=*/0x12345, Ctx, RewriterHooks);
      ASSERT_GE(Insts.size(), 3u);

      // The call itself comes last, with the registers and the stack as they
      // were.
      EXPECT_EQ(Insts.back().getOpcode(), AArch64::BLR);
      EXPECT_EQ(Insts.back().getOperand(0).getReg(), Target);
      Insts.pop_back();
      expectFrame(Insts, Insts.back(), firstPushSize());

      unsigned NumCalls = 0;
      StackModel Model(BC, redZoneSize());
      Model.run(Insts, [&]() {
        ++NumCalls;
        // The handler finds the target of the call on the stack.
        EXPECT_EQ(Model.top(), StackModel::Value(Target));
        Model.run(Entry, []() {});
        Model.run(Exit, []() { ADD_FAILURE() << "unexpected call"; });
      });
      EXPECT_EQ(NumCalls, 1u);
      Model.expectRestored();
      if (RewriterHooks)
        EXPECT_FALSE(Model.ChangedFlags);
    }

    const InstructionListType ZeroCall = BC.MIB->createInstrumentedIndirectCall(
        MCInst(MCInstBuilder(AArch64::BLR).addReg(AArch64::XZR)),
        Ctx->getOrCreateSymbol("handler"), /*CallSiteID=*/1, Ctx,
        RewriterHooks);
    EXPECT_EQ(ZeroCall.size() == 1, RewriterHooks);
    ASSERT_FALSE(ZeroCall.empty());
    EXPECT_EQ(ZeroCall.back().getOpcode(), AArch64::BLR);
    EXPECT_EQ(ZeroCall.back().getOperand(0).getReg(), AArch64::XZR);
  }

  AArch64TestImage Image;
  AArch64PCS PCS;
  bool NoLSE;
  bool SavedNoLSEAtomics;
};

INSTANTIATE_TEST_SUITE_P(
    AArch64, AArch64InstrumentationCode,
    testing::Combine(testing::Values(AArch64PCS::AAPCS64, AArch64PCS::Darwin),
                     testing::Bool()),
    [](const testing::TestParamInfo<std::tuple<AArch64PCS, bool>> &Info) {
      return std::string(std::get<0>(Info.param) == AArch64PCS::Darwin
                             ? "Darwin"
                             : "AAPCS64") +
             (std::get<1>(Info.param) ? "NoLSE" : "LSE");
    });

TEST_P(AArch64InstrumentationCode, CounterIncrement) {
  BinaryContext &BC = Image.getBC();

  // With LSE the inserted code needs no helper function. It is the same code
  // whether or not the instrumentation pass requests the helper.
  if (!NoLSE)
    checkCounterIncrement();

  BC.MIB->createInstrCounterIncrFunc(BC);
  ASSERT_EQ(BC.getInjectedBinaryFunctions().size(), NoLSE ? 1u : 0u);
  if (NoLSE)
    EXPECT_EQ(BC.getInjectedBinaryFunctions().front()->getOneName(),
              "__bolt_instr_counter_incr");
  checkCounterIncrement();
}

TEST_P(AArch64InstrumentationCode, IndirectCall) {
  BinaryContext &BC = Image.getBC();

  // Exercise both publication contracts with the same calling convention.
  // Neither one depends on whether the optional counter helper exists yet.
  for (bool RewriterHooks : {false, true})
    checkIndirectCall(RewriterHooks);
  BC.MIB->createInstrCounterIncrFunc(BC);
  for (bool RewriterHooks : {false, true})
    checkIndirectCall(RewriterHooks);
}

// A rewriter that does not name a procedure call standard gets AAPCS64.
TEST(AArch64InstrumentationCodeDefault, AAPCS64) {
  AArch64TestImage Image;
  Image.addSection(".text", 0x1000).emit(a64::ret());
  ASSERT_TRUE(Image.create());
  BinaryContext &BC = Image.getBC();

  auto FirstPushSize = [&]() {
    const InstructionListType Insts = BC.MIB->createInstrIncMemory(
        BC.Ctx->getOrCreateSymbol("counter"), BC.Ctx.get(), /*IsLeaf=*/true,
        /*CodePointerSize=*/8);
    return -8 * Insts.front().getOperand(4).getImm();
  };
  ASSERT_FALSE(opts::NoLSEAtomics);
  EXPECT_EQ(FirstPushSize(), 16);
  BC.MIB->createInstrCounterIncrFunc(BC);
  EXPECT_EQ(FirstPushSize(), 16);
}

} // namespace

#endif // AARCH64_AVAILABLE
