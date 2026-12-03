//===- bolt/Passes/JumpTableBoundsAnalysis.cpp - Jump table sizes ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/JumpTableBoundsAnalysis.h"
#include "bolt/Core/BinaryBasicBlock.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/JumpTable.h"
#include "bolt/Core/NoReturnAnalysis.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/raw_ostream.h"

#define DEBUG_TYPE "bolt-jt-bounds"

namespace opts {
extern llvm::cl::opt<llvm::bolt::JumpTableSupportLevel> JumpTables;
extern llvm::cl::opt<unsigned> Verbosity;
} // namespace opts

namespace llvm {
namespace bolt {

namespace {

/// Name of the annotation that marks an instruction that sets a register to the
/// address of a jump table. The value of the annotation is the address.
constexpr StringLiteral TableAddressAnnotation("JumpTableAddress");

/// Name of the annotation of a call or a branch that takes its destination
/// from a register: the address that the instructions right before it
/// set the register to.
constexpr StringLiteral CallTargetAnnotation("ComputedTarget");

/// A table without a known limit of its index is not read beyond this many
/// entries.
constexpr uint64_t MaxScannedEntries = 1 << 16;

/// The maximum number of instructions that the search for the origin of a value
/// goes back.
constexpr unsigned MaxPathLength = 1024;

/// The maximum number of instructions between the computation of a destination
/// and the branch to it. The compiler places the instructions there that set
/// registers to the values that the destinations expect.
constexpr unsigned MaxDispatchGap = 64;

/// A limit of an index that is larger than this says nothing about the size
/// of a table.
constexpr uint64_t MaxEntries = 1 << 20;

/// The search for the limit of an index follows this many paths where paths
/// meet, this many times.
constexpr unsigned MaxForks = 64;
constexpr unsigned MaxForkDepth = 3;

/// Return true if an instruction of the kind \p Kind has effects on registers
/// and flags that its description does not have: system calls and hypervisor
/// calls, which follow rules of their own, and a system instruction that writes
/// a register.
bool hasUnknownEffects(RawCodeHandler::InstKind Kind) {
  return Kind == RawCodeHandler::InstKind::SystemCall ||
         Kind == RawCodeHandler::InstKind::HypervisorCall ||
         Kind == RawCodeHandler::InstKind::SystemResult;
}

} // anonymous namespace

/// The instructions of a function, decoded without regard to what BOLT knows
/// about the function.
struct JumpTableBoundsAnalysis::DecodedFunction {
  uint64_t Address{0};
  /// Instructions in address order.
  std::vector<MCInst> Insts;
  /// Instructions that could be decoded.
  BitVector IsValid;
  /// The instructions that set a register to an address, by register, in
  /// address order: the index of the instruction and the
  /// address.
  DenseMap<MCPhysReg, std::vector<std::pair<uint64_t, uint64_t>>>
      AddressSetters;
  /// Instructions that a branch of the function goes to.
  BitVector IsTarget;
  /// The branches that go to an instruction, by the index of the instruction.
  DenseMap<uint64_t, SmallVector<uint64_t, 1>> Branches;

  uint64_t size() const { return Insts.size(); }
  uint64_t getAddress(uint64_t Index) const { return Address + 4 * Index; }

  bool decode(const BinaryContext &BC, const BinaryFunction &Function) {
    ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
    if (!Data || Function.getSize() % 4)
      return false;
    decode(BC, Data->slice(0, Function.getSize()), Function.getAddress());
    return true;
  }

  /// Decode the words \p Words of the image at \p CodeAddress.
  void decode(const BinaryContext &BC, ArrayRef<uint8_t> Words,
              uint64_t CodeAddress) {
    Address = CodeAddress;
    const uint64_t NumInsts = Words.size() / 4;
    Insts.resize(NumInsts);
    IsValid.resize(NumInsts);
    IsTarget.resize(NumInsts);
    for (uint64_t Index = 0; Index < NumInsts; ++Index) {
      uint64_t Size = 0;
      if (BC.DisAsm->getInstruction(
              Insts[Index], Size, Words.slice(4 * Index, 4), getAddress(Index),
              nulls()) == MCDisassembler::Success &&
          Size == 4)
        IsValid.set(Index);
    }
    for (uint64_t Index = 0; Index < NumInsts; ++Index) {
      if (!IsValid.test(Index))
        continue;
      const MCInst &Inst = Insts[Index];
      uint64_t Target;
      if (!BC.MIB->isBranch(Inst) || BC.MIB->isIndirectBranch(Inst) ||
          !BC.MIB->evaluateBranch(Inst, getAddress(Index), 4, Target))
        continue;
      if (Target < Address || Target >= getAddress(NumInsts) || Target % 4)
        continue;
      const uint64_t TargetIndex = (Target - Address) / 4;
      IsTarget.set(TargetIndex);
      Branches[TargetIndex].push_back(Index);
    }
    for (uint64_t Index = 0; Index < NumInsts; ++Index) {
      MCPhysReg Reg;
      uint64_t SetAddress;
      if (getAddressSet(BC, Index, Reg, SetAddress))
        AddressSetters[Reg].emplace_back(Index, SetAddress);
    }
  }

  /// Return true if the instruction after the instruction \p Index can be
  /// executed right after it.
  bool fallsThrough(const BinaryContext &BC, uint64_t Index) const {
    if (!IsValid.test(Index))
      return false;
    const MCInst &Inst = Insts[Index];
    return !BC.MIB->isUnconditionalBranch(Inst) &&
           !BC.MIB->isIndirectBranch(Inst) && !BC.MIB->isReturn(Inst);
  }

  /// Return true if the instruction \p Index sets \p Reg to \p Address.
  bool getAddressSet(const BinaryContext &BC, uint64_t Index, MCPhysReg &Reg,
                     uint64_t &Address) const {
    if (!IsValid.test(Index))
      return false;
    // The instruction before this one is executed right before it unless a
    // branch goes to this one.
    const MCInst *PrevInst = nullptr;
    if (Index > 0 && IsValid.test(Index - 1) && !IsTarget.test(Index))
      PrevInst = &Insts[Index - 1];
    bool UsesPrevInst;
    return BC.MIB->matchAddressMaterialization(
        PrevInst, Insts[Index], getAddress(Index), Reg, Address, UsesPrevInst);
  }
};

/// A walk from an instruction back along the path that the execution takes to
/// get to it, for as long as there is only one such path.
class JumpTableBoundsAnalysis::InstructionPath {
public:
  virtual ~InstructionPath() = default;

  /// Go to the instruction that is executed before the current one on every
  /// path to it. Return false if there is no such instruction.
  virtual bool moveToPrevious() = 0;

  /// If all the paths to the current instruction are known, return true and add
  /// paths to \p Paths that are at the last instruction of each of them. Must
  /// only be used when moveToPrevious() has returned false.
  virtual bool
  fork(SmallVectorImpl<std::unique_ptr<InstructionPath>> &Paths) const = 0;

  virtual const MCInst &getInstruction() const = 0;

  /// Return true if the current instruction is a conditional branch that was
  /// taken on the path.
  virtual bool isBranchTaken() const = 0;

  /// Return true if the current instruction sets \p Reg to \p Address.
  virtual bool getAddressSet(MCPhysReg &Reg, uint64_t &Address) const = 0;
};

/// A path through the instructions of a function for which only the direct
/// branches are known. A path that it finds may not be the only one: another
/// one can start at an entry of a jump table.
class JumpTableBoundsAnalysis::LinearPath final : public InstructionPath {
  const BinaryContext &BC;
  const DecodedFunction &Function;
  uint64_t Index;
  bool IsTaken;

  bool fallsThrough(uint64_t I) const { return Function.fallsThrough(BC, I); }

  /// Add the instructions that can be executed right before the current one
  /// to \p Indices, with the branches that are taken to get to it marked.
  /// Return false if other code can run before the current instruction.
  bool getPrevious(SmallVectorImpl<std::pair<uint64_t, bool>> &Indices) const {
    // Other code can run before the first instruction.
    if (Index == 0)
      return false;
    if (fallsThrough(Index - 1))
      Indices.emplace_back(Index - 1, false);
    if (Function.IsTarget.test(Index))
      for (const uint64_t Branch : Function.Branches.find(Index)->second)
        Indices.emplace_back(
            Branch, BC.MIB->isConditionalBranch(Function.Insts[Branch]));
    return !Indices.empty();
  }

public:
  LinearPath(const BinaryContext &BC, const DecodedFunction &Function,
             uint64_t Index, bool IsTaken = false)
      : BC(BC), Function(Function), Index(Index), IsTaken(IsTaken) {}

  bool moveToPrevious() override {
    SmallVector<std::pair<uint64_t, bool>, 2> Indices;
    if (!getPrevious(Indices) || Indices.size() != 1)
      return false;
    std::tie(Index, IsTaken) = Indices.front();
    return true;
  }

  bool fork(
      SmallVectorImpl<std::unique_ptr<InstructionPath>> &Paths) const override {
    SmallVector<std::pair<uint64_t, bool>, 2> Indices;
    if (!getPrevious(Indices))
      return false;
    for (const auto &[PrevIndex, IsPrevTaken] : Indices)
      Paths.push_back(
          std::make_unique<LinearPath>(BC, Function, PrevIndex, IsPrevTaken));
    return true;
  }

  const MCInst &getInstruction() const override {
    return Function.Insts[Index];
  }

  bool isBranchTaken() const override { return IsTaken; }

