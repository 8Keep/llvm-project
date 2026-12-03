//===- bolt/unittests/Core/NoReturnAnalysis.cpp ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Core/NoReturnAnalysis.h"
#include "AArch64TestImage.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

/// An image with a section of import stubs and a section of code that the
/// tests fill with functions.
class NoReturnAnalysisTest : public testing::Test {
protected:
  void SetUp() override {
    Stubs = &Image.addSection(".stubs", 0x1000);
    Text = &Image.addSection(".text", 0x2000);
    Abort = addStub("abort", /*IsSystemImport=*/true);
    Throw = addStub("__cxa_throw", /*IsSystemImport=*/false);
    ProgramExit = addStub("exit", /*IsSystemImport=*/false);
    Puts = addStub("puts", /*IsSystemImport=*/true);
    Unnamed = addStub("", /*IsSystemImport=*/true);
    NoSuffix = addStub("", /*IsSystemImport=*/true);
  }

  /// Add a stub for the function \p Name of another image and return its
  /// address.
  uint64_t addStub(StringRef Name, bool IsSystemImport) {
    const uint64_t Address = Stubs->here();
    Stubs->emit(
        {a64::adrp(16, Address, 0x8000), a64::ldr(16, 16), a64::br(16)});
    StubList.push_back({Name.str(), Address, IsSystemImport});
    return Address;
  }

  /// The address of the next function.
  uint64_t here() const { return Text->here(); }

  /// Add a function with the instructions \p Words after the last one and
  /// return its address.
  uint64_t addFunction(std::initializer_list<uint32_t> Words) {
    FunctionList.push_back({here(), 4 * Words.size()});
    return Text->emit(Words);
  }

  /// Add code that is not a function and return its address.
  uint64_t addCode(std::initializer_list<uint32_t> Words) {
    return Text->emit(Words);
  }

  /// Complete the image and return the analysis of it.
  NoReturnAnalysis &analyze() {
    EXPECT_TRUE(Image.create());
    BinaryContext &BC = Image.getBC();
    for (const StubInfo &Stub : StubList) {
      BC.getCodeEvidence().addImportStub(Stub.Address);
      if (Stub.IsSystemImport)
        BC.getCodeEvidence().addSystemImport(Stub.Address);
      if (!Stub.Name.empty())
        Image.addName(Stub.Name + "@PLT", Stub.Address, 12);
    }
    for (const auto &[Address, Size] : FunctionList)
      BC.createBinaryFunction("function_" + utohexstr(Address),
                              *BC.getSectionForAddress(Address), Address, Size);
    // What a rewriter knows about the system libraries of its input.
    if (KnowsSystemFunctions)
      BC.getNoReturnAnalysis().setSystemNoReturnFunctions({"abort", "exit"});
    return BC.getNoReturnAnalysis();
  }

  AArch64TestImage Image;
  AArch64TestImage::Section *Stubs;
  AArch64TestImage::Section *Text;
  uint64_t Abort, Throw, ProgramExit, Puts, Unnamed, NoSuffix;
  bool KnowsSystemFunctions = true;

private:
  struct StubInfo {
    std::string Name;
    uint64_t Address;
    bool IsSystemImport;
  };
  std::vector<StubInfo> StubList;
  std::vector<std::pair<uint64_t, uint64_t>> FunctionList;
};

TEST_F(NoReturnAnalysisTest, ImportStubs) {
  NoReturnAnalysis &Analysis = analyze();
  // A function of a system library that is known not to return.
  EXPECT_TRUE(Analysis.isNoReturn(Abort));
  // A function of the C++ ABI does not return in any library.
  EXPECT_TRUE(Analysis.isNoReturn(Throw));
  // A function of a library of the program can be another function of the
  // same name.
  EXPECT_FALSE(Analysis.isNoReturn(ProgramExit));
  EXPECT_FALSE(Analysis.isNoReturn(Puts));
  // Nothing is known about a stub without a name.
  EXPECT_FALSE(Analysis.isNoReturn(Unnamed));
  // Only the names that BOLT gives to the stubs name functions of other
  // images.
  Image.addName("__cxa_rethrow", NoSuffix, 12);
  EXPECT_FALSE(Analysis.isNoReturn(NoSuffix));
  // The second instruction of a stub is not where a stub is entered.
  EXPECT_FALSE(Analysis.isNoReturn(Abort + 4));
}

