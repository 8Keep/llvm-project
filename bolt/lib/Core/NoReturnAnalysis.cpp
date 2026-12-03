//===- bolt/Core/NoReturnAnalysis.cpp - Calls that do not return ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/NoReturnAnalysis.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/Endian.h"
#include <optional>

namespace llvm {
namespace bolt {

using InstKind = RawCodeHandler::InstKind;

void NoReturnAnalysis::setSystemNoReturnFunctions(ArrayRef<StringRef> Names) {
  assert(NoReturnAddresses.empty() &&
         "the names must be set before the analysis is queried");
  SystemNoReturnFunctions.clear();
  for (const StringRef Name : Names)
    SystemNoReturnFunctions.insert(Name);
}

NoReturnAnalysis::NoReturnSummary
NoReturnAnalysis::getNoReturnSummary(uint64_t Address) const {
  NoReturnSummary Summary;
  const CodeEvidence &Evidence = BC.getCodeEvidence();
  if (Evidence.isImportStub(Address)) {
    const BinaryData *Stub = BC.getBinaryDataAtAddress(Address);
    if (!Stub)
      return Summary;
    // These functions of the C++ ABI do not return in any library that defines
    // them. A function with the name of another function that does not return
    // can return if it is in a library of the program.
    const bool IsSystemImport = Evidence.isSystemImport(Address);
    for (const MCSymbol *Symbol : Stub->getSymbols()) {
      StringRef Name = Symbol->getName();
      if (!Name.consume_back("@PLT"))
        continue;
      if (StringSwitch<bool>(Name)
              .Cases({"__cxa_throw", "__cxa_rethrow", "_Unwind_Resume",
                      "__cxa_bad_cast", "__cxa_bad_typeid",
                      "__cxa_throw_bad_array_new_length", "__cxa_pure_virtual",
                      "__cxa_deleted_virtual", "__cxa_call_unexpected",
                      "_ZSt9terminatev",
                      "_ZSt17rethrow_exceptionSt13exception_ptr"},
                     true)
              .Default(IsSystemImport &&
                       SystemNoReturnFunctions.contains(Name)))
        Summary.CanReturn = false;
    }
    return Summary;
  }

  ErrorOr<BinarySection &> Section = BC.getSectionForAddress(Address);
  if (!Section || !Section->isText() || !Section->hasSectionRef())
    return Summary;
  const StringRef Contents = Section->getContents();
  const uint64_t SectionOffset = Address - Section->getAddress();
  const char *Code = Contents.data() + SectionOffset;
  const RawCodeHandler &RawCode = BC.getRawCodeHandler();
  // The code that a linker inserts for a call that does not reach its
  // target is not always a function of its own.
  if (SectionOffset % 4 == 0) {
    if (const auto Target = RawCode.matchThunk(
            arrayRefFromStringRef(Contents.substr(SectionOffset)), Address)) {
      Summary.CanReturn = false;
      Summary.Targets.push_back(*Target);
      return Summary;
    }
  }
  const BinaryFunction *Function = BC.getBinaryFunctionAtAddress(Address);
  if (!Function || Function->getSize() % 4 || Function->getSize() < 4)
    return Summary;
  const uint64_t NumInstructions = Function->getSize() / 4;
  auto isInside = [&](uint64_t Target) {
    return Target >= Address && Target < Address + Function->getSize();
  };
  // The number of the link register in instruction words.
  const unsigned LinkReg = BC.MRI->getEncodingValue(BC.MRI->getRARegister());
  for (uint64_t I = 0; I < NumInstructions; ++I) {
    const RawCodeHandler::InstInfo Info =
        RawCode.classify(support::endian::read32le(Code + I * 4));
    const uint64_t InsnAddress = Address + I * 4;
    const bool IsLast = I + 1 == NumInstructions;
    // A branch or a return through a register and the like. A call through a
    // register is a call. After a call through the link register, which can be
    // a return, the analysis does not conclude that the function does not
    // return.
    if (Info.isIndirect()) {
      if (!Info.hasIndirectCallOpcode() || IsLast || Info.Reg == LinkReg)
        return Summary;
      continue;
    }
    uint64_t Target;
    if (Info.Kind == InstKind::Branch || Info.Kind == InstKind::Call) {
      Target = *Info.getDirectTarget(InsnAddress);
      // After a call that is the last instruction comes other code, and a
      // branch to other code ends the function there.
      if (Info.Kind == InstKind::Call ? IsLast : !isInside(Target))
        if (!llvm::is_contained(Summary.Targets, Target))
          Summary.Targets.push_back(Target);
      continue;
    }
    if (Info.isConditionalBranch())
      Target = *Info.getDirectTarget(InsnAddress);
    else if (Info.Kind == InstKind::CompareAndBranch)
      return Summary;
    else if (IsLast) {
      if (!Info.isTrap())
        return Summary;
      continue;
    } else
      continue;
    if (IsLast || !isInside(Target))
      return Summary;
  }
  Summary.CanReturn = false;
  return Summary;
}

bool NoReturnAnalysis::isNoReturn(uint64_t Address) {
  auto Known = NoReturnAddresses.find(Address);
  if (Known != NoReturnAddresses.end())
    return Known->second;

  // Code does not return if it has no path to a return, in itself or in the
  // code that it ends in. Functions that end in calls to each other, like the
  // ones that report a failure, have none: start with all the code that has no
  // return of its own and remove what ends in code that returns, until nothing
  // changes. The code that the result depends on is analyzed as a whole, so
  // that no assumption about a part of it is recorded.
  constexpr size_t MaxFunctions = 256;
  MapVector<uint64_t, NoReturnSummary> Summaries;
  SmallVector<uint64_t, 16> Worklist{Address};
  while (!Worklist.empty()) {
    const uint64_t Next = Worklist.pop_back_val();
    if (Summaries.count(Next))
      continue;
    NoReturnSummary Summary;
    Known = NoReturnAddresses.find(Next);
    if (Known != NoReturnAddresses.end())
      Summary.CanReturn = !Known->second;
    else
      Summary = getNoReturnSummary(Next);
    if (Summary.CanReturn)
      Summary.Targets.clear();
    Worklist.append(Summary.Targets.begin(), Summary.Targets.end());
    Summaries[Next] = std::move(Summary);
    // Too much code to analyze: the code is assumed to return.
    if (Summaries.size() > MaxFunctions)
      return NoReturnAddresses[Address] = false;
  }

  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (auto &[Next, Summary] : Summaries) {
      if (Summary.CanReturn)
        continue;
      if (llvm::any_of(Summary.Targets, [&](uint64_t Target) {
            const auto *It = Summaries.find(Target);
            return It == Summaries.end() || It->second.CanReturn;
          })) {
        Summary.CanReturn = true;
        Changed = true;
      }
    }
  }
  for (const auto &[Next, Summary] : Summaries)
    NoReturnAddresses[Next] = !Summary.CanReturn;
  return NoReturnAddresses[Address];
}

bool NoReturnAnalysis::isNoReturnCallee(const MCSymbol &Callee) {
  uint64_t EntryID = 0;
  if (const BinaryFunction *Function =
          BC.getFunctionForSymbol(&Callee, &EntryID)) {
    if (Function->isInjected())
      return false;
    if (!EntryID)
      return isNoReturn(Function->getAddress());
    // An address inside a function: a linker can put the code that it inserts
    // for a far call after a function without naming it.
    ErrorOr<uint64_t> Address = BC.getSymbolValue(Callee);
    return Address && isNoReturn(*Address);
  }
  const BinaryData *Data = BC.getBinaryDataByName(Callee.getName());
  return Data && isNoReturn(Data->getAddress());
}

NoReturnAnalysis::ReachedBlocksTy
NoReturnAnalysis::findReachedBlocks(const BinaryFunction &Function) {
  // The execution of a block ends at a call to code that does not return.
  // Return the instruction after the first such call, if the block has one.
  auto findNoReturnEnd = [&](const BinaryBasicBlock &BB)
      -> std::optional<BinaryBasicBlock::const_iterator> {
    for (auto It = BB.begin(); It != BB.end(); ++It) {
      if (!BC.MIB->isCall(*It))
        continue;
      const MCSymbol *Callee = BC.MIB->getTargetSymbol(*It);
      if (Callee && isNoReturnCallee(*Callee))
        return std::next(It);
    }
    return std::nullopt;
  };
  ReachedBlocksTy Reached;
  SmallVector<const BinaryBasicBlock *, 16> Worklist;
  auto reach = [&](const BinaryBasicBlock &BB) {
    if (Reached.try_emplace(&BB, findNoReturnEnd(BB)).second)
      Worklist.push_back(&BB);
  };
  for (const BinaryBasicBlock &BB : Function)
    if (Function.isEntryPoint(BB) || BB.isLandingPad())
      reach(BB);
  while (!Worklist.empty()) {
    const BinaryBasicBlock *BB = Worklist.pop_back_val();
    // A call that does not return has no normal fallthrough.
    if (Reached.find(BB)->second)
      continue;
    for (const BinaryBasicBlock *Successor : BB->successors())
      reach(*Successor);
  }
  return Reached;
}

} // namespace bolt
} // namespace llvm