  bool getAddressSet(MCPhysReg &Reg, uint64_t &Address) const override {
    return Function.getAddressSet(BC, Index, Reg, Address);
  }
};

namespace {

/// Return true if the instructions before \p Inst, a call or a branch
/// that takes its destination from a register, set that register to an
/// address: \p PrevInst, and \p PrevPrevInst before that one, are
/// `adr`, or `adrp` and `add`.
bool isDestinationSet(const BinaryContext &BC, const MCInst &Inst,
                      const MCInst *PrevInst, const MCInst *PrevPrevInst) {
  if (!PrevInst || !Inst.getNumOperands() || !Inst.getOperand(0).isReg())
    return false;
  const MCPhysReg Reg = Inst.getOperand(0).getReg();
  if (BC.MIB->isADR(*PrevInst))
    return PrevInst->getOperand(0).getReg() == Reg;
  return BC.MIB->isAddXri(*PrevInst) && PrevPrevInst &&
         BC.MIB->isADRP(*PrevPrevInst) &&
         PrevInst->getOperand(0).getReg() == Reg &&
         PrevInst->getOperand(1).getReg() == Reg &&
         PrevPrevInst->getOperand(0).getReg() == Reg;
}

/// Return true if \p Inst, which \p PrevInst precedes in its basic block, was
/// found to set \p Reg to the address \p Address of a jump table.
bool getAnnotatedAddress(const BinaryContext &BC, const MCInst *PrevInst,
                         const MCInst &Inst, MCPhysReg &Reg,
                         uint64_t &Address) {
  ErrorOr<const uint64_t &> Value =
      BC.MIB->tryGetAnnotationAs<uint64_t>(Inst, TableAddressAnnotation);
  if (!Value)
    return false;
  // The instruction is either complete or adds to a page address, which has
  // to be set right before it.
  if (!BC.MIB->isADR(Inst) && !(BC.MIB->isAddXri(Inst) && PrevInst &&
                                BC.MIB->matchAdrpAddPair(*PrevInst, Inst)))
    return false;
  Reg = Inst.getOperand(0).getReg();
  Address = *Value;
  return true;
}

} // anonymous namespace

/// A path through the control flow graph of a function.
class JumpTableBoundsAnalysis::CFGPath final : public InstructionPath {
  const BinaryContext &BC;
  const BinaryBasicBlock *BB;
  BinaryBasicBlock::const_iterator It;
  /// The conditional branch of the current block that is taken on the path.
  const MCInst *TakenBranch{nullptr};

  /// Go to the previous instruction of the block.
  bool moveInBlock() {
    while (It != BB->begin()) {
      --It;
      if (!BC.MIB->isPseudo(*It))
        return true;
    }
    return false;
  }

  /// Go to the last instruction of \p Pred, a block that precedes the current
  /// one, or of the only block from which execution continues to \p Pred if
  /// it has no instructions.
  bool moveToPredecessor(const BinaryBasicBlock *Pred) {
    for (;;) {
      // Determine which way a conditional branch of the block goes on the path.
      const MCSymbol *TBB = nullptr;
      const MCSymbol *FBB = nullptr;
      MCInst *CondBranch = nullptr;
      MCInst *UncondBranch = nullptr;
      TakenBranch = nullptr;
      if (const_cast<BinaryBasicBlock *>(Pred)->analyzeBranch(
              TBB, FBB, CondBranch, UncondBranch) &&
          CondBranch) {
        if (Pred->succ_size() != 2)
          return false;
        const bool IsTaken = TBB == BB->getLabel();
        const bool IsNotTaken = Pred->getConditionalSuccessor(false) == BB;
        if (IsTaken == IsNotTaken)
          return false;
        if (IsTaken)
          TakenBranch = CondBranch;
      }
      BB = Pred;
      It = BB->end();
      if (moveInBlock())
        return true;
      if (!hasKnownPredecessors() || BB->pred_size() != 1)
        return false;
      Pred = *BB->pred_begin();
    }
  }

  /// Return true if the current block is entered from its predecessors in the
  /// control flow graph only.
  bool hasKnownPredecessors() const {
    return !BB->isEntryPoint() && !BB->isLandingPad() && !BB->pred_empty();
  }

  /// Return true if the current instruction is the first one of its block.
  bool isFirstInBlock() const {
    for (BinaryBasicBlock::const_iterator Prev = It; Prev != BB->begin();)
      if (!BC.MIB->isPseudo(*--Prev))
        return false;
    return true;
  }

public:
  /// Start at the instruction \p It of block \p BB.
  CFGPath(const BinaryContext &BC, const BinaryBasicBlock &BB,
          BinaryBasicBlock::const_iterator It)
      : BC(BC), BB(&BB), It(It) {}

  bool moveToPrevious() override {
    if (moveInBlock())
      return true;
    // Continue at the end of the block that precedes this one if there is
    // one such block and no other way to enter this one.
    return hasKnownPredecessors() && BB->pred_size() == 1 &&
           moveToPredecessor(*BB->pred_begin());
  }

  bool fork(
      SmallVectorImpl<std::unique_ptr<InstructionPath>> &Paths) const override {
    if (!isFirstInBlock() || !hasKnownPredecessors())
      return false;
    for (const BinaryBasicBlock *Pred : BB->predecessors()) {
      auto Path = std::make_unique<CFGPath>(BC, *BB, It);
      if (!Path->moveToPredecessor(Pred))
        return false;
      Paths.push_back(std::move(Path));
    }
    return true;
  }

  const MCInst &getInstruction() const override { return *It; }

  bool isBranchTaken() const override { return &*It == TakenBranch; }

  bool getAddressSet(MCPhysReg &Reg, uint64_t &Address) const override {
    const MCInst *PrevInst = nullptr;
    for (BinaryBasicBlock::const_iterator Prev = It; Prev != BB->begin();) {
      --Prev;
      if (BC.MIB->isPseudo(*Prev))
        continue;
      PrevInst = &*Prev;
      break;
    }
    return getAnnotatedAddress(BC, PrevInst, *It, Reg, Address);
  }
};

bool JumpTableBoundsAnalysis::definesRegister(const MCInst &Inst,
                                              MCPhysReg Reg) const {
  // An operand can be a pair of registers.
  const MCInstrDesc &Desc = BC.MII->get(Inst.getOpcode());
  for (unsigned I = 0, E = std::min<unsigned>(Desc.getNumDefs(),
                                              Inst.getNumOperands());
       I != E; ++I) {
    const MCOperand &Operand = Inst.getOperand(I);
    if (Operand.isReg() && Operand.getReg() &&
        BC.MRI->regsOverlap(Reg, Operand.getReg()))
      return true;
  }
  for (const MCPhysReg ImplicitDef : Desc.implicit_defs())
    if (BC.MRI->regsOverlap(Reg, ImplicitDef))
      return true;
  return false;
}

bool JumpTableBoundsAnalysis::readsRegister(const MCInst &Inst,
                                            MCPhysReg Reg) const {
  const MCInstrDesc &Desc = BC.MII->get(Inst.getOpcode());
  for (unsigned I = Desc.getNumDefs(), E = MCPlus::getNumPrimeOperands(Inst);
       I < E; ++I) {
    const MCOperand &Operand = Inst.getOperand(I);
    if (Operand.isReg() && Operand.getReg() &&
        BC.MRI->regsOverlap(Reg, Operand.getReg()))
      return true;
  }
  for (const MCPhysReg ImplicitUse : Desc.implicit_uses())
    if (BC.MRI->regsOverlap(Reg, ImplicitUse))
      return true;
  return false;
}

bool JumpTableBoundsAnalysis::writesRegister(const MCInst &Inst,
                                             MCPhysReg Reg) const {
  if (definesRegister(Inst, Reg))
    return true;
  // A function that is called can change every register that it does not
  // have to preserve.
  return BC.MIB->isCall(Inst) && !CalleeSavedRegs.test(Reg);
}

bool JumpTableBoundsAnalysis::matchSite(const DecodedFunction &Function,
                                        uint64_t Index, Site &S) const {
  if (Index + 3 >= Function.size() || !Function.IsValid.test(Index) ||
      !Function.IsValid.test(Index + 1) || !Function.IsValid.test(Index + 2))
    return false;
  if (!BC.MIB->matchJumpTableDispatch(Function.Insts[Index],
                                      Function.Insts[Index + 1],
                                      Function.Insts[Index + 2], S.Dispatch))
    return false;
  // The three instructions are always executed together.
  if (Function.IsTarget.test(Index + 1) || Function.IsTarget.test(Index + 2))
    return false;

  MCPhysReg BaseReg;
  bool UsesPrevInst;
  if (!BC.MIB->matchAddressMaterialization(nullptr, Function.Insts[Index],
                                           Function.getAddress(Index), BaseReg,
                                           S.Base, UsesPrevInst))
    return false;

  // The branch follows. The compiler can place instructions before it
  // that set registers for the destinations.
  for (uint64_t I = Index + 3;
       I < Function.size() && I <= Index + 3 + MaxDispatchGap; ++I) {
    if (!Function.IsValid.test(I) || Function.IsTarget.test(I))
      return false;
    const MCInst &Inst = Function.Insts[I];
    if (BC.MIB->getIndirectBranchReg(Inst) == S.Dispatch.DestReg) {
      S.Address = Function.getAddress(Index);
      S.BranchAddress = Function.getAddress(I);
      return true;
    }
    if (BC.MIB->isTerminator(Inst) || BC.MIB->isBranch(Inst) ||
        BC.MIB->isCall(Inst) || writesRegister(Inst, S.Dispatch.DestReg) ||
        readsRegister(Inst, S.Dispatch.DestReg) ||
        readsRegister(Inst, S.Dispatch.ScratchReg))
      return false;
  }
  return false;
}

JumpTableBoundsAnalysis::TableAddressKind
JumpTableBoundsAnalysis::findTableAddress(InstructionPath &Path, MCPhysReg Reg,
                                          uint64_t &Address) const {
  for (unsigned Length = 0; Length < MaxPathLength && Path.moveToPrevious();
       ++Length) {
    MCPhysReg SetReg;
    uint64_t SetAddress;
    if (Path.getAddressSet(SetReg, SetAddress) && SetReg == Reg) {
      Address = SetAddress;
      return TableAddressKind::Known;
    }
    if (writesRegister(Path.getInstruction(), Reg))
      return TableAddressKind::Unknown;
  }
  return TableAddressKind::NotOnPath;
}

/// The known state of the index of a jump table at the current instruction of a
/// path.
struct JumpTableBoundsAnalysis::IndexState {
  /// The index is the value of the bits Mask of Reg.
  MCPhysReg Reg;
  uint64_t Mask{~0ULL};