TEST_F(NoReturnAnalysisTest, ImportStubsWithoutNamesOfTheSystem) {
  // The rewriter sets which functions of the system libraries do not return.
  // Without that, only the functions of the C++ ABI are known.
  KnowsSystemFunctions = false;
  NoReturnAnalysis &Analysis = analyze();
  EXPECT_FALSE(Analysis.isNoReturn(Abort));
  EXPECT_TRUE(Analysis.isNoReturn(Throw));
  EXPECT_FALSE(Analysis.isNoReturn(ProgramExit));
}

TEST_F(NoReturnAnalysisTest, EndOfFunction) {
  const uint64_t Return = addFunction({a64::nop(), a64::ret()});
  // Execution continues with whatever follows the function.
  const uint64_t FallThrough = addFunction({a64::nop()});
  const uint64_t Trap = addFunction({a64::nop(), a64::brk(1)});
  // A debugger continues after the trap of __builtin_debugtrap().
  const uint64_t DebuggerTrap = addFunction({a64::nop(), a64::brk(0xf000)});
  const uint64_t Undefined = addFunction({a64::udf()});
  const uint64_t IndirectBranch = addFunction({a64::br(16)});
  const uint64_t BranchThenTrap = addFunction({a64::br(16), a64::brk(1)});
  // An endless loop.
  uint64_t Address = here();
  const uint64_t Loop = addFunction({a64::nop(), a64::b(Address + 4, Address)});
  // A branch to an address in the function does not end it.
  Address = here();
  const uint64_t BranchInside =
      addFunction({a64::b(Address, Address + 8), a64::nop(), a64::brk(1)});
  // Returns that check the address that they return to, before a
  // trap: retaa, and retaasppc, which has the address of an instruction.
  Address = here();
  const uint64_t CheckedReturn =
      addFunction({a64::cbz(0, Address, Address + 8), 0xd65f0bff, a64::brk(1)});
  Address = here();
  const uint64_t CheckedReturnWithAddress =
      addFunction({a64::cbz(0, Address, Address + 8), 0x5500003f, a64::brk(1)});

  NoReturnAnalysis &Analysis = analyze();
  EXPECT_FALSE(Analysis.isNoReturn(Return));
  EXPECT_FALSE(Analysis.isNoReturn(FallThrough));
  EXPECT_TRUE(Analysis.isNoReturn(Trap));
  EXPECT_FALSE(Analysis.isNoReturn(DebuggerTrap));
  EXPECT_TRUE(Analysis.isNoReturn(Undefined));
  EXPECT_FALSE(Analysis.isNoReturn(IndirectBranch));
  EXPECT_FALSE(Analysis.isNoReturn(BranchThenTrap));
  EXPECT_TRUE(Analysis.isNoReturn(Loop));
  EXPECT_TRUE(Analysis.isNoReturn(BranchInside));
  EXPECT_FALSE(Analysis.isNoReturn(CheckedReturn));
  EXPECT_FALSE(Analysis.isNoReturn(CheckedReturnWithAddress));
}

TEST_F(NoReturnAnalysisTest, Calls) {
  uint64_t Address = here();
  const uint64_t CallsAbort =
      addFunction({a64::nop(), a64::bl(Address + 4, Abort)});
  Address = here();
  const uint64_t CallsPuts =
      addFunction({a64::nop(), a64::bl(Address + 4, Puts)});
  // The call is not what the function ends in.
  Address = here();
  const uint64_t CallsAbortAndReturns =
      addFunction({a64::bl(Address, Abort), a64::ret()});
  Address = here();
  const uint64_t CallsPutsAndTraps =
      addFunction({a64::bl(Address, Puts), a64::brk(1)});
  const uint64_t CallsRegisterAndTraps =
      addFunction({a64::blr(8), a64::brk(1)});
  const uint64_t EndsInCallThroughRegister = addFunction({a64::blr(8)});
  // A function with a call through the link register is not classified as one
  // that does not return.
  const uint64_t CallsLinkRegister = addFunction({a64::blr(30), a64::brk(1)});

  NoReturnAnalysis &Analysis = analyze();
  EXPECT_TRUE(Analysis.isNoReturn(CallsAbort));
  EXPECT_FALSE(Analysis.isNoReturn(CallsPuts));
  EXPECT_FALSE(Analysis.isNoReturn(CallsAbortAndReturns));
  EXPECT_TRUE(Analysis.isNoReturn(CallsPutsAndTraps));
  EXPECT_TRUE(Analysis.isNoReturn(CallsRegisterAndTraps));
  EXPECT_FALSE(Analysis.isNoReturn(EndsInCallThroughRegister));
  EXPECT_FALSE(Analysis.isNoReturn(CallsLinkRegister));
}

