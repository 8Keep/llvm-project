//===- bolt/Passes/EntryValueAnalysis.cpp - Values at entries -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/EntryValueAnalysis.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/NoReturnAnalysis.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Endian.h"
#include <optional>

#define DEBUG_TYPE "bolt-entry-values"

namespace llvm {
namespace bolt {

using InstKind = RawCodeHandler::InstKind;

namespace {

/// The maximum nesting depth of the calls and branches to other functions that
/// are followed.
constexpr unsigned MaxDepth = 32;

/// The maximum number of instructions that are examined for one query.
constexpr unsigned MaxInstructions = 1 << 16;

/// The distance in bytes before a branch to a computed address within which the
/// instruction that sets the register of the branch is searched for.
constexpr uint64_t MaxSetterDistance = 64 * 4;

/// The maximum number of moves between registers that are followed to find the
/// origin of the destination of such a branch.
constexpr unsigned MaxMoves = 4;

} // anonymous namespace

EntryValueAnalysis::EntryValueAnalysis(BinaryContext &BC,
                                       const JumpTableTargets &JumpTables,
                                       MCPhysReg SystemCallNumberReg)
    : BC(BC), JumpTables(JumpTables),
      ArgumentRegs(BC.MIB->getRegsUsedAsParams()) {
  if (const MCPhysReg Reg = BC.MIB->getIndirectResultReg())
    ArgumentRegs |= BC.MIB->getAliases(Reg);
  CalleeSavedRegs.resize(BC.MRI->getNumRegs());
  BC.MIB->getCalleeSavedRegs(CalleeSavedRegs);
  // A system call has its number in one register and its arguments in
  // others.
  SystemCallRegs = ArgumentRegs;
  SystemCallRegs |=
      BC.MIB->getAliases(SystemCallNumberReg, /*OnlySmaller=*/false);
}

EntryValueAnalysis::Fate EntryValueAnalysis::getFate(uint64_t Address,
                                                     MCPhysReg Reg) {
  const KeyTy Key(Address, Reg);
  const auto Answer = Answers.find(Key);
  if (Answer != Answers.end())
    return Answer->second;
  Query Q{MaxInstructions};
  const Fate Value = compute(Address, Reg, 0, Q).Value;
  Answers[Key] = Value;
  return Value;
}

EntryValueAnalysis::Result EntryValueAnalysis::compute(uint64_t Address,
                                                       MCPhysReg Reg,
                                                       unsigned Depth,
                                                       Query &Q) {
  const KeyTy Key(Address, Reg);
  const auto Cached = Cache.find(Key);
  if (Cached != Cache.end())
    return {Cached->second};

  const bool IsCalleeSaved = CalleeSavedRegs.test(Reg);
  // The registers that code that cannot be followed can read: a register that
  // passes an argument by the rules for calls, and a register that functions
  // preserve, in which other calling conventions pass an argument.
  const bool IsArgument = ArgumentRegs.test(Reg) || IsCalleeSaved;

  // A stub loads the address of a function of another image into a register
  // and branches there.
  if (BC.getCodeEvidence().isImportStub(Address)) {
    const Fate Value = IsArgument ? Fate::Read
                       : BC.MRI->regsOverlap(Reg, BC.MIB->getFarStubReg())
                           ? Fate::Written
                           : Fate::Survives;
    return {Cache[Key] = Value};
  }

  // Code that is not examined can read the value.
  if (Depth > MaxDepth) {
    Q.HitLimit = true;
    return {Fate::Read};
  }
  // The code leads back to itself. What it does with the value is found where
  // it is being examined.
  if (!InProgress.insert(Key).second)
    return {Fate::Survives, /*IsTentative=*/true};

  bool IsTentative = false;
  auto finish = [&](Fate Value) -> Result {
    InProgress.erase(Key);
    // A result is cached if no limit was hit and it does not depend on code
    // that is still being examined; at the outermost level it never depends on
    // such code.
    if (!Q.HitLimit && (Depth == 0 || !IsTentative))
      Cache[Key] = Value;
    return {Value, IsTentative && Depth != 0};
  };

  ErrorOr<BinarySection &> Section = BC.getSectionForAddress(Address);
  const BinaryFunction *Function =
      Section && Section->isText()
          ? BC.getBinaryFunctionContainingAddress(Address)
          : nullptr;
  if (!Function || Function->getSize() % 4 ||
      (Address - Function->getAddress()) % 4 ||
      Address >= Function->getAddress() + Function->getSize())
    return finish(Fate::Read);

  // If a function that this code calls throws, a register that functions
  // preserve has its value at the landing pads of the code. They are not
  // examined.
  if (IsCalleeSaved && Function->getLSDAAddress())
    return finish(Fate::Read);

  const uint64_t BeginAddress = Function->getAddress();
  const uint64_t EndAddress = BeginAddress + Function->getSize();
  const StringRef Contents = Section->getContents();
  const char *Code = Contents.data() + (BeginAddress - Section->getAddress());
  const BitVector &Aliases = BC.MIB->getAliases(Reg, /*OnlySmaller=*/false);
  const RawCodeHandler &RawCode = BC.getRawCodeHandler();
  auto getWord = [&](uint64_t InsnAddress) {
    return support::endian::read32le(Code + (InsnAddress - BeginAddress));
  };

  auto decodeAt = [&](MCInst &Inst, uint64_t InsnAddress) {
    uint64_t Size;
    return InsnAddress >= BeginAddress && InsnAddress < EndAddress &&
           BC.DisAsm->getInstruction(
               Inst, Size,
               ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(Code) +
                                     (InsnAddress - BeginAddress),
                                 4),
               InsnAddress, nulls());
  };

