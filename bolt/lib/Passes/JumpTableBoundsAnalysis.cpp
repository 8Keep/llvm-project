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
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/raw_ostream.h"

#define DEBUG_TYPE "bolt-jt-bounds"

namespace llvm {
namespace bolt {

namespace {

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
  // Nothing is known of a table that could not be read.
  Branches[Found.S.BranchAddress] = {Found.Problem ? std::vector<uint64_t>()
                                                   : Found.S.Targets,
                                     !Found.S.EndedByTable};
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

void JumpTableBoundsAnalysis::analyze() {
  const CodeEvidence &Evidence = BC.getCodeEvidence();
  const RawCodeHandler &RawCode = BC.getRawCodeHandler();

  CalleeSavedRegs.resize(BC.MRI->getNumRegs());
  BC.MIB->getCalleeSavedRegs(CalleeSavedRegs);

  std::vector<FoundSite> FoundSites;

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
  // suggest.
  for (FoundSite &Found : FoundSites) {
    if (Found.Problem)
      continue;
    const uint64_t TableAddress = Found.S.TableAddress;
    ++NumTableUsers[TableAddress];
    TableAddresses.push_back(TableAddress);
  }
  llvm::sort(TableAddresses);
  TableAddresses.erase(llvm::unique(TableAddresses), TableAddresses.end());

  // The tables of the functions that are skipped are not read: what was
  // found about such a function shows where the table of another function
  // could end, and nothing else.
  for (FoundSite &Found : FoundSites) {
    if (!Found.IsEmitted)
      continue;
    readTable(Found);
  }

  for (const FoundSite &Found : FoundSites) {
    recordBranch(Found);
    TableBaseSetters.insert(Found.S.Address);
  }
}

bool JumpTableBoundsAnalysis::getBranchTargets(
    uint64_t Address, ArrayRef<uint64_t> &Targets) const {
  const auto Branch = Branches.find(Address);
  if (Branch == Branches.end())
    return false;
  const BranchInfo &Info = Branch->second;
  Targets =
      Info.HasOwnEnd ? ArrayRef<uint64_t>(Info.Targets) : ArrayRef<uint64_t>();
  return true;
}

} // namespace bolt
} // namespace llvm