TEST_F(NoReturnAnalysisTest, ConditionalBranches) {
  // To an address in the function.
  uint64_t Address = here();
  const uint64_t Inside =
      addFunction({a64::cbz(0, Address, Address + 8), a64::nop(), a64::brk(1)});
  Address = here();
  const uint64_t InsideFlags =
      addFunction({a64::bcond(Address, Address + 8), a64::nop(), a64::brk(1)});
  Address = here();
  const uint64_t InsideBit = addFunction(
      {a64::tbz(0, 3, Address, Address + 8), a64::nop(), a64::brk(1)});
  // To other code, which is not examined.
  Address = here();
  const uint64_t Outside =
      addFunction({a64::cbz(0, Address, Address + 8), a64::brk(1)});
  Address = here();
  const uint64_t OutsideFlags =
      addFunction({a64::bcond(Address, Address - 4), a64::brk(1)});
  Address = here();
  const uint64_t OutsideBit =
      addFunction({a64::tbz(0, 3, Address, Address + 8), a64::brk(1)});
  // Not taken, execution continues after the function.
  Address = here();
  const uint64_t Last =
      addFunction({a64::nop(), a64::cbz(0, Address + 4, Address)});
  // A branch that compares two registers, cbgt x0, x1: the analysis does not
  // decode its target, so the function is assumed to return.
  const uint64_t ComparesRegisters = addFunction({0xf4010080, a64::brk(1)});

  NoReturnAnalysis &Analysis = analyze();
  EXPECT_TRUE(Analysis.isNoReturn(Inside));
  EXPECT_TRUE(Analysis.isNoReturn(InsideFlags));
  EXPECT_TRUE(Analysis.isNoReturn(InsideBit));
  EXPECT_FALSE(Analysis.isNoReturn(Outside));
  EXPECT_FALSE(Analysis.isNoReturn(OutsideFlags));
  EXPECT_FALSE(Analysis.isNoReturn(OutsideBit));
  EXPECT_FALSE(Analysis.isNoReturn(Last));
  EXPECT_FALSE(Analysis.isNoReturn(ComparesRegisters));
}

TEST_F(NoReturnAnalysisTest, TailCalls) {
  const uint64_t Trap = addFunction({a64::brk(1)});
  const uint64_t Return = addFunction({a64::ret()});
  uint64_t Address = here();
  const uint64_t ToTrap = addFunction({a64::nop(), a64::b(Address + 4, Trap)});
  Address = here();
  const uint64_t ToReturn =
      addFunction({a64::nop(), a64::b(Address + 4, Return)});
  Address = here();
  const uint64_t ToAbort = addFunction({a64::b(Address, Abort)});
  // One of the two paths out of the function returns.
  Address = here();
  const uint64_t ToBoth =
      addFunction({a64::cbz(0, Address, Address + 8), a64::b(Address + 4, Trap),
                   a64::b(Address + 8, Return)});
  // The call to a function that ends in a tail call.
  Address = here();
  const uint64_t CallsToTrap = addFunction({a64::bl(Address, ToTrap)});

  NoReturnAnalysis &Analysis = analyze();
  EXPECT_TRUE(Analysis.isNoReturn(ToTrap));
  EXPECT_FALSE(Analysis.isNoReturn(ToReturn));
  EXPECT_TRUE(Analysis.isNoReturn(ToAbort));
  EXPECT_FALSE(Analysis.isNoReturn(ToBoth));
  EXPECT_TRUE(Analysis.isNoReturn(CallsToTrap));
  EXPECT_TRUE(Analysis.isNoReturn(Trap));
  EXPECT_FALSE(Analysis.isNoReturn(Return));
}