  // The instructions at \p At set a register to an address and branch to
  // it or call it: `adr`, or `adrp` and `add`, then an optional `nop`, and
  // `br` or `blr` with the same register. \p First is the first of them.
  struct SetBranch {
    uint64_t Target;
    /// The address of the branch or call.
    uint64_t Address;
    bool IsCall;
  };
  auto getSetBranch = [&](const MCInst &First,
                          uint64_t At) -> std::optional<SetBranch> {
    MCPhysReg SetReg = 0;
    uint64_t Target = 0;
    bool UsesPrevInst = false;
    uint64_t Next = At + 4;
    MCInst Second;
    if (!BC.MIB->matchAddressMaterialization(nullptr, First, At, SetReg, Target,
                                             UsesPrevInst)) {
      if (!decodeAt(Second, Next) ||
          !BC.MIB->matchAddressMaterialization(&First, Second, Next, SetReg,
                                               Target, UsesPrevInst))
        return std::nullopt;
      Next += 4;
    }
    // nop
    if (Next < EndAddress &&
        RawCode.classify(getWord(Next)).Kind == InstKind::NoOp)
      Next += 4;
    if (Next >= EndAddress)
      return std::nullopt;
    // br and blr
    const RawCodeHandler::InstInfo Branch = RawCode.classify(getWord(Next));
    const bool IsCall = Branch.Kind == InstKind::IndirectCall;
    if ((!IsCall && Branch.Kind != InstKind::IndirectBranch) ||
        Branch.Reg != BC.MRI->getEncodingValue(SetReg))
      return std::nullopt;
    return SetBranch{Target, Next, IsCall};
  };

  // Return true if the register that the branch \p Branch at \p At takes
  // its destination from has a value that the code did not compute: the
  // instructions before the branch do not write the register up to the
  // start of the function, or the last one that does loads it with a
  // constant offset. Moves between registers are followed.
  auto isPointerOfCaller = [&](const MCInst &Branch, uint64_t At) {
    if (!Branch.getNumOperands() || !Branch.getOperand(0).isReg())
      return false;
    MCPhysReg Source = Branch.getOperand(0).getReg();
    BitVector Written(BC.MRI->getNumRegs());
    for (unsigned NumMoves = 0; NumMoves <= MaxMoves; ++NumMoves) {
      const BitVector &SourceAliases =
          BC.MIB->getAliases(Source, /*OnlySmaller=*/false);
      const uint64_t First = At - BeginAddress > MaxSetterDistance
                                 ? At - MaxSetterDistance
                                 : BeginAddress;
      MCInst Setter;
      bool IsFound = false;
      while (At > First) {
        At -= 4;
        if (!decodeAt(Setter, At))
          return false;
        Written.reset();
        BC.MIB->getWrittenRegs(Setter, Written);
        if (Written.anyCommon(SourceAliases)) {
          IsFound = true;
          break;
        }
      }
      if (!IsFound)
        return At == BeginAddress;
      // A load, other than one with a register as the offset.
      if (BC.MIB->mayLoad(Setter))
        return !RawCode.hasRegisterOffset(getWord(At));
      MCPhysReg From, To;
      if (!BC.MIB->isRegToRegMove(Setter, From, To) || To != Source)
        return false;
      Source = From;
    }
    return false;
  };