  /// A fact that a conditional branch on the path establishes: the value of the
  /// bits Mask of Reg is lower than Limit. If LimitReg is a register, the value
  /// of its bits LimitMask is still to be added to the limit.
  struct Fact {
    MCPhysReg Reg;
    uint64_t Mask;
    uint64_t Limit;
    MCPhysReg LimitReg;
    uint64_t LimitMask;
  };
  SmallVector<Fact, 2> Facts;

  /// Conditional branches between the current instruction of the path and
  /// the instruction after it that sets the flags, and the way they went.
  SmallVector<std::pair<const MCInst *, bool>, 2> Branches;

  /// A limit that holds for the index, and one that holds for its lower 32
  /// bits. The latter is a limit of the index too: an index with a higher bit
  /// set would be 4 GiB past the table.
  std::optional<uint64_t> Bound;
  std::optional<uint64_t> LowBound;

  /// The index is the result of an instruction on the path. The search can
  /// continue for the value of a register that a limit depends on.
  bool IsComplete{false};

  bool needsLimitReg() const {
    return llvm::any_of(Facts, [&](const Fact &F) {
      return F.Reg == Reg && F.LimitReg &&
             (Mask & 0xffffffffULL & ~F.Mask) == 0;
    });
  }

  /// Return true if nothing more can be found about the index. A limit that was
  /// found does not end the search: an instruction further back on the path can
  /// give a lower one.
  bool isDone() const { return IsComplete && !needsLimitReg(); }

  /// Number of instructions that the search can still examine.
  unsigned *Budget;

  void useFacts() {
    for (const Fact &F : Facts) {
      if (F.Reg != Reg || F.LimitReg)
        continue;
      if ((Mask & ~F.Mask) == 0) {
        if (!Bound || F.Limit < *Bound)
          Bound = F.Limit;
      } else if ((Mask & 0xffffffffULL & ~F.Mask) == 0) {
        if (!LowBound || F.Limit < *LowBound)
          LowBound = F.Limit;
      }
    }
  }