TEST_F(NoReturnAnalysisTest, FunctionsThatEndInEachOther) {
  // Two functions that report a failure through each other.
  const uint64_t First = here();
  const uint64_t Second = First + 8;
  addFunction({a64::nop(), a64::b(First + 4, Second)});
  addFunction({a64::nop(), a64::b(Second + 4, First)});

  // Three functions in a cycle, one of which has another way out, to a
  // function that returns.
  const uint64_t Return = addFunction({a64::ret()});
  const uint64_t A = here();
  const uint64_t B = A + 4;
  const uint64_t C = B + 4;
  addFunction({a64::b(A, B)});
  addFunction({a64::b(B, C)});
  addFunction({a64::cbz(0, C, C + 8), a64::b(C + 4, A), a64::b(C + 8, Return)});

  // The same, but the other way out ends in a trap.
  const uint64_t Trap = addFunction({a64::brk(1)});
  const uint64_t D = here();
  const uint64_t E = D + 4;
  const uint64_t F = E + 4;
  addFunction({a64::b(D, E)});
  addFunction({a64::b(E, F)});
  addFunction({a64::cbz(0, F, F + 8), a64::b(F + 4, D), a64::b(F + 8, Trap)});

  NoReturnAnalysis &Analysis = analyze();
  EXPECT_TRUE(Analysis.isNoReturn(First));
  EXPECT_TRUE(Analysis.isNoReturn(Second));
  EXPECT_FALSE(Analysis.isNoReturn(B));
  EXPECT_FALSE(Analysis.isNoReturn(A));
  EXPECT_FALSE(Analysis.isNoReturn(C));
  EXPECT_TRUE(Analysis.isNoReturn(E));
  EXPECT_TRUE(Analysis.isNoReturn(D));
  EXPECT_TRUE(Analysis.isNoReturn(F));
}

TEST_F(NoReturnAnalysisTest, LinkerThunks) {
  const uint64_t Trap = addFunction({a64::brk(1)});
  const uint64_t Return = addFunction({a64::ret()});
  // The code that a linker inserts for a branch that does not reach its
  // target is not a function.
  uint64_t Address = here();
  const uint64_t ToTrap =
      addCode({a64::adrp(16, Address, Trap), a64::addImm(16, 16, Trap & 0xfff),
               a64::br(16)});
  Address = here();
  const uint64_t ToReturn =
      addCode({a64::adrp(17, Address, Return),
               a64::addImm(17, 17, Return & 0xfff), a64::br(17)});
  Address = here();
  const uint64_t ToAbort =
      addCode({a64::adrp(16, Address, Abort),
               a64::addImm(16, 16, Abort & 0xfff), a64::br(16)});
  // The address is not computed into the register of the branch.
  Address = here();
  const uint64_t OtherRegister =
      addCode({a64::adrp(16, Address, Trap), a64::addImm(17, 16, Trap & 0xfff),
               a64::br(16)});
  Address = here();
  const uint64_t CallsThunk = addFunction({a64::bl(Address, ToTrap)});
  Address = here();
  const uint64_t CallsThunkToReturn = addFunction({a64::bl(Address, ToReturn)});

  NoReturnAnalysis &Analysis = analyze();
  EXPECT_TRUE(Analysis.isNoReturn(ToTrap));
  EXPECT_FALSE(Analysis.isNoReturn(ToReturn));
  EXPECT_TRUE(Analysis.isNoReturn(ToAbort));
  EXPECT_FALSE(Analysis.isNoReturn(OtherRegister));
  EXPECT_TRUE(Analysis.isNoReturn(CallsThunk));
  EXPECT_FALSE(Analysis.isNoReturn(CallsThunkToReturn));
}

TEST_F(NoReturnAnalysisTest, UnknownCode) {
  const uint64_t Trap = addFunction({a64::brk(1)});
  // Code that is not a function.
  const uint64_t NoFunction = addCode({a64::brk(1), a64::brk(1), a64::brk(1)});
  NoReturnAnalysis &Analysis = analyze();
  BinaryContext &BC = Image.getBC();
  // A function whose size is not a number of instructions.
  BC.createBinaryFunction("odd", *BC.getSectionForAddress(NoFunction),
                          NoFunction + 4, 6);

  EXPECT_TRUE(Analysis.isNoReturn(Trap));
  EXPECT_FALSE(Analysis.isNoReturn(NoFunction));
  EXPECT_FALSE(Analysis.isNoReturn(NoFunction + 4));
  // Not an address of an instruction.
  EXPECT_FALSE(Analysis.isNoReturn(Trap + 2));
  // Not an address of the image.
  EXPECT_FALSE(Analysis.isNoReturn(0x100000));
  EXPECT_FALSE(Analysis.isNoReturn(0));
}