  // An instruction at \p InsnAddress can read the value.
  auto read = [&](uint64_t InsnAddress) -> Result {
    LLVM_DEBUG(dbgs() << "BOLT-DEBUG: the code at 0x"
                      << Twine::utohexstr(Address) << " can read the value of "
                      << BC.MRI->getName(Reg)
                      << " that it is entered with, at 0x"
                      << Twine::utohexstr(InsnAddress) << '\n');
    return finish(Fate::Read);
  };

  bool CanSurvive = false;
  BitVector IsVisited((EndAddress - BeginAddress) / 4);
  BitVector Regs(BC.MRI->getNumRegs());
  SmallVector<uint64_t, 16> Worklist{Address};
  // Return what the code at an address outside of the function does with the
  // value.
  auto follow = [&](uint64_t Target) {
    const Result R = compute(Target, Reg, Depth + 1, Q);
    LLVM_DEBUG(if (R.Value == Fate::Read) dbgs()
               << "BOLT-DEBUG:   which the code at 0x"
               << Twine::utohexstr(Address) << " calls or branches to\n");
    IsTentative |= R.IsTentative;
    return R.Value;
  };
  while (!Worklist.empty()) {
    for (uint64_t InsnAddress = Worklist.pop_back_val();; InsnAddress += 4) {
      // Execution continues with what follows the function.
      if (InsnAddress >= EndAddress) {
        const Fate Next = follow(BeginAddress + Function->getMaxSize());
        if (Next == Fate::Read)
          return finish(Fate::Read);
        CanSurvive |= Next == Fate::Survives;
        break;
      }
      const uint64_t Index = (InsnAddress - BeginAddress) / 4;
      if (IsVisited.test(Index))
        break;
      IsVisited.set(Index);
      if (!Q.Budget) {
        Q.HitLimit = true;
        return finish(Fate::Read);
      }
      --Q.Budget;

      MCInst Inst;
      uint64_t Size;
      if (!BC.DisAsm->getInstruction(
              Inst, Size,
              ArrayRef<uint8_t>(
                  reinterpret_cast<const uint8_t *>(Code) + Index * 4, 4),
              InsnAddress, nulls()))
        return read(InsnAddress);
      const RawCodeHandler::InstInfo Info =
          RawCode.classify(getWord(InsnAddress));

      // svc, hvc and smc.
      if ((Info.Kind == InstKind::SystemCall ||
           Info.Kind == InstKind::HypervisorCall) &&
          SystemCallRegs.test(Reg))
        return read(InsnAddress);
      Regs.reset();
      BC.MIB->getUsedRegs(Inst, Regs);
      // This includes the instruction that saves a register which the function
      // has to preserve: it cannot be distinguished from one that stores the
      // value for another purpose, for example as an argument of a call.
      if (Regs.anyCommon(Aliases))
        return read(InsnAddress);
      Regs.reset();
      BC.MIB->getWrittenRegs(Inst, Regs);
      if (Regs.anyCommon(Aliases))
        break;
      // The code forms an address inside a function, other than for a jump
      // table: code that is entered there is not examined.
      if (Info.Kind == InstKind::Address &&
          !JumpTables.isTableBase(InsnAddress)) {
        MCPhysReg SetReg = 0;
        uint64_t Target = 0;
        bool UsesPrevInst = false;
        MCInst Second;
        bool IsSet = BC.MIB->matchAddressMaterialization(
            nullptr, Inst, InsnAddress, SetReg, Target, UsesPrevInst);
        if (!IsSet && decodeAt(Second, InsnAddress + 4))
          IsSet = BC.MIB->matchAddressMaterialization(
              &Inst, Second, InsnAddress + 4, SetReg, Target, UsesPrevInst);
        if (IsSet) {
          ErrorOr<BinarySection &> TargetSection =
              BC.getSectionForAddress(Target);
          if (TargetSection && TargetSection->isText() &&
              !BC.getBinaryFunctionAtAddress(Target))
            return read(InsnAddress);
        }
      }
      // The code changes the address that it returns to, other than by a call
      // or by loading it: where it continues from there is not known.
      if (Regs.test(BC.MRI->getRARegister()) && !BC.MIB->isCall(Inst) &&
          !BC.MIB->mayLoad(Inst))
        return read(InsnAddress);

      auto isInside = [&](uint64_t Target) {
        return Target >= BeginAddress && Target < EndAddress;
      };
      // Continue at the destination of a branch that ends the path. Return
      // false if the code there can read the value.
      auto branchTo = [&](uint64_t Target) {
        if (isInside(Target)) {
          Worklist.push_back(Target);
          return true;
        }
        const Fate Other = follow(Target);
        CanSurvive |= Other == Fate::Survives;
        return Other != Fate::Read;
      };
      // A call to the code at an address. Return std::nullopt if that code can
      // read the value, true if execution can continue after the call with the
      // value in the register, and false if it cannot.
      auto call = [&](uint64_t Target) -> std::optional<bool> {
        const Fate Other = follow(Target);
        if (Other == Fate::Read)
          return std::nullopt;
        // The code after a call that does not return is reached in another way.
        if (BC.getNoReturnAnalysis().isNoReturn(Target))
          return false;
        // A function that is called returns with the value that a register
        // which it has to preserve had when it was called.
        return Other == Fate::Survives || IsCalleeSaved;
      };
      // An address that is set and branched to, like the code that a linker
      // inserts for a branch that does not reach its target: `adrp x16, page;
      // add x16, x16, #offset; br x16`, or that is set and called. Code that
      // enters these instructions after the first one finds a branch or a call
      // about which nothing is known.
      if (Info.Kind == InstKind::Address) {
        if (const std::optional<SetBranch> Set =
                getSetBranch(Inst, InsnAddress)) {
          if (!Set->IsCall) {
            if (!branchTo(Set->Target))
              return finish(Fate::Read);
            break;
          }
          const std::optional<bool> ContinuesAfterCall = call(Set->Target);
          if (!ContinuesAfterCall)
            return finish(Fate::Read);
          if (!*ContinuesAfterCall)
            break;
          InsnAddress = Set->Address;
          continue;
        }
      }
      // b and bl.
      if (Info.Kind == InstKind::Branch || Info.Kind == InstKind::Call) {
        const uint64_t Target = *Info.getDirectTarget(InsnAddress);
        const bool IsCall = Info.Kind == InstKind::Call;
        if (!IsCall) {
          if (!branchTo(Target))
            return finish(Fate::Read);
          break;
        }
        const std::optional<bool> ContinuesAfterCall = call(Target);
        if (!ContinuesAfterCall)
          return finish(Fate::Read);
        if (*ContinuesAfterCall)
          continue;
        break;
      }
      // b.cond, cbz and cbnz, tbz and tbnz.
      if (Info.isConditionalBranch()) {
        const uint64_t Target = *Info.getDirectTarget(InsnAddress);
        if (isInside(Target)) {
          Worklist.push_back(Target);
          continue;
        }
        const Fate Other = follow(Target);
        if (Other == Fate::Read)
          return finish(Fate::Read);
        CanSurvive |= Other == Fate::Survives;
        continue;
      }
      // brk and udf end the execution. A debugger can continue after the brk of
      // a breakpoint in the source, `brk #0xf000`.
      if (Info.isTrap())
        break;
      if (BC.MIB->isReturn(Inst)) {
        // `ret` with a register other than the link register is a branch to
        // an address that the code computed.
        if (Info.Kind == InstKind::Return &&
            Info.Reg != BC.MRI->getEncodingValue(BC.MRI->getRARegister()))
          return read(InsnAddress);
        CanSurvive = true;
        break;
      }
      if (BC.MIB->isIndirectBranch(Inst)) {
        // A branch to an entry of a jump table.
        ArrayRef<uint64_t> Targets;
        if (JumpTables.getBranchTargets(InsnAddress, Targets)) {
          if (Targets.empty())
            return read(InsnAddress);
          for (const uint64_t Target : Targets)
            if (!branchTo(Target))
              return finish(Fate::Read);
          break;
        }
        // Any other branch of this kind is treated as a call that ends the
        // function if it goes to an address that the code got from elsewhere:
        // its register has the value that the code was entered with, or it was
        // loaded from memory with an offset that is not in a register. If the
        // code computed the address, or loaded it with an offset in a register,
        // like an entry of a table, the branch can go to code that reads the
        // value.
        if (!isPointerOfCaller(Inst, InsnAddress))
          return read(InsnAddress);
        // Any other branch of this kind is treated as a call that ends the
        // function.
        if (IsArgument)
          return read(InsnAddress);
        CanSurvive = true;
        break;
      }
      if (BC.MIB->isIndirectCall(Inst)) {
        if (IsArgument)
          return read(InsnAddress);
        continue;
      }
      // A branch that is none of the above: its destination is not known.
      if (BC.MIB->isBranch(Inst) || BC.MIB->isCall(Inst))
        return read(InsnAddress);
    }
  }
  return finish(CanSurvive ? Fate::Survives : Fate::Written);
}

} // namespace bolt
} // namespace llvm
