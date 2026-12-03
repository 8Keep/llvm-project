//===- bolt/Passes/FarStubSafety.cpp - Safety of far stubs ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/FarStubSafety.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Core/NoReturnAnalysis.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/Support/Endian.h"

namespace llvm {
namespace bolt {

using InstKind = RawCodeHandler::InstKind;

FarStubSafety::FarStubSafety(BinaryContext &BC, IndirectTargets Targets,
                             MCPhysReg SystemCallNumberReg)
    : BC(BC), RawCode(BC.getRawCodeHandler()),
      ScratchRegEncoding(BC.MRI->getEncodingValue(BC.MIB->getFarStubReg())),
      LinkRegEncoding(BC.MRI->getEncodingValue(BC.MRI->getRARegister())),
      Targets(Targets), SystemCallReadsScratchReg(BC.MRI->regsOverlap(
                            SystemCallNumberReg, BC.MIB->getFarStubReg())) {}

unsigned FarStubSafety::decodeScratchRegUse(uint32_t Word,
                                            uint64_t Address) const {
  // An instruction that makes the one after it read the register. The
  // word after the last word of a section is not known.
  if (RawCode.readsFarStubRegWithNext(Word, std::nullopt)) {
    std::optional<uint32_t> Next;
    ErrorOr<BinarySection &> Section = BC.getSectionForAddress(Address);
    if (Section && Section->hasSectionRef()) {
      const StringRef Contents = Section->getContents();
      const uint64_t Offset = Address + 4 - Section->getAddress();
      if (Offset + 4 <= Contents.size())
        Next = support::endian::read32le(Contents.data() + Offset);
    }
    if (RawCode.readsFarStubRegWithNext(Word, Next))
      return 1;
  }
  uint8_t Bytes[4];
  support::endian::write32le(Bytes, Word);
  MCInst Inst;
  uint64_t Size;
  if (!BC.DisAsm->getInstruction(Inst, Size, Bytes, Address, nulls()))
    return 1;
  const BitVector &StubRegs =
      BC.MIB->getAliases(BC.MIB->getFarStubReg(), /*OnlySmaller=*/false);
  BitVector Regs(BC.MRI->getNumRegs());
  BC.MIB->getUsedRegs(Inst, Regs);
  if (Regs.anyCommon(StubRegs))
    return 1;
  Regs.reset();
  BC.MIB->getWrittenRegs(Inst, Regs);
  return Regs.anyCommon(StubRegs) ? 2 : 0;
}

bool FarStubSafety::writesScratchRegFirst(uint64_t Address) {
  auto [It, IsNew] = ScratchRegWriters.try_emplace(Address, false);
  if (!IsNew)
    return It->second;
  uint64_t PC = Address;
  for (unsigned I = 0; I < 32; ++I) {
    ErrorOr<BinarySection &> Section = BC.getSectionForAddress(PC);
    if (!Section || !Section->isText() || !Section->hasSectionRef())
      return false;
    const StringRef Contents = Section->getContents();
    const uint64_t Offset = PC - Section->getAddress();
    if (Offset % 4 || Offset + 4 > Contents.size())
      return false;
    const uint32_t Word = support::endian::read32le(Contents.data() + Offset);
    const RawCodeHandler::InstInfo Info = classify(Word);
    const unsigned Use = getScratchRegUse(Word, Info, PC);
    if (Use)
      return ScratchRegWriters[Address] = Use == 2;
    // A branch leads to the code that decides: a thunk that the linker
    // inserted, or a stub that ends in a branch to another stub.
    if (Info.Kind == InstKind::Branch) {
      PC = *Info.getDirectTarget(PC);
      continue;
    }
    if (Info.isControlTransfer())
      return false;
    PC += 4;
  }
  return false;
}

const FarStubSafety::ScratchRegSummary &
FarStubSafety::getScratchRegSummary(uint64_t Address) {
  auto It = ScratchRegSummaries.find(Address);
  if (It != ScratchRegSummaries.end())
    return It->second;

  ScratchRegSummary Summary;
  auto set = [&]() -> const ScratchRegSummary & {
    return ScratchRegSummaries[Address] = std::move(Summary);
  };

  // Code that writes the register before anything else: a stub for a
  // function of another image, for one.
  if (writesScratchRegFirst(Address))
    return set();
  ErrorOr<BinarySection &> Section = BC.getSectionForAddress(Address);
  const BinaryFunction *Function =
      Section && Section->isText() && Section->hasSectionRef()
          ? BC.getBinaryFunctionContainingAddress(Address)
          : nullptr;
  if (!Function || Function->getSize() % 4 ||
      (Address - Function->getAddress()) % 4 ||
      Function->getOriginSection() != &*Section) {
    Summary.ReadsEntryValue = true;
    return set();
  }

  const uint64_t Start = Function->getAddress();
  const char *Code =
      Section->getContents().data() + (Start - Section->getAddress());
  const uint64_t NumInstructions = Function->getSize() / 4;
  // Follow the code from the address for as long as the register has the
  // value it had there.
  DenseSet<uint64_t> Visited;
  SmallVector<uint64_t, 16> Worklist{(Address - Start) / 4};
  // Code that writes the register first does not see the value.
  auto addTarget = [&](uint64_t Target) {
    if (Target >= Start && Target < Start + Function->getSize())
      Worklist.push_back((Target - Start) / 4);
    else if (!writesScratchRegFirst(Target) &&
             !llvm::is_contained(Summary.Targets, Target))
      Summary.Targets.push_back(Target);
  };
  while (!Worklist.empty() && !Summary.ReadsEntryValue) {
    uint64_t I = Worklist.pop_back_val();
    for (;; ++I) {
      // Execution continues with what follows the function.
      if (I == NumInstructions) {
        addTarget(Start + Function->getMaxSize());
        break;
      }
      if (!Visited.insert(I).second)
        break;
      const uint64_t PC = Start + I * 4;
      const uint32_t Word = support::endian::read32le(Code + I * 4);
      const RawCodeHandler::InstInfo Info = classify(Word);
      const unsigned Use = getScratchRegUse(Word, Info, PC);
      if (Use == 1) {
        Summary.ReadsEntryValue = true;
        Summary.ReadAddress = PC;
        break;
      }
      if (Use == 2)
        break;
      if (!Info.isControlTransfer())
        continue;
      if (const auto Target = Info.getDirectTarget(PC)) {
        const bool IsCall = Info.Kind == InstKind::Call;
        const bool IsBranch = Info.Kind == InstKind::Branch;
        // The register no longer has the value after a call to code that writes
        // it first. The code after a call that does not return is reached in
        // another way.
        if (IsCall && writesScratchRegFirst(*Target))
          break;
        addTarget(*Target);
        if (IsBranch ||
            (IsCall && BC.getNoReturnAnalysis().isNoReturn(*Target)))
          break;
        continue;
      }
      // A call, a return or a branch through a register. A return through the
      // link register ends the path. The destination of a call or of another
      // branch is not known: a function that is called through a pointer, an
      // entry of the table of a switch, a call that ends the function.
      // Compilers do not keep a value in the register from the entry of a
      // function to there. Assembly sources can: the caller of the analysis
      // chooses what the code is assumed to do with the value.
      if (Info.isIndirect()) {
        const bool IsCall = Info.hasIndirectCallOpcode();
        const bool IsReturn =
            (Info.Kind == InstKind::Return && Info.Reg == LinkRegEncoding) ||
            Info.Kind == InstKind::AuthReturn;
        const bool MayRead =
            IsCall ? Targets == IndirectTargets::AllMayRead
                   : !IsReturn && Targets != IndirectTargets::KeepCallRules;
        if (MayRead) {
          Summary.ReadsEntryValue = true;
          Summary.ReadAddress = PC;
          break;
        }
        if (IsCall)
          continue;
        break;
      }
      // A trap ends a path.
      if (Info.isTrap())
        break;
      // A branch that is not followed here.
      Summary.ReadsEntryValue = true;
      Summary.ReadAddress = PC;
      break;
    }
  }
  return set();
}

uint64_t FarStubSafety::getMaxNewCodeSize(const BinaryFunction &Function) {
  // The copies of constants follow the code of each fragment, each aligned
  // to its size.
  uint64_t LiteralSize = 0;
  for (const FunctionFragment &FF : Function.getLayout().fragments())
    for (const BinaryFunction::LiteralCopy *Literal :
         Function.getLiteralCopies(FF))
      LiteralSize += 2 * Literal->Size;
  return Function.estimateSize() * 2 + Function.estimateConstantIslandSize() +
         LiteralSize + 256 + Function.getMaxAlignmentBytes() +
         Function.getMaxColdAlignmentBytes();
}

uint64_t
FarStubSafety::getMaxNewCodeSizeWithStubs(const BinaryFunction &Function) {
  const BinaryContext &BC = Function.getBinaryContext();
  uint64_t Size = getMaxNewCodeSize(Function);
  for (const BinaryBasicBlock &BB : Function.blocks()) {
    // A branch to the block that follows in the input, with its stub of
    // three instructions, and the padding before a block that is
    // aligned.
    Size += 16 + (BB.getAlignment() > 1 ? BB.getAlignment() : 0);
    // A call that does not reach its target takes three instructions, and
    // so does the stub of a branch. The bound for code that reaches its
    // targets has two instructions for every instruction.
    for (const MCInst &Inst : BB)
      if (BC.MIB->isBranch(Inst) || BC.MIB->isCall(Inst))
        Size += 8;
  }
  return alignTo(Size, 4);
}

bool FarStubSafety::mayNeedFarStubs(uint64_t NewCodeAddress,
                                    uint64_t MaxNewCodeSize) const {
  // No branch needs a stub if the image and the new code are in the reach of
  // a branch.
  uint64_t LowestAddress = NewCodeAddress;
  for (const BinarySection &Section : BC.textSections())
    if (Section.hasSectionRef())
      LowestAddress = std::min(LowestAddress, Section.getAddress());
  return NewCodeAddress + MaxNewCodeSize - LowestAddress >
         RawCode.getBranchRange().Backward;
}

std::vector<std::pair<BinaryFunction *, FarStubSafety::ScratchRegReader>>
FarStubSafety::findUnsafeFarBranches() {
  struct Candidate {
    BinaryFunction *Function{nullptr};
    /// The code outside of the function that it branches to without a call.
    SmallVector<uint64_t, 4> Targets;
    /// True if such code cannot be determined.
    bool HasUnknownTarget{false};
  };
  std::vector<Candidate> Candidates;
  for (BinaryFunction *Function : BC.getOutputBinaryFunctions()) {
    if (!BC.shouldEmit(*Function) || Function->isInjected())
      continue;
    Candidate C;
    C.Function = Function;
    // The address of the code outside of the function that an instruction
    // branches to or calls. 0 if it has no such target, 1 if it is not known.
    auto getOutsideTarget = [&](const MCInst &Inst) -> uint64_t {
      if (!BC.MIB->isCall(Inst) && !BC.MIB->isBranch(Inst))
        return 0;
      const MCSymbol *Target = BC.MIB->getTargetSymbol(Inst);
      if (!Target || Function->getBasicBlockForLabel(Target))
        return 0;
      uint64_t EntryID = 0;
      const BinaryFunction *Callee = BC.getFunctionForSymbol(Target, &EntryID);
      // Code that BOLT created reads the register only after it has written
      // it.
      if (Callee == Function || (Callee && Callee->isInjected()))
        return 0;
      if (Callee && !EntryID)
        return Callee->getAddress();
      ErrorOr<uint64_t> Address = BC.getSymbolValue(*Target);
      return Address ? *Address : 1;
    };
    for (const BinaryBasicBlock &BB : *Function) {
      for (const MCInst &Inst : BB) {
        if (BC.MIB->isPseudo(Inst))
          continue;
        const uint64_t Address = getOutsideTarget(Inst);
        if (!Address)
          continue;
        if (BC.MIB->isCall(Inst) && !BC.MIB->isTailCall(Inst)) {
          // After a call that does not return BOLT has put a branch to the
          // code that follows the function.
          if (Address != 1 && BC.getNoReturnAnalysis().isNoReturn(Address))
            break;
          continue;
        }
        if (Address == 1)
          C.HasUnknownTarget = true;
        else if (!llvm::is_contained(C.Targets, Address))
          C.Targets.push_back(Address);
      }
    }
    if (C.HasUnknownTarget || !C.Targets.empty())
      Candidates.push_back(std::move(C));
  }

  // The register also has another value when such a function returns. That
  // matters to a caller that has a value in the register while it calls the
  // function, or while it calls code that leads to the function without a call:
  // a function that branches to it or that continues into it. The calls and the
  // branches are those of all the code of the image. An address inside a
  // function stands for the function, and a function that was folded stands for
  // the one that has its code now.
  DenseMap<uint64_t, uint64_t> Owners;
  auto getOwner = [&](uint64_t Address) {
    auto [It, IsNew] = Owners.try_emplace(Address, Address);
    if (!IsNew)
      return It->second;
    const BinaryFunction *Function = BC.getBinaryFunctionContainingAddress(
        Address, /*CheckPastEnd=*/false, /*UseMaxSize=*/true);
    while (Function && Function->isFolded())
      Function = Function->getFoldedIntoFunction();
    if (Function)
      It->second = Function->getAddress();
    return It->second;
  };
  DenseMap<uint64_t, SmallVector<uint64_t, 2>> TailCallers;
  auto addTailCaller = [&](uint64_t Target, uint64_t Source) {
    const uint64_t Owner = getOwner(Source);
    SmallVector<uint64_t, 2> &Callers = TailCallers[getOwner(Target)];
    if (Callers.empty() || Callers.back() != Owner)
      Callers.push_back(Owner);
  };
  // The targets of the calls and the addresses that they return to.
  std::vector<std::pair<uint64_t, uint64_t>> Calls;
  const std::map<uint64_t, BinaryFunction> &AllFunctions =
      BC.getBinaryFunctions();
  for (const BinarySection &Section : BC.textSections()) {
    if (!Section.hasSectionRef())
      continue;
    const StringRef Contents = Section.getContents();
    const uint64_t SectionAddress = Section.getAddress();
    auto Next = AllFunctions.lower_bound(SectionAddress);
    // The code of the function that contains the address.
    uint64_t Start = 0, End = 0;
    for (uint64_t Offset = alignTo(SectionAddress, 4) - SectionAddress;
         Offset + 4 <= Contents.size(); Offset += 4) {
      const uint64_t PC = SectionAddress + Offset;
      while (Next != AllFunctions.end() && Next->first <= PC) {
        Start = Next->first;
        End = Start + Next->second.getSize();
        ++Next;
      }
      const RawCodeHandler::InstInfo Info =
          RawCode.classify(support::endian::read32le(Contents.data() + Offset));
      const auto Target = Info.getDirectTarget(PC);
      if (!Target)
        continue;
      if (Info.Kind == InstKind::Call)
        Calls.emplace_back(*Target, PC + 4);
      else if (PC < End && (*Target < Start || *Target >= End))
        addTailCaller(*Target, Start);
    }
  }
  // A function without an instruction that ends it continues into what
  // follows it.
  for (const auto &[Address, Function] : AllFunctions) {
    const BinarySection *Section = Function.getOriginSection();
    const uint64_t Size = alignDown(Function.getSize(), 4);
    if (!Section || !Section->hasSectionRef() || Size < 4 ||
        Address + Size > Section->getEndAddress())
      continue;
    const uint64_t Last = Address + Size - 4;
    const RawCodeHandler::InstInfo Info =
        RawCode.classify(support::endian::read32le(
            Section->getContents().data() + (Last - Section->getAddress())));
    if (Info.isEndOfExecution())
      continue;
    if (Info.Kind == InstKind::Call &&
        BC.getNoReturnAnalysis().isNoReturn(*Info.getDirectTarget(Last)))
      continue;
    addTailCaller(Address + Function.getMaxSize(), Address);
  }

  // The functions whose return can have the changed value: the ones with
  // such a branch, and the ones that lead to them without a call.
  DenseSet<uint64_t> Changers;
  DenseMap<uint64_t, SmallVector<uint64_t, 2>> TailCallees;
  std::vector<uint64_t> Worklist;
  for (const Candidate &C : Candidates)
    Worklist.push_back(C.Function->getAddress());
  while (!Worklist.empty()) {
    const uint64_t Address = Worklist.back();
    Worklist.pop_back();
    if (!Changers.insert(Address).second)
      continue;
    auto It = TailCallers.find(Address);
    if (It == TailCallers.end())
      continue;
    for (const uint64_t Caller : It->second) {
      TailCallees[Caller].push_back(Address);
      Worklist.push_back(Caller);
    }
  }
  DenseMap<uint64_t, SmallVector<uint64_t, 2>> ReturnSites;
  for (const auto &[Target, ReturnAddress] : Calls) {
    const uint64_t Callee = getOwner(Target);
    if (Changers.count(Callee) && !BC.getNoReturnAnalysis().isNoReturn(Target))
      ReturnSites[Callee].push_back(ReturnAddress);
  }

  // The code that can read the value that the register has when the code is
  // entered, itself or in the code that it passes the value on to.
  DenseMap<uint64_t, SmallVector<uint64_t, 2>> Sources;
  DenseSet<uint64_t> Seen;
  std::vector<uint64_t> Readers;
  for (const Candidate &C : Candidates)
    Worklist.insert(Worklist.end(), C.Targets.begin(), C.Targets.end());
  for (const auto &[Callee, Sites] : ReturnSites)
    Worklist.insert(Worklist.end(), Sites.begin(), Sites.end());
  while (!Worklist.empty()) {
    const uint64_t Address = Worklist.back();
    Worklist.pop_back();
    if (!Seen.insert(Address).second)
      continue;
    const ScratchRegSummary &Summary = getScratchRegSummary(Address);
    if (Summary.ReadsEntryValue) {
      Readers.push_back(Address);
      if (opts::Verbosity >= 2) {
        const BinaryFunction *Reader = BC.getBinaryFunctionAtAddress(Address);
        BC.outs() << "BOLT-INFO: code at 0x" << Twine::utohexstr(Address)
                  << (Reader ? " (" + Reader->getPrintName() + ")" : "")
                  << " can read the value that x16 has there";
        if (Summary.ReadAddress)
          BC.outs() << ", at 0x" << Twine::utohexstr(Summary.ReadAddress);
        BC.outs() << '\n';
      }
    }
    for (const uint64_t Target : Summary.Targets) {
      Sources[Target].push_back(Address);
      Worklist.push_back(Target);
    }
  }
  DenseSet<uint64_t> MayRead;
  Worklist = std::move(Readers);
  while (!Worklist.empty()) {
    const uint64_t Address = Worklist.back();
    Worklist.pop_back();
    if (!MayRead.insert(Address).second)
      continue;
    auto It = Sources.find(Address);
    if (It != Sources.end())
      Worklist.insert(Worklist.end(), It->second.begin(), It->second.end());
  }

  // The functions with a caller that can read the register after the call.
  DenseMap<uint64_t, uint64_t> ReadAfterReturn;
  Worklist.clear();
  for (const auto &[Callee, Sites] : ReturnSites) {
    const auto *Site = llvm::find_if(
        Sites, [&](uint64_t Address) { return MayRead.count(Address); });
    if (Site == Sites.end())
      continue;
    ReadAfterReturn[Callee] = *Site;
    Worklist.push_back(Callee);
  }
  while (!Worklist.empty()) {
    const uint64_t Address = Worklist.back();
    Worklist.pop_back();
    auto It = TailCallees.find(Address);
    if (It == TailCallees.end())
      continue;
    const uint64_t Site = ReadAfterReturn.lookup(Address);
    for (const uint64_t Callee : It->second)
      if (ReadAfterReturn.try_emplace(Callee, Site).second)
        Worklist.push_back(Callee);
  }

  std::vector<std::pair<BinaryFunction *, ScratchRegReader>> Functions;
  for (const Candidate &C : Candidates) {
    const auto *Reader = llvm::find_if(
        C.Targets, [&](uint64_t Address) { return MayRead.count(Address); });
    auto Site = ReadAfterReturn.find(C.Function->getAddress());
    const bool BranchesToReader =
        C.HasUnknownTarget || Reader != C.Targets.end();
    if (!BranchesToReader && Site == ReadAfterReturn.end())
      continue;
    Functions.emplace_back(C.Function, BranchesToReader
                                           ? ScratchRegReader::BranchTarget
                                           : ScratchRegReader::Caller);
    if (opts::Verbosity >= 2) {
      BC.outs() << "BOLT-INFO: " << *C.Function << ": ";
      if (C.HasUnknownTarget)
        BC.outs() << "branch to an address inside other code";
      else if (BranchesToReader)
        BC.outs() << "branch to 0x" << Twine::utohexstr(*Reader)
                  << ", which can read x16";
      else
        BC.outs() << "the code at 0x" << Twine::utohexstr(Site->second)
                  << ", after a call, can read x16";
      BC.outs() << '\n';
    }
  }
  return Functions;
}

} // namespace bolt
} // namespace llvm