TEST_F(NoReturnAnalysisTest, LimitOnCode) {
  // A chain of functions that end in the next one. The last one traps.
  constexpr unsigned NumFunctions = 300;
  const uint64_t First = here();
  for (unsigned I = 0; I + 1 < NumFunctions; ++I)
    addFunction({a64::b(First + 4 * I, First + 4 * I + 4)});
  addFunction({a64::brk(1)});
  auto function = [&](unsigned Index) { return First + 4 * Index; };

  NoReturnAnalysis &Analysis = analyze();
  // The result depends on more than 256 pieces of code: the function is assumed
  // to return, and nothing is recorded for the others.
  EXPECT_FALSE(Analysis.isNoReturn(function(0)));
  EXPECT_TRUE(Analysis.isNoReturn(function(NumFunctions - 1)));
  EXPECT_TRUE(Analysis.isNoReturn(function(250)));
  // What is known ends the search.
  EXPECT_TRUE(Analysis.isNoReturn(function(1)));
  // A result does not change.
  EXPECT_FALSE(Analysis.isNoReturn(function(0)));

  // The results depend on the order of the queries.
  NoReturnAnalysis Other(Image.getBC());
  EXPECT_TRUE(Other.isNoReturn(function(250)));
  EXPECT_TRUE(Other.isNoReturn(function(0)));
  // 257 pieces of code are one too many.
  NoReturnAnalysis Third(Image.getBC());
  EXPECT_FALSE(Third.isNoReturn(function(NumFunctions - 257)));
  EXPECT_TRUE(Third.isNoReturn(function(NumFunctions - 256)));
}

TEST_F(NoReturnAnalysisTest, Callees) {
  const uint64_t Trap = addFunction({a64::brk(1)});
  // A function that returns, with a linker thunk after it that belongs to
  // the function as far as BOLT can determine.
  const uint64_t Address = here();
  const uint64_t WithThunk =
      addFunction({a64::ret(), a64::adrp(16, Address + 4, Trap),
                   a64::addImm(16, 16, Trap & 0xfff), a64::br(16)});

  NoReturnAnalysis &Analysis = analyze();
  BinaryContext &BC = Image.getBC();
  BinaryFunction *TrapFunction = BC.getBinaryFunctionAtAddress(Trap);
  BinaryFunction *ThunkFunction = BC.getBinaryFunctionAtAddress(WithThunk);
  ASSERT_TRUE(TrapFunction && ThunkFunction);
  Image.addName("thunk", WithThunk + 4, 12);
  const MCSymbol *ThunkSymbol = ThunkFunction->addEntryPointAtOffset(4);

  EXPECT_TRUE(Analysis.isNoReturnCallee(*TrapFunction->getSymbol()));
  EXPECT_FALSE(Analysis.isNoReturnCallee(*ThunkFunction->getSymbol()));
  // A place inside a function.
  EXPECT_TRUE(Analysis.isNoReturnCallee(*ThunkSymbol));
  // The names of the stubs.
  EXPECT_TRUE(
      Analysis.isNoReturnCallee(*BC.Ctx->getOrCreateSymbol("abort@PLT")));
  EXPECT_FALSE(
      Analysis.isNoReturnCallee(*BC.Ctx->getOrCreateSymbol("puts@PLT")));
  // A symbol that BOLT knows nothing about.
  EXPECT_FALSE(
      Analysis.isNoReturnCallee(*BC.Ctx->getOrCreateSymbol("unknown")));
  // Code that BOLT adds returns.
  BinaryFunction *Injected = BC.createInjectedBinaryFunction("injected");
  EXPECT_FALSE(Analysis.isNoReturnCallee(*Injected->getSymbol()));
}

} // namespace

#endif // AARCH64_AVAILABLE