  /// Return the lowest limit that is known.
  IndexBound getBound() const {
    uint64_t Limit = 0;
    if (Bound && LowBound)
      Limit = std::min(*Bound, *LowBound);
    else if (Bound || LowBound)
      Limit = Bound ? *Bound : *LowBound;
    // A limit that large says nothing about the size of a table.
    if (Limit > MaxEntries)
      Limit = 0;
    // The value has no bits other than those of the mask. The code does
    // not compare the index with that: a table can have fewer entries.
    if (Mask < MaxEntries && (!Limit || Mask + 1 < Limit))
      return IndexBound{Mask + 1, Limit};
    return IndexBound{Limit, Limit};
  }
};

void JumpTableBoundsAnalysis::updateIndexState(const MCInst &Inst,
                                               bool IsBranchTaken,
                                               IndexState &State) const {
  const MCPhysReg NoReg = BC.MIB->getNoRegister();
  if (BC.MIB->isConditionalBranch(Inst)) {
    State.Branches.emplace_back(&Inst, IsBranchTaken);
    return;
  }

  // Do not search past a call. A function follows the rules of the ABI for what
  // it preserves, but code that the compiler has moved out of this function
  // into one of its own does not, and it can change a register that a
  // comparison before the call tested.
  if (BC.MIB->isCall(Inst)) {
    State.Facts.clear();
    State.Branches.clear();
    State.IsComplete = true;
    return;
  }

  // The branches depend on the flags that this instruction sets from the
  // values that the registers have before it. They say nothing about a value
  // that is created after them.
  SmallVector<IndexState::Fact, 2> NewFacts;
  if (State.IsComplete) {
    State.Branches.clear();
  } else if (BC.MIB->mayChangeFlags(Inst)) {
    for (const auto &[Branch, IsTaken] : State.Branches) {
      IndexState::Fact F;
      if (BC.MIB->matchUnsignedBound(Inst, *Branch, IsTaken, F.Reg, F.Mask,
                                     F.Limit, F.LimitReg)) {
        F.LimitMask = F.Mask;
        NewFacts.push_back(F);
      }
    }
    State.Branches.clear();
  }

  MCPhysReg From, To;
  uint64_t MoveMask;
  const bool IsMove = BC.MIB->matchRegisterMask(Inst, From, To, MoveMask);
  MCPhysReg ConstantReg;
  uint64_t Constant;
  const bool IsConstant =
      BC.MIB->matchConstantMove(Inst, ConstantReg, Constant);

  // Express the facts with the values that the registers have before the
  // instruction.
  for (IndexState::Fact &F : State.Facts) {
    if (F.LimitReg && writesRegister(Inst, F.LimitReg)) {
      if (IsConstant && ConstantReg == F.LimitReg) {
        F.Limit += Constant & F.LimitMask;
        F.LimitReg = NoReg;
      } else if (IsMove && To == F.LimitReg) {
        F.LimitReg = From;
        F.LimitMask &= MoveMask;
      } else {
        F.Reg = NoReg;
      }
    }
    // What the instruction does to the register of the index is handled
    // below. Nothing changes a fact about an index that is complete.
    if (!F.Reg || F.Reg == State.Reg || !writesRegister(Inst, F.Reg))
      continue;
    if (IsMove && To == F.Reg) {
      F.Reg = From;
      F.Mask &= MoveMask;
    } else {
      F.Reg = NoReg;
    }
  }

  if (!State.IsComplete && writesRegister(Inst, State.Reg)) {
    if (!(IsMove && To == State.Reg)) {
      // The instruction creates the value. Use what is known about it.
      if (definesRegister(Inst, State.Reg))
        State.Mask &= BC.MIB->getWrittenBitsMask(Inst, State.Reg);
      State.useFacts();
      State.IsComplete = true;
      // What is known about other registers says nothing about the index
      // from here on.
      llvm::erase_if(State.Facts, [&](const IndexState::Fact &F) {
        return F.Reg != State.Reg;
      });
      return;
    }
    for (IndexState::Fact &F : State.Facts) {
      if (F.Reg != State.Reg)
        continue;
      F.Reg = From;
      F.Mask &= MoveMask;
    }
    State.Reg = From;
    State.Mask &= MoveMask;
  }
  State.Facts.append(NewFacts.begin(), NewFacts.end());
  State.useFacts();
}

JumpTableBoundsAnalysis::IndexBound
JumpTableBoundsAnalysis::findIndexBound(InstructionPath &Path, IndexState State,
                                        unsigned Depth) const {
  while (Path.moveToPrevious()) {
    if (*State.Budget == 0)
      return State.getBound();
    --*State.Budget;
    updateIndexState(Path.getInstruction(), Path.isBranchTaken(), State);
    if (State.isDone())
      return State.getBound();
  }

  // Several paths lead here. Take the highest of their limits.
  SmallVector<std::unique_ptr<InstructionPath>, 4> Paths;
  if (Depth >= MaxForkDepth || !Path.fork(Paths) || Paths.size() > MaxForks)
    return State.getBound();
  // What was known before the paths met holds whatever the paths show. A path
  // without a limit leaves the index without one, but what the other paths
  // compare the index with is kept.
  IndexBound Bound = State.getBound();
  bool IsLimited = !Paths.empty();
  uint64_t Limit = 0;
  for (std::unique_ptr<InstructionPath> &Fork : Paths) {
    if (*State.Budget == 0) {
      IsLimited = false;
      break;
    }
    --*State.Budget;
    IndexState ForkState = State;
    updateIndexState(Fork->getInstruction(), Fork->isBranchTaken(), ForkState);
    const IndexBound ForkBound =
        ForkState.isDone() ? ForkState.getBound()
                           : findIndexBound(*Fork, ForkState, Depth + 1);
    Bound.Compared = std::max(Bound.Compared, ForkBound.Compared);
    if (ForkBound.Value)
      Limit = std::max(Limit, ForkBound.Value);
    else
      IsLimited = false;
  }
  if (IsLimited && (!Bound.Value || Limit < Bound.Value))
    Bound.Value = Limit;
  return Bound;
}

JumpTableBoundsAnalysis::IndexBound
JumpTableBoundsAnalysis::findIndexBound(InstructionPath &Path,
                                        MCPhysReg Reg) const {
  unsigned Budget = MaxPathLength;
  IndexState State;
  State.Reg = Reg;
  State.Budget = &Budget;
  return findIndexBound(Path, State, 0);
}

bool JumpTableBoundsAnalysis::readEntries(const BinaryFunction &Function,
                                          Site &S, IndexBound Bound,
                                          const char *&Problem) const {
  ErrorOr<BinarySection &> Section = BC.getSectionForAddress(S.TableAddress);
  if (!Section || Section->isWritable() || Section->isVirtual() ||
      !Section->isAllocatable()) {
    Problem = "the table is not in a section of constants";
    return false;
  }

  // The table ends where something else is known to start.
  uint64_t EndAddress = Section->getEndAddress();
  if (Section->isText()) {
    // The compiler can place a table after the code of its function. The
    // linker records the start of it like the start of a function.
    if (!BC.getBinaryFunctionAtAddress(S.TableAddress)) {
      Problem = "the table is inside the code of a function";
      return false;
    }
    const auto Next = BC.getBinaryFunctions().upper_bound(S.TableAddress);
    if (Next != BC.getBinaryFunctions().end())
      EndAddress = std::min(EndAddress, Next->first);
  }
  const uint64_t HardEndAddress = EndAddress;
  std::optional<uint64_t> NextTableAddress;
  const auto NextTable = llvm::upper_bound(TableAddresses, S.TableAddress);
  if (NextTable != TableAddresses.end() && *NextTable < EndAddress) {
    EndAddress = *NextTable;
    NextTableAddress = *NextTable;
  }

  const StringRef Contents = Section->getContents();
  const unsigned EntrySize = S.Dispatch.EntrySize;
  const uint64_t FunctionAddress = Function.getAddress();
  const uint64_t FunctionEndAddress = FunctionAddress + Function.getSize();
  auto readTarget = [&](uint64_t Address) -> uint64_t {
    const char *Entry = Contents.data() + (Address - Section->getAddress());
    switch (EntrySize) {
    case 1:
      return S.Base + 4 * static_cast<uint64_t>(static_cast<uint8_t>(*Entry));
    case 2:
      return S.Base +
             4 * static_cast<uint64_t>(support::endian::read16le(Entry));
    case 4:
      return S.Base + static_cast<int64_t>(static_cast<int32_t>(
                          support::endian::read32le(Entry)));
    default:
      llvm_unreachable("unexpected size of a jump table entry");
    }
  };
  // An entry of a jump table is the address of an instruction of the function.
  // A value that is not one shows that the table has ended. An address of other
  // code does so only if that code is known to belong to another function: it
  // can be code of this function that is attributed to another one.
  auto endsTable = [&](uint64_t Target) {
    if (Target % 4 == 0 && Target >= FunctionAddress &&
        Target <= FunctionEndAddress)
      return false;
    ErrorOr<BinarySection &> TargetSection = BC.getSectionForAddress(Target);
    return Target % 4 || !TargetSection || !TargetSection->isText() ||
           BC.getCodeEvidence().areInDifferentFunctions(S.BranchAddress,
                                                        Target);
  };
  for (uint64_t Address = S.TableAddress;; Address += EntrySize) {
    if (Bound.Value && S.Targets.size() == Bound.Value) {
      S.IsSizeFromBound = true;
      break;
    }
    if (Address + EntrySize > EndAddress) {
      if (!NextTableAddress)
        break;
      // The table ends where another table is assumed to start. A table does
      // not start in the middle of an entry of another one.
      if (Address != EndAddress) {
        Problem = "the size of the table is not known";
        return false;
      }
      // If what follows could not be an entry of this table anyway, it does not
      // matter whether the address of the other table is right.
      if (Address + EntrySize <= HardEndAddress &&
          !endsTable(readTarget(Address)))
        S.EndedByTable = NextTableAddress;
      break;
    }
    if (S.Targets.size() >= MaxScannedEntries) {
      Problem = "the size of the table is not known";
      return false;
    }

    const uint64_t Target = readTarget(Address);
    if (Target % 4 == 0 && Target >= FunctionAddress &&
        Target < FunctionEndAddress) {
      // The instructions that compute the destination are executed together.
      if (Target > S.Address && Target <= S.BranchAddress) {
        Problem = "an entry of the table refers to the branch itself";
        return false;
      }
      S.Targets.push_back(Target);
      continue;
    }

    // The compiler can generate an entry for the end of the function if it
    // knows that the index never selects it. The table continues after it.
    if (Target == FunctionEndAddress) {
      Problem = "an entry of the table refers to the end of the function";
      return false;
    }

    if (endsTable(Target))
      break;
    Problem = "the size of the table is not known";
    return false;
  }

  if (S.Targets.empty()) {
    Problem = "the table has no entries";
    return false;
  }
  // The code compares the index with a number of entries that the table does
  // not have: one of the two is not what it is assumed to be.
  if (!S.IsSizeFromBound && Bound.Compared > S.Targets.size()) {
    Problem = "the table ends before the limit of its index";
    return false;
  }
  return true;
}

void JumpTableBoundsAnalysis::readTable(FoundSite &Found) const {
  if (!Found.Problem && NumTableUsers.lookup(Found.S.TableAddress) != 1)
    Found.Problem = "the table has several users";
  if (!Found.Problem)
    readEntries(*Found.Function, Found.S, Found.Bound, Found.Problem);
}

void JumpTableBoundsAnalysis::recordBranch(const FoundSite &Found) {
  Branches[Found.S.BranchAddress] = {Found.Function, Found.S.Targets,
                                     ThePolicy.RequireIndexBound
                                         ? Found.S.IsSizeFromBound
                                         : !Found.S.EndedByTable};
}

bool JumpTableBoundsAnalysis::registerTables(
    BinaryFunction &Function, MutableArrayRef<FoundSite> FunctionSites,
    std::string &Explanation) {
  auto getInstruction = [&](uint64_t Address) {
    return Function.getInstructionAtOffset(Address - Function.getAddress());
  };

  for (FoundSite &Found : FunctionSites) {
    if (Found.Problem)
      continue;
    // Check that the function has the branch, with its register, and an
    // instruction at each offset where an instruction that sets the address of
    // the table was decoded here, that no registered jump table covers the
    // address of the table, and that an object of the input at that address, if
    // its size is known, is not smaller than the table.
    const Site &S = Found.S;
    const MCInst *Branch = getInstruction(S.BranchAddress);
    bool IsExpected =
        Branch && BC.MIB->getIndirectBranchReg(*Branch) == S.Dispatch.DestReg &&
        !BC.getJumpTableContainingAddress(S.TableAddress);
    for (const uint64_t Address : Found.TableAddressSetters)
      IsExpected &= getInstruction(Address) != nullptr;
    const BinaryData *Object = BC.getBinaryDataAtAddress(S.TableAddress);
    IsExpected &= !Object || !Object->getSize() ||
                  Object->getSize() >= S.Targets.size() * S.Dispatch.EntrySize;
    if (!IsExpected)
      Found.Problem =
          "the table does not match what is known about the function";
  }

  bool IsFailed = false;
  raw_string_ostream ExplanationOS(Explanation);
  for (const FoundSite &Found : FunctionSites) {
    if (!Found.Problem)
      continue;
    IsFailed = true;
    if (opts::Verbosity >= 1)
      ExplanationOS
          << "BOLT-INFO: cannot analyze the jump table of the branch at 0x"
          << Twine::utohexstr(Found.S.BranchAddress) << " in " << Function
          << ": " << Found.Problem << '\n';
  }
  if (IsFailed)
    return false;

  for (FoundSite &Found : FunctionSites) {
    Site &S = Found.S;
    BC.getOrCreateJumpTable(Function, S.TableAddress, JumpTable::JTT_PIC);
    JumpTable *JT = BC.getJumpTableContainingAddress(S.TableAddress);
    assert(JT && JT->getAddress() == S.TableAddress &&
           "jump table expected at the address");
    // A symbol of the input at the address of the table keeps its address:
    // the table that is emitted has a label of its own.
    JT->Labels[0] = BC.Ctx->createNamedTempSymbol("JUMP_TABLE");
    // The new table has entries of 4 bytes, whatever the size of the
    // entries of the input is.
    JT->EntrySize = S.Dispatch.EntrySize;
    JT->OutputEntrySize = BC.getJumpTableEntrySize(JumpTable::JTT_PIC);
    for (const uint64_t Target : S.Targets)
      JT->Entries.push_back(Function.registerBranch(S.BranchAddress, Target));
    BC.MIB->setJumpTable(*getInstruction(S.BranchAddress), S.TableAddress,
                         S.Dispatch.IndexReg);

    for (const uint64_t Address : Found.TableAddressSetters) {
      MCInst *Inst = getInstruction(Address);
      if (!BC.MIB->hasAnnotation(*Inst, TableAddressAnnotation))
        BC.MIB->addAnnotation(*Inst, TableAddressAnnotation, S.TableAddress);
    }

    LLVM_DEBUG({
      dbgs() << "BOLT-DEBUG: jump table at 0x"
             << Twine::utohexstr(S.TableAddress) << " with " << S.Targets.size()
             << " entries of " << S.Dispatch.EntrySize << " bytes"
             << (S.IsSizeFromBound ? " (limit of the index)" : "")
             << " for the branch at 0x" << Twine::utohexstr(S.BranchAddress)
             << " in " << Function << '\n';
      if (S.EndedByTable)
        dbgs() << "BOLT-DEBUG: the jump table at 0x"
               << Twine::utohexstr(S.TableAddress)
               << " ends where the one at 0x"
               << Twine::utohexstr(*S.EndedByTable) << " starts\n";
    });
    Sites[&Function].push_back(std::move(S));
  }
  return true;
}

JumpTableBoundsAnalysis::SiteAddressKind
JumpTableBoundsAnalysis::findSiteTableAddress(const DecodedFunction &Function,
                                              uint64_t Index, Site &S) const {
  // Find the address of the table: on the path to the branch or, if several
  // paths lead to the branch, in an instruction of the function that sets the
  // register to an address.
  const MCPhysReg TableReg = S.Dispatch.TableReg;
  LinearPath Path(BC, Function, Index);
  switch (findTableAddress(Path, TableReg, S.TableAddress)) {
  case TableAddressKind::Known:
    return SiteAddressKind::OnPath;
  case TableAddressKind::Unknown:
    return SiteAddressKind::Unknown;
  case TableAddressKind::NotOnPath:
    break;
  }
  // The compiler can set the register before a loop that has the branch. Assume
  // that the register has the address that the closest instruction before the
  // branch sets it to or, if there is none, the only address that the function
  // sets it to. The control flow graph of the function later shows whether that
  // is right.
  const auto SettersIt = Function.AddressSetters.find(TableReg);
  if (SettersIt == Function.AddressSetters.end())
    return SiteAddressKind::Unknown;
  const auto &Setters = SettersIt->second;
  auto Next =
      llvm::lower_bound(Setters, Index,
                        [](const std::pair<uint64_t, uint64_t> &Setter,
                           uint64_t Index) { return Setter.first < Index; });
  if (Next != Setters.begin()) {
    S.TableAddress = std::prev(Next)->second;
    return SiteAddressKind::Assumed;
  }
  if (llvm::all_of(Setters, [&](const auto &Setter) {
        return Setter.second == Setters.front().second;
      })) {
    S.TableAddress = Setters.front().second;
    return SiteAddressKind::Assumed;
  }
  return SiteAddressKind::Unknown;
}

std::vector<JumpTableBoundsAnalysis::Rejected>
JumpTableBoundsAnalysis::analyze() {
  std::vector<Rejected> RejectedFunctions;
  // Without jump tables, a function that has an indirect branch is handled
  // like any function with unknown control flow.
  if (opts::JumpTables == JTS_NONE)
    return RejectedFunctions;

  const CodeEvidence &Evidence = BC.getCodeEvidence();
  const RawCodeHandler &RawCode = BC.getRawCodeHandler();
  auto reject = [&](BinaryFunction &Function, Obstacle Reason,
                    std::string Explanation = std::string()) {
    RejectedFunctions.push_back({&Function, Reason, std::move(Explanation)});
  };

  CalleeSavedRegs.resize(BC.MRI->getNumRegs());
  BC.MIB->getCalleeSavedRegs(CalleeSavedRegs);
  ArgumentRegs = BC.MIB->getRegsUsedAsParams();
  // A function also reads the register with the address of a result that
  // it returns in memory.
  if (const MCPhysReg Reg = BC.MIB->getIndirectResultReg())
    ArgumentRegs |= BC.MIB->getAliases(Reg);
  ResultRegs.resize(BC.MRI->getNumRegs());
  BC.MIB->getDefaultLiveOut(ResultRegs);

  std::vector<FoundSite> FoundSites;
  // The calls and branches of a function whose destination the instructions
  // right before them set: their addresses and the destinations.
  DenseMap<const BinaryFunction *, std::vector<std::pair<uint64_t, uint64_t>>>
      CallTargets;

  for (auto &BFI : BC.getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    const bool IsEmitted =
        !Function.isIgnored() && Function.isSimple() &&
        Function.getState() == BinaryFunction::State::Disassembled;
    // The tables of the functions that are skipped show where other tables
    // could end.
    const bool IsKnownCode = Evidence.isKnownCode(Function.getAddress());
    if (!IsEmitted && !IsKnownCode)
      continue;
    if (IsKnownCode)
      CodeFunctions.insert(&Function);

    ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
    if (!Data || Function.getSize() % 4)
      continue;
    // A branch to the address in a register shows that a function may use a
    // jump table, without decoding all of its instructions.
    bool HasIndirectBranch = false;
    bool HasUnknownEffects = false;
    for (uint64_t Offset = 0; Offset < Function.getSize(); Offset += 4) {
      const RawCodeHandler::InstKind Kind =
          RawCode.classify(support::endian::read32le(Data->data() + Offset))
              .Kind;
      HasIndirectBranch |= Kind == RawCodeHandler::InstKind::IndirectBranch;
      HasUnknownEffects |= hasUnknownEffects(Kind);
    }
    if (!HasIndirectBranch)
      continue;

    DecodedFunction Decoded;
    if (!Decoded.decode(BC, Function))
      continue;

    // The calls and branches to an address that the instruction right before
    // them sets, with at most a nop between the two.
    for (uint64_t Index = 1; IsEmitted && Index < Decoded.size(); ++Index) {
      if (!Decoded.IsValid.test(Index))
        continue;
      const MCInst &Inst = Decoded.Insts[Index];
      if (!BC.MIB->isIndirectCall(Inst) && !BC.MIB->isIndirectBranch(Inst))
        continue;
      uint64_t Setter = Index - 1;
      if (Setter && Decoded.IsValid.test(Setter) &&
          BC.MIB->isNoop(Decoded.Insts[Setter]))
        --Setter;
      MCPhysReg SetReg;
      uint64_t Target;
      if (Decoded.getAddressSet(BC, Setter, SetReg, Target) &&
          Inst.getOperand(0).isReg() && Inst.getOperand(0).getReg() == SetReg)
        CallTargets[&Function].emplace_back(Decoded.getAddress(Index), Target);
    }

    for (uint64_t Index = 0; Index < Decoded.size(); ++Index) {
      FoundSite Found;
      Site &S = Found.S;
      if (!matchSite(Decoded, Index, S))
        continue;
      Found.Function = &Function;
      Found.IsEmitted = IsEmitted;

      if (S.Base % 4 || !Function.containsAddress(S.Base))
        Found.Problem = "the base of the entries is not in the function";
      else if (HasUnknownEffects)
        Found.Problem =
            "the function has an instruction with effects that are not known";

      if (!Found.Problem &&
          findSiteTableAddress(Decoded, Index, S) == SiteAddressKind::Unknown)
        Found.Problem = "the address of the table is not known";

      if (!Found.Problem) {
        const auto SettersIt = Decoded.AddressSetters.find(S.Dispatch.TableReg);
        if (SettersIt != Decoded.AddressSetters.end())
          for (const auto &[SetterIndex, SetterAddress] : SettersIt->second)
            if (SetterAddress == S.TableAddress)
              Found.TableAddressSetters.push_back(
                  Decoded.getAddress(SetterIndex));

        LinearPath Path(BC, Decoded, Index);
        Found.Bound = findIndexBound(Path, S.Dispatch.IndexReg);
        LLVM_DEBUG({
          dbgs() << "BOLT-DEBUG: index of the branch at 0x"
                 << Twine::utohexstr(S.BranchAddress);
          if (Found.Bound.Value)
            dbgs() << " is lower than " << Found.Bound.Value << '\n';
          else
            dbgs() << " has no known limit\n";
        });
      }
      FoundSites.push_back(std::move(Found));
    }
  }

  // A table has one user, and it ends where another table starts: no code
  // refers to the inside of a jump table, so an address that a function sets
  // in the table register of a branch is not inside the table of another
  // branch. The addresses are what the instructions of the functions
  // suggest. verifyTables() checks them again.
  for (FoundSite &Found : FoundSites) {
    if (Found.Problem)
      continue;
    const uint64_t TableAddress = Found.S.TableAddress;
    ++NumTableUsers[TableAddress];
    TableAddresses.push_back(TableAddress);
    TableUsers[TableAddress] = Found.Function;
  }
  llvm::sort(TableAddresses);
  TableAddresses.erase(llvm::unique(TableAddresses), TableAddresses.end());

  // The tables of the functions that are skipped are not read here: what was
  // found about such a function shows where the table of another function could
  // end, and nothing else, unless examine() is called for it.
  for (FoundSite &Found : FoundSites) {
    if (!Found.IsEmitted)
      continue;
    readTable(Found);
  }

  for (const FoundSite &Found : FoundSites) {
    recordBranch(Found);
    TableBaseSetters.insert(Found.S.Address);
  }

  // A function can be emitted only if all of its jump tables are known. The
  // branches of a function follow each other in the list.
  for (size_t Begin = 0, End; Begin < FoundSites.size(); Begin = End) {
    BinaryFunction &Function = *FoundSites[Begin].Function;
    End = Begin + 1;
    while (End < FoundSites.size() && FoundSites[End].Function == &Function)
      ++End;
    const MutableArrayRef<FoundSite> FunctionSites =
        MutableArrayRef<FoundSite>(FoundSites).slice(Begin, End - Begin);
    // What was found about a function that is skipped, which is known to be
    // code, is kept for examine().
    if (!FunctionSites.front().IsEmitted) {
      UnexaminedSites[&Function].assign(FunctionSites.begin(),
                                        FunctionSites.end());
      continue;
    }
    std::string Explanation;
    if (!registerTables(Function, FunctionSites, Explanation)) {
      reject(Function, Obstacle::UnknownTable, std::move(Explanation));
      continue;
    }

    auto getInstruction = [&](uint64_t Address) {
      return Function.getInstructionAtOffset(Address - Function.getAddress());
    };
    const auto FunctionCallTargets = CallTargets.find(&Function);
    if (FunctionCallTargets != CallTargets.end())
      for (const auto &[Address, Target] : FunctionCallTargets->second)
        if (MCInst *Inst = getInstruction(Address))
          BC.MIB->addAnnotation(*Inst, CallTargetAnnotation, Target);
  }

  // Code that forms an address inside a function, other than for a jump table:
  // the code of that function in the input, which stays where it is, can be
  // entered there, with the address as the return address of a call for
  // example. `adr`, `adrp` with the `add` that follows it, and the page of any
  // other `adrp`.
  for (const auto &BFI : BC.getBinaryFunctions()) {
    const BinaryFunction &Function = BFI.second;
    ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
    if (!Data || Function.getSize() % 4)
      continue;
    auto addRange = [&](uint64_t Begin, uint64_t End) {
      ErrorOr<BinarySection &> Section = BC.getSectionForAddress(Begin);
      if (!Section || !Section->isText())
        return;
      for (auto It = BC.getBinaryFunctions().upper_bound(Begin);
           It != BC.getBinaryFunctions().begin();) {
        --It;
        const BinaryFunction &Other = It->second;
        if (Other.getAddress() + Other.getMaxSize() <= Begin)
          break;
        if (Other.getAddress() != Begin || End - Begin > 1)
          InteriorAddressFunctions.insert(&Other);
      }
      for (auto It = BC.getBinaryFunctions().upper_bound(Begin);
           It != BC.getBinaryFunctions().end() && It->first < End; ++It)
        InteriorAddressFunctions.insert(&It->second);
    };
    const uint64_t NumInsts = Function.getSize() / 4;
    for (uint64_t Index = 0; Index < NumInsts; ++Index) {
      const uint64_t Address = Function.getAddress() + 4 * Index;
      const std::optional<RawCodeHandler::AddressInfo> Set =
          RawCode.matchAddress(
              support::endian::read32le(Data->data() + 4 * Index), Address);
      if (!Set || TableBaseSetters.count(Address))
        continue;
      // The address of a page and the instruction that adds the rest of the
      // address to the same register.
      if (Set->isPage() && Index + 1 < NumInsts) {
        const std::optional<RawCodeHandler::AddImmediate> Add =
            RawCode.matchAddImmediate(
                support::endian::read32le(Data->data() + 4 * (Index + 1)));
        if (Add && !Add->IsShifted && Add->Rd == Set->Reg &&
            Add->Rn == Set->Reg) {
          addRange(Set->Value + Add->Imm, Set->Value + Add->Imm + 1);
          continue;
        }
      }
      addRange(Set->Value, Set->Value + Set->Size);
    }
  }

  return RejectedFunctions;
}

std::vector<BinaryFunction *>
JumpTableBoundsAnalysis::getFunctionsToExamine() const {
  std::vector<BinaryFunction *> Functions;
  for (const auto &[Function, FunctionSites] : Sites) {
    for (const Site &S : FunctionSites) {
      if (!S.EndedByTable)
        continue;
      BinaryFunction *User = TableUsers.lookup(*S.EndedByTable);
      if (User && UnexaminedSites.count(User))
        Functions.push_back(User);
    }
  }
  llvm::sort(Functions, [](const BinaryFunction *A, const BinaryFunction *B) {
    return A->getAddress() < B->getAddress();
  });
  Functions.erase(llvm::unique(Functions), Functions.end());
  return Functions;
}

bool JumpTableBoundsAnalysis::examine(BinaryFunction &Function) {
  assert(!AreTablesVerified && "the jump tables are verified once");
  const auto Unexamined = UnexaminedSites.find(&Function);
  if (Unexamined == UnexaminedSites.end() ||
      Function.getState() != BinaryFunction::State::Disassembled)
    return false;
  std::vector<FoundSite> FunctionSites = std::move(Unexamined->second);
  UnexaminedSites.erase(Unexamined);
  for (FoundSite &Found : FunctionSites) {
    readTable(Found);
    recordBranch(Found);
  }
  // The function is skipped: nothing has to be explained to the user.
  std::string Explanation;
  return registerTables(Function, FunctionSites, Explanation);
}

JumpTableBoundsAnalysis::AddressState
JumpTableBoundsAnalysis::getAddressStateAfter(const BinaryBasicBlock &BB,
                                              AddressState State, MCPhysReg Reg,
                                              const MCInst *Until) const {
  const MCInst *PrevInst = nullptr;
  for (const MCInst &Inst : BB) {
    if (&Inst == Until)
      break;
    if (BC.MIB->isPseudo(Inst))
      continue;
    MCPhysReg SetReg;
    uint64_t Address;
    if (getAnnotatedAddress(BC, PrevInst, Inst, SetReg, Address) &&
        SetReg == Reg)
      State = {AddressState::Known, Address};
    else if (writesRegister(Inst, Reg))
      State = {AddressState::Unknown, 0};
    PrevInst = &Inst;
  }
  return State;
}

bool JumpTableBoundsAnalysis::isTableAddressKnownAt(
    const BinaryFunction &Function, const Site &S,
    const BinaryBasicBlock &SiteBB, const MCInst &SiteInst,
    AddressStateCache &Cache) const {
  // Find what is known about the register at the start of every block: the
  // block is not reached, the register has the address of a table on every path
  // to the block, or it can have another value.
  const MCPhysReg Reg = S.Dispatch.TableReg;
  const auto [Entry, IsNew] = Cache.try_emplace(Reg);
  AddressStateMap &States = Entry->second;
  if (IsNew) {
    std::vector<const BinaryBasicBlock *> Worklist;
    for (const BinaryBasicBlock &BB : Function) {
      // The register can have any value where the function is entered.
      if (BB.isEntryPoint() || BB.isLandingPad() || BB.pred_empty()) {
        States[&BB] = {AddressState::Unknown, 0};
        Worklist.push_back(&BB);
      }
    }
    while (!Worklist.empty()) {
      const BinaryBasicBlock *BB = Worklist.back();
      Worklist.pop_back();
      const AddressState Out =
          getAddressStateAfter(*BB, States[BB], Reg, nullptr);
      for (const BinaryBasicBlock *Succ : BB->successors()) {
        AddressState &In = States[Succ];
        AddressState NewIn = Out;
        if (In.Kind != AddressState::Unreached &&
            (In.Kind != Out.Kind || In.Address != Out.Address))
          NewIn = {AddressState::Unknown, 0};
        if (NewIn.Kind == In.Kind && NewIn.Address == In.Address)
          continue;
        In = NewIn;
        Worklist.push_back(Succ);
      }
    }
  }
  const AddressState State =
      getAddressStateAfter(SiteBB, States.lookup(&SiteBB), Reg, &SiteInst);
  return State.Kind == AddressState::Known && State.Address == S.TableAddress;
}

bool JumpTableBoundsAnalysis::isDeadAfter(const BinaryFunction &Function,
                                          const BinaryBasicBlock &SiteBB,
                                          MCPhysReg Reg,
                                          EntryValueAnalysis &EntryValues) {
  const bool IsCalleeSaved = CalleeSavedRegs.test(Reg);
  using Fate = EntryValueAnalysis::Fate;
  auto reportUse = [&](const BinaryBasicBlock &BB, const MCInst &Inst) {
    LLVM_DEBUG({
      dbgs() << "BOLT-DEBUG: register " << BC.MRI->getName(Reg)
             << " can be used by the code that " << BB.getName() << " of "
             << Function << " calls or branches to after the jump table "
             << "branch in " << SiteBB.getName() << ":\n";
      BC.printInstruction(dbgs(), Inst);
    });
  };
  SmallPtrSet<const BinaryBasicBlock *, 16> Visited;
  std::vector<const BinaryBasicBlock *> Worklist;
  auto addBlock = [&](const BinaryBasicBlock *BB) {
    if (Visited.insert(BB).second)
      Worklist.push_back(BB);
  };

  for (const BinaryBasicBlock *Succ : SiteBB.successors())
    addBlock(Succ);
  while (!Worklist.empty()) {
    const BinaryBasicBlock *BB = Worklist.back();
    Worklist.pop_back();
    // What happens to the value at the end of the block: it is replaced, or
    // execution ends, or execution continues in the blocks that follow.
    bool IsDone = false;
    const MCInst *LastInst = nullptr;
    const MCInst *PrevInst = nullptr;
    for (const MCInst &Inst : *BB) {
      if (BC.MIB->isPseudo(Inst) || BC.MIB->isNoop(Inst))
        continue;
      const MCInst *const PrevPrevInst = PrevInst;
      PrevInst = LastInst;
      LastInst = &Inst;
      if (readsRegister(Inst, Reg)) {
        LLVM_DEBUG({
          dbgs() << "BOLT-DEBUG: register " << BC.MRI->getName(Reg)
                 << " is used in " << BB->getName() << " of " << Function
                 << " after the jump table branch in " << SiteBB.getName()
                 << ":\n";
          BC.printInstruction(dbgs(), Inst);
        });
        return false;
      }
      if (definesRegister(Inst, Reg)) {
        IsDone = true;
        break;
      }
      const bool IsReturn = BC.MIB->isReturn(Inst) || BC.MIB->isTailCall(Inst);
      const bool IsCall = BC.MIB->isCall(Inst);
      // The caller of this function can read the registers that pass
      // results. The register for the address of a result in memory is not
      // one of them: what the branch leaves in the two registers is not the
      // address of memory that can be written.
      if (IsReturn && !IsCall && ResultRegs.test(Reg))
        return false;
      // The address of the code that is called, if the instruction names
      // it, or if the instructions right before it set the register
      // that it takes the address from. In the second case the call has
      // other destinations too if a branch from elsewhere leads to it.
      std::optional<uint64_t> CalleeAddress;
      bool IsOnlyCallee = true;
      const MCSymbol *Target = IsCall ? BC.MIB->getTargetSymbol(Inst) : nullptr;
      if (Target) {
        uint64_t EntryID = 0;
        const BinaryFunction *Callee =
            BC.getFunctionForSymbol(Target, &EntryID);
        if (Callee && !EntryID)
          CalleeAddress = Callee->getAddress();
        else if (ErrorOr<uint64_t> Address = BC.getSymbolValue(*Target))
          CalleeAddress = *Address;
      } else if (IsCall) {
        if (ErrorOr<const uint64_t &> Address =
                BC.MIB->tryGetAnnotationAs<uint64_t>(Inst,
                                                     CallTargetAnnotation)) {
          CalleeAddress = *Address;
          IsOnlyCallee = isDestinationSet(BC, Inst, PrevInst, PrevPrevInst);
        }
      }
      // A branch to an address in a register that ends the function goes
      // to code that is not known. So does a return to an address in a
      // register other than the link register, and one after the code gave
      // the link register a value that it did not load.
      const MCPhysReg LinkReg = BC.MRI->getRARegister();
      if ((IsReturn && IsCall && !Target && !CalleeAddress) ||
          (IsReturn && !IsCall && Inst.getNumOperands() &&
           Inst.getOperand(0).isReg() &&
           Inst.getOperand(0).getReg() != LinkReg) ||
          (!IsCall && !BC.MIB->mayLoad(Inst) &&
           definesRegister(Inst, LinkReg))) {
        reportUse(*BB, Inst);
        return false;
      }
      // A function that is called can read a register that it has to
      // preserve, if it is from an assembly source. A function that is
      // called through a pointer can take an argument in such a register:
      // there are calling conventions that pass a context in one.
      if (IsCalleeSaved && IsCall &&
          (!CalleeAddress || !IsOnlyCallee ||
           EntryValues.getFate(*CalleeAddress, Reg) == Fate::Read)) {
        reportUse(*BB, Inst);
        return false;
      }
      // The register can have its value at a landing pad too, if the
      // function that is called throws.
      if (IsCall)
        for (const BinaryBasicBlock *LP : BB->landing_pads())
          addBlock(LP);
      if (IsCall && !IsCalleeSaved) {
        // A register that a function does not have to preserve. Code that the
        // compiler generated expects no value in it that the caller left there,
        // other than an argument. A function from an assembly source can, and
        // so can the code that the compiler has moved out of functions to share
        // it: check what the code that is called does with the value. A
        // function that is called through a pointer which the code does not set
        // right before the call follows the rules for calls: it can read an
        // argument, and leaves the value of another register alone or replaces
        // it.
        Fate CalleeFate = ArgumentRegs.test(Reg) ? Fate::Read : Fate::Survives;
        // The address of the code that the instruction names is not known.
        if (Target && !CalleeAddress) {
          reportUse(*BB, Inst);
          return false;
        }
        if (CalleeAddress) {
          const Fate KnownFate = EntryValues.getFate(*CalleeAddress, Reg);
          if (IsOnlyCallee || KnownFate == Fate::Read)
            CalleeFate = KnownFate;
        }
        if (CalleeFate == Fate::Read) {
          reportUse(*BB, Inst);
          return false;
        }
        if (CalleeFate == Fate::Written) {
          IsDone = true;
          break;
        }
        // The function that is called returns to the caller of this one.
        if (IsReturn && ResultRegs.test(Reg))
          return false;
      }
      if (IsReturn) {
        // The caller expects the value that it left in the register.
        if (IsCalleeSaved)
          return false;
        IsDone = true;
        break;
      }
      // The code after a call to a function that does not return does not
      // belong to this path.
      if (IsCall && CalleeAddress && IsOnlyCallee &&
          BC.getNoReturnAnalysis().isNoReturn(*CalleeAddress)) {
        IsDone = true;
        break;
      }
    }
    if (IsDone)
      continue;
    if (BB->succ_empty()) {
      // Execution ends with a trap that the target recognizes. After anything
      // else, such as a call that is not known not to return, it could continue
      // after the function.
      if (LastInst && BC.MIB->stopsExecution(*LastInst))
        continue;
      if (IsCalleeSaved)
        return false;
      // The code that follows the function. If it returns, it returns to
      // the caller of this function.
      const Fate NextFate = EntryValues.getFate(
          Function.getAddress() + Function.getMaxSize(), Reg);
      if (NextFate == Fate::Read ||
          (NextFate == Fate::Survives && ResultRegs.test(Reg))) {
        if (LastInst)
          reportUse(*BB, *LastInst);
        return false;
      }
      continue;
    }
    for (const BinaryBasicBlock *Succ : BB->successors())
      addBlock(Succ);
  }
  return true;
}

bool JumpTableBoundsAnalysis::locateDispatch(
    BinaryBasicBlock &BB, const Site &S,
    std::vector<BinaryBasicBlock::iterator> &Insts,
    unsigned &FirstIndex) const {
  for (BinaryBasicBlock::iterator II = BB.begin(); II != BB.end(); ++II)
    if (!BC.MIB->isPseudo(*II))
      Insts.push_back(II);
  if (Insts.size() < 4)
    return false;

  // The instructions have to be in the block of the branch: then they are
  // always executed together.
  const MCPlusBuilder::JumpTableDispatch &Dispatch = S.Dispatch;
  for (unsigned Index = Insts.size() - 1, Gap = 0;
       Index >= 3 && Gap <= MaxDispatchGap; --Index, ++Gap) {
    MCPlusBuilder::JumpTableDispatch Matched;
    if (BC.MIB->matchJumpTableDispatch(*Insts[Index - 3], *Insts[Index - 2],
                                       *Insts[Index - 1], Matched)) {
      FirstIndex = Index - 3;
      return Matched.DestReg == Dispatch.DestReg &&
             Matched.ScratchReg == Dispatch.ScratchReg &&
             Matched.TableReg == Dispatch.TableReg &&
             Matched.IndexReg == Dispatch.IndexReg &&
             Matched.EntrySize == Dispatch.EntrySize;
    }
    const MCInst &Inst = *Insts[Index - 1];
    if (BC.MIB->isTerminator(Inst) || BC.MIB->isBranch(Inst) ||
        BC.MIB->isCall(Inst) || writesRegister(Inst, Dispatch.DestReg) ||
        readsRegister(Inst, Dispatch.DestReg) ||
        readsRegister(Inst, Dispatch.ScratchReg))
      return false;
  }
  return false;
}

bool JumpTableBoundsAnalysis::isTableAddressProven(
    const BinaryFunction &Function, const Site &S, const BinaryBasicBlock &BB,
    BinaryBasicBlock::const_iterator First, AddressStateCache &Cache) const {
  // The register is set on the only path to the branch, or on all paths.
  CFGPath Path(BC, BB, First);
  uint64_t Address = 0;
  switch (findTableAddress(Path, S.Dispatch.TableReg, Address)) {
  case TableAddressKind::Unknown:
    return false;
  case TableAddressKind::Known:
    return Address == S.TableAddress;
  case TableAddressKind::NotOnPath:
    return isTableAddressKnownAt(Function, S, BB, *First, Cache);
  }
  llvm_unreachable("unexpected kind of a table address");
}

void JumpTableBoundsAnalysis::checkFunction(BinaryFunction &Function,
                                            FunctionCheck &Check) {
  const std::vector<Site> &FunctionSites = Sites.find(&Function)->second;
  auto fail = [&](const Site &S, const char *Problem) {
    if (Check.Problem)
      return;
    Check.Problem = Problem;
    Check.ProblemAddress = S.BranchAddress;
  };
  AddressStateCache AddressStates;
  // The blocks that the entries of the function lead to.
  const NoReturnAnalysis::ReachedBlocksTy Reached =
      BC.getNoReturnAnalysis().findReachedBlocks(Function);

  for (BinaryBasicBlock &BB : Function) {
    MCInst *Branch = BB.getLastNonPseudoInstr();
    const uint64_t TableAddress = Branch ? BC.MIB->getJumpTable(*Branch) : 0;
    if (!TableAddress)
      continue;
    const Site *S = nullptr;
    for (const Site &FunctionSite : FunctionSites)
      if (FunctionSite.TableAddress == TableAddress)
        S = &FunctionSite;
    const JumpTable *JT = Function.getJumpTable(*Branch);
    if (!S || !JT) {
      Check.Problem = "unexpected jump table";
      break;
    }

    // Find the instructions that compute the destination.
    std::vector<BinaryBasicBlock::iterator> Insts;
    unsigned FirstIndex = 0;
    if (!locateDispatch(BB, *S, Insts, FirstIndex)) {
      fail(*S, "the instructions of the branch are not in one block");
      continue;
    }
    const MCPlusBuilder::JumpTableDispatch &Dispatch = S->Dispatch;
    const BinaryBasicBlock::iterator First = Insts[FirstIndex];

    // The checks below cover the paths to the branch that the graph has. If no
    // entry of the function leads to the branch, or only a path that continues
    // after a call that does not return, the code gets there on a path that the
    // graph does not have, with values that are not known here.
    const auto ReachedBB = Reached.find(&BB);
    if (ReachedBB == Reached.end() || ReachedBB->second) {
      fail(*S, "the entries of the function do not lead to the branch");
      continue;
    }

    if (!isTableAddressProven(Function, *S, BB, First, AddressStates)) {
      fail(*S, "the address of the table is not known on all paths");
      continue;
    }

    // If the number of entries was taken from the limit of the index, the
    // limit has to hold on all paths. If it was not, the code does not
    // compare the index with a higher number of entries.
    CFGPath Path(BC, BB, First);
    const IndexBound Bound = findIndexBound(Path, Dispatch.IndexReg);
    if (S->IsSizeFromBound &&
        (!Bound.Value || Bound.Value > S->Targets.size())) {
      fail(*S, "the limit of the index does not hold on all paths");
      continue;
    }
    if (!S->IsSizeFromBound && Bound.Compared > S->Targets.size()) {
      fail(*S, "the table ends before the limit of its index");
      continue;
    }
    // Without a limit of the index, the table is assumed to start at its
    // address and to end where what follows cannot be an entry or where another
    // table starts. The compiler generates no code that uses an entry before a
    // table or after such an end; code from an assembly source can. On request,
    // no such table is used.
    if (ThePolicy.RequireIndexBound && !S->IsSizeFromBound) {
      fail(*S, "the size of the table is not known");
      continue;
    }

    JumpTableBoundsAnalysis::Dispatch D;
    D.BB = &BB;
    for (unsigned I = 0; I < 3; ++I)
      D.Positions[I] = Insts[FirstIndex + I] - BB.begin();
    D.S = S;
    D.Table = JT->getFirstLabel();
    D.IsScratchRegWritten = false;
    for (unsigned Index = FirstIndex + 3; Index + 1 < Insts.size(); ++Index)
      D.IsScratchRegWritten |=
          definesRegister(*Insts[Index], Dispatch.ScratchReg);
    Check.Dispatches.push_back(D);
  }

  if (!Check.Problem && Check.Dispatches.size() != FunctionSites.size())
    Check.Problem = "the branch was not found";

  Check.IsProven = !Check.Problem;
  for (BinaryBasicBlock &BB : Function)
    for (MCInst &Inst : BB)
      BC.MIB->removeAnnotation(Inst, TableAddressAnnotation);
}

bool JumpTableBoundsAnalysis::confirmsInputCode(
    const BinaryFunction *Function) const {
  const auto Check = Checks.find(Function);
  return Check != Checks.end() && Check->second.IsProven &&
         !Check->second.IsEnteredInside;
}

void JumpTableBoundsAnalysis::verifyTables(
    const DenseSet<const BinaryFunction *> &EnteredInside) {
  assert(!AreTablesVerified && "the jump tables are verified once");
  AreTablesVerified = true;

  // The tables of a function are known if its control flow graph confirms what
  // analyze() assumed about them. Functions are processed in address order.
  std::vector<BinaryFunction *> Functions;
  for (const auto &FunctionSites : Sites)
    Functions.push_back(FunctionSites.first);
  llvm::sort(Functions, [](const BinaryFunction *A, const BinaryFunction *B) {
    return A->getAddress() < B->getAddress();
  });
  for (BinaryFunction *Function : Functions) {
    FunctionCheck &Check = Checks[Function];
    if (!Function->isSimple() || !Function->hasCFG())
      Check.Problem = "the function has no control flow graph";
    else
      checkFunction(*Function, Check);
    Check.IsEnteredInside = EnteredInside.count(Function);
    // A function that is skipped does not get new instructions.
    if (Function->isIgnored())
      Check.Dispatches.clear();
  }
  assert(llvm::none_of(Checks,
                       [](const auto &Check) {
                         return Check.first->isIgnored() &&
                                !Check.second.Dispatches.empty();
                       }) &&
         "instructions to replace in a function that is skipped");

  // A table that ends where another table starts relies on the address of the
  // other table. The compiler does not generate code that refers to the inside
  // of a jump table, so for its code the address that a function sets for a
  // branch is the start of a table. Use it only if the function that uses the
  // other table is known to be code and its control flow graph confirms what
  // analyze() assumed about its tables. A function without a check of its graph
  // confirms nothing: what analyze() found for it assumes the simplest flow of
  // control. Neither does a function whose code can be entered at an address
  // that is not an entry of its graph: the check covered the paths to the
  // branch that the graph has, and the code of the input has another one. Code
  // that was not generated by a compiler can refer to the inside of a table,
  // for example in instructions that are never executed, and such a function
  // passes these checks. If the caller requested only tables with a limit of
  // the index, no such table gets here. A function that fails this check no
  // longer confirms the tables that it uses, which can make other functions
  // fail: repeat until nothing changes.
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (BinaryFunction *Function : Functions) {
      const auto Check = Checks.find(Function);
      if (Check->second.Problem)
        continue;
      for (const Site &S : Sites[Function]) {
        if (!S.EndedByTable)
          continue;
        BinaryFunction *User = TableUsers.lookup(*S.EndedByTable);
        if (confirmsInputCode(User) && CodeFunctions.count(User))
          continue;
        Check->second.Problem = "the size of the table is not known";
        Check->second.ProblemAddress = S.BranchAddress;
        Check->second.IsProven = false;
        Changed = true;
        break;
      }
    }
  }
}

bool JumpTableBoundsAnalysis::getBranchTargets(
    uint64_t Address, ArrayRef<uint64_t> &Targets) const {
  assert(AreTablesVerified && "the jump tables have to be verified");
  const auto Branch = Branches.find(Address);
  if (Branch == Branches.end())
    return false;
  // Only the control flow graph of the function confirms its tables, and
  // only if it has every entry of the code that the branch is in.
  const BranchInfo &Info = Branch->second;
  const bool IsKnown = Info.HasOwnEnd && confirmsInputCode(Info.Function);
  Targets = IsKnown ? ArrayRef<uint64_t>(Info.Targets) : ArrayRef<uint64_t>();
  return true;
}

std::optional<JumpTableBoundsAnalysis::Obstacle>
JumpTableBoundsAnalysis::rewriteDispatches(BinaryFunction &Function,
                                           EntryValueAnalysis &EntryValues) {
  assert(AreTablesVerified && "the jump tables have to be verified");
  const auto CheckIt = Checks.find(&Function);
  if (CheckIt == Checks.end())
    return std::nullopt;
  FunctionCheck &Check = CheckIt->second;

  if (Check.Problem) {
    if (opts::Verbosity >= 1) {
      BC.outs() << "BOLT-INFO: cannot use the jump table of the branch";
      if (Check.ProblemAddress)
        BC.outs() << " at 0x" << Twine::utohexstr(Check.ProblemAddress);
      BC.outs() << " in " << Function << ": " << Check.Problem << '\n';
    }
    for (BinaryBasicBlock &BB : Function)
      for (MCInst &Inst : BB)
        BC.MIB->removeAnnotation(Inst, CallTargetAnnotation);
    return Obstacle::UnknownTable;
  }

  // The new instructions leave other values in the two registers that the
  // original ones use to compute the destination: the scratch register gets
  // an entry of the new table, and the destination register the new address
  // of the destination. Find out which of the two can be read by code that
  // is executed after the branch. An instruction before the branch can
  // give the scratch register a new value.
  struct Exact {
    bool Scratch;
    bool Dest;
  };
  // Code of the function in the input that can be entered after a branch of the
  // new code is not examined.
  const bool IsAlwaysExact = ThePolicy.PreserveInputValues ||
                             InteriorAddressFunctions.count(&Function);
  std::vector<Exact> Exacts;
  for (const Dispatch &D : Check.Dispatches)
    Exacts.push_back(
        {!D.IsScratchRegWritten &&
             (IsAlwaysExact ||
              !isDeadAfter(Function, *D.BB, D.S->Dispatch.ScratchReg,
                           EntryValues)),
         IsAlwaysExact || !isDeadAfter(Function, *D.BB, D.S->Dispatch.DestReg,
                                       EntryValues)});

  // The blocks that the branches go to, with their addresses in the input.
  std::vector<std::vector<std::pair<BinaryBasicBlock *, uint64_t>>>
      Destinations;
  for (const Dispatch &D : Check.Dispatches) {
    Destinations.emplace_back();
    std::vector<uint64_t> Targets(D.S->Targets);
    llvm::sort(Targets);
    Targets.erase(std::unique(Targets.begin(), Targets.end()), Targets.end());
    for (const uint64_t Target : Targets) {
      BinaryBasicBlock *TargetBB =
          Function.getBasicBlockAtOffset(Target - Function.getAddress());
      if (!TargetBB || !D.BB->isSuccessor(TargetBB)) {
        Destinations.back().clear();
        break;
      }
      Destinations.back().emplace_back(TargetBB, Target);
    }
    if (Destinations.back().size() != D.BB->succ_size()) {
      if (opts::Verbosity >= 1)
        BC.outs() << "BOLT-INFO: cannot use the jump table of the branch at 0x"
                  << Twine::utohexstr(D.S->BranchAddress) << " in " << Function
                  << ": the blocks that the branch goes to do not match the "
                  << "table\n";
      return Obstacle::UnknownTable;
    }
  }
  for (BinaryBasicBlock &BB : Function)
    for (MCInst &Inst : BB)
      BC.MIB->removeAnnotation(Inst, CallTargetAnnotation);

  // Take the destination from the table that is emitted with the function:
  // the table of the input is for the original code.
  const MCSymbol *InputAddresses = nullptr;
  for (const auto &[D, E, DispatchDestinations] :
       llvm::zip(Check.Dispatches, Exacts, Destinations)) {
    const MCPlusBuilder::JumpTableDispatch &Dispatch = D.S->Dispatch;
    BinaryBasicBlock &BB = *D.BB;
    const InstructionListType NewInsts =
        BC.MIB->createJumpTableDispatch(Dispatch, D.Table, BC.Ctx.get());
    if (!E.Scratch) {
      BB.replaceInstruction(BB.begin() + D.Positions[2], NewInsts);
      BB.eraseInstruction(BB.begin() + D.Positions[1]);
      BB.eraseInstruction(BB.begin() + D.Positions[0]);
    } else {
      // The instruction of the input that loads the entry of the table of
      // the input follows the new instructions: nothing has changed the
      // registers that it reads.
      BB.eraseInstruction(BB.begin() + D.Positions[2]);
      BB.replaceInstruction(BB.begin() + D.Positions[0], NewInsts);
    }
    if (E.Dest) {
      // The destination register has the address of the destination in the
      // input: set it on every path from the branch to a destination.
      if (!InputAddresses)
        InputAddresses = BC.registerNameAtAddress("__BOLT_abs_zero", 0, 0, 0);
      for (const auto &[TargetBB, InputAddress] : DispatchDestinations) {
        BinaryBasicBlock *EdgeBB = Function.splitEdge(&BB, TargetBB);
        InstructionListType SetAddress = BC.MIB->materializeAddress(
            InputAddresses, BC.Ctx.get(), Dispatch.DestReg, InputAddress);
        // In terms of the input, the new block is the start of the
        // destination: a profile has the edge from the branch to it as the
        // edge from the branch to the destination.
        const uint32_t Offset = InputAddress - Function.getAddress();
        EdgeBB->setOffset(Offset);
        BC.MIB->setOffset(SetAddress.back(), Offset);
        EdgeBB->addInstructions(SetAddress);
      }
    }
    if (E.Scratch || E.Dest) {
      ++Stats.NumExact;
      Stats.NumExactDest += E.Dest;
      if (opts::Verbosity >= 1) {
        BC.outs() << "BOLT-INFO: the jump table branch at 0x"
                  << Twine::utohexstr(D.S->BranchAddress) << " in " << Function
                  << " leaves the value of the input in ";
        if (E.Scratch)
          BC.outs() << BC.MRI->getName(Dispatch.ScratchReg);
        if (E.Scratch && E.Dest)
          BC.outs() << " and ";
        if (E.Dest)
          BC.outs() << BC.MRI->getName(Dispatch.DestReg);
        BC.outs() << '\n';
      }
    }
    if (D.S->IsSizeFromBound)
      ++Stats.NumSizedByBound;
  }
  ++Stats.NumFunctions;
  Stats.NumTables += Check.Dispatches.size();
  return std::nullopt;
}

void JumpTableBoundsAnalysis::printStatistics(raw_ostream &OS) const {
  if (!Stats.NumTables)
    return;
  OS << "BOLT-INFO: " << Stats.NumTables << " jump tables in "
     << Stats.NumFunctions << " functions were analyzed, the limit of the "
     << "index gives the number of entries of " << Stats.NumSizedByBound
     << " of them\n";
  if (Stats.NumExact)
    OS << "BOLT-INFO: " << Stats.NumExact << " of the jump table branches "
       << "leave the values of the input in the registers that compute the "
       << "destination, " << Stats.NumExactDest << " of them in the register "
       << "of the branch\n";
}

} // namespace bolt
} // namespace llvm
