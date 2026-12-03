//===- bolt/unittests/Passes/MoveSafety.cpp -------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/MoveSafety.h"
#include "gtest/gtest.h"

#ifdef AARCH64_AVAILABLE
#include "AArch64TestImage.h"
#endif

using namespace llvm;
using namespace llvm::bolt;

namespace {

#ifdef AARCH64_AVAILABLE

TEST(MoveSafety, FunctionsWithInteriorPointers) {
  AArch64TestImage Image;
  AArch64TestImage::Section &Text = Image.addSection(".text", 0x1000);
  for (unsigned I = 0; I < 16; ++I)
    Text.emit(a64::ret());
  ASSERT_TRUE(Image.create());
  BinaryContext &BC = Image.getBC();
  // The third function has room after its code: padding, or code that has
  // no symbol.
  const BinaryFunction &First = Image.addFunction("first", 0x1000, 2);
  const BinaryFunction &Second = Image.addFunction("second", 0x1008, 2);
  BinaryFunction &Third = Image.addFunction("third", 0x1010, 2);
  Third.setMaxSize(16);
  const BinaryFunction &Fourth = Image.addFunction("fourth", 0x1020, 2);
  const BinaryFunction &Fifth = Image.addFunction("fifth", 0x1028, 2);

  EXPECT_TRUE(findFunctionsWithInteriorPointers(BC).empty());
  CodeEvidence &Evidence = BC.getCodeEvidence();
  // The start of a function, like the pointers to functions.
  Evidence.addPointerIntoCode(0x1000);
  Evidence.addPointerIntoCode(0x1020);
  EXPECT_TRUE(findFunctionsWithInteriorPointers(BC).empty());
  // A place inside a function, and one in what follows a function.
  Evidence.addPointerIntoCode(0x100c);
  Evidence.addPointerIntoCode(0x101c);
  // An address that belongs to no function.
  Evidence.addPointerIntoCode(0x1030);
  Evidence.addPointerIntoCode(0x800);
  const DenseSet<const BinaryFunction *> Functions =
      findFunctionsWithInteriorPointers(BC);
  EXPECT_EQ(Functions.size(), 2u);
  EXPECT_FALSE(Functions.count(&First));
  EXPECT_TRUE(Functions.count(&Second));
  EXPECT_TRUE(Functions.count(&Third));
  EXPECT_FALSE(Functions.count(&Fourth));
  EXPECT_FALSE(Functions.count(&Fifth));
}

using SectionKind = AArch64TestImage::SectionKind;
using Obstacle = std::optional<MoveObstacle>;

/// bc.eq: a conditional branch with a hint for the branch predictor.
uint32_t bcondWithHint(uint64_t From, uint64_t To) {
  return a64::bcond(From, To) | 0x10;
}

/// cbgt x0, x1: a branch that compares two registers.
uint32_t compareAndBranch(uint64_t From, uint64_t To) {
  return 0xf4010000 | ((((To - From) >> 2) & 0x1ff) << 5);
}

/// An image with code, constants and data that can be written. The tests
/// fill the code with functions and check their bytes with the rules.
class FunctionBytesTest : public testing::Test {
protected:
  void SetUp() override {
    Text = &Image.addSection(".text", 0x10000);
    Constants = &Image.addSection(".rodata", 0x20000, SectionKind::Constants);
    Data = &Image.addSection(".data", 0x30000, SectionKind::Data);
    for (unsigned I = 0; I < 8; ++I) {
      Constants->emit(0x11111111);
      Data->emit(0x22222222);
    }
  }

  /// The address of the next function.
  uint64_t here() const { return Text->here(); }

  /// Add a function with the instructions \p Words and return its address. \p
  /// NumPaddingWords words of zeros follow it, which belong to it as far as the
  /// symbols show.
  uint64_t addFunction(std::initializer_list<uint32_t> Words,
                       unsigned NumPaddingWords = 0) {
    Functions.push_back({here(), Words.size(), NumPaddingWords});
    const uint64_t Address = Text->emit(Words);
    for (unsigned I = 0; I < NumPaddingWords; ++I)
      Text->emit(0);
    return Address;
  }

  /// Complete the image.
  void create() {
    ASSERT_TRUE(Image.create());
    for (const FunctionInfo &F : Functions)
      Image
          .addFunction("function_" + utohexstr(F.Address), F.Address,
                       F.NumWords)
          .setMaxSize(4 * (F.NumWords + F.NumPaddingWords));
  }

  /// Return why the function at \p Address has to be skipped.
  Obstacle check(uint64_t Address) {
    return checkFunctionBytes(
        *Image.getBC().getBinaryFunctionAtAddress(Address));
  }

  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  AArch64TestImage::Section *Constants;
  AArch64TestImage::Section *Data;

private:
  struct FunctionInfo {
    uint64_t Address;
    uint64_t NumWords;
    unsigned NumPaddingWords;
  };
  std::vector<FunctionInfo> Functions;
};

TEST_F(FunctionBytesTest, Instructions) {
  const uint64_t Plain = addFunction({a64::nop(), a64::ret()});
  uint64_t Address = here();
  const uint64_t Hint =
      addFunction({bcondWithHint(Address, Address + 4), a64::ret()});
  Address = here();
  const uint64_t Compare =
      addFunction({compareAndBranch(Address, Address + 4), a64::ret()});
  // BOLT treats a trap as the end of the code that leads to it, and a
  // debugger continues after this one.
  const uint64_t DebuggerTrap = addFunction({a64::brk(0xf000), a64::ret()});
  const uint64_t Trap = addFunction({a64::brk(1)});
  // A call to an address in the function is a way to get an address of the
  // code. A call to the function itself is not.
  Address = here();
  const uint64_t CallsInside =
      addFunction({a64::bl(Address, Address + 8), a64::ret(), a64::ret()});
  Address = here();
  const uint64_t CallsItself = addFunction(
      {a64::bl(Address, Address), a64::bl(Address + 4, Plain), a64::ret()});
  create();

  EXPECT_EQ(check(Plain), std::nullopt);
  EXPECT_EQ(check(Hint), MoveObstacle::UnsupportedInstruction);
  EXPECT_EQ(check(Compare), MoveObstacle::UnsupportedInstruction);
  EXPECT_EQ(check(DebuggerTrap), MoveObstacle::DebuggerTrap);
  EXPECT_EQ(check(Trap), std::nullopt);
  EXPECT_EQ(check(CallsInside), MoveObstacle::InternalCall);
  EXPECT_EQ(check(CallsItself), std::nullopt);
}

TEST_F(FunctionBytesTest, PCRelativeAddresses) {
  const uint64_t K = Constants->Address;
  uint64_t Address = here();
  const uint64_t Adr = addFunction({a64::adr(1, Address, K), a64::ret()});
  Address = here();
  const uint64_t AdrpAdd = addFunction(
      {a64::adrp(1, Address, K), a64::addImm(1, 1, K & 0xfff), a64::ret()});
  // Register 30 is a register like the others.
  Address = here();
  const uint64_t Adr30 = addFunction({a64::adr(30, Address, K), a64::ret()});
  // Register 31 is the zero register in these instructions, and the stack
  // pointer in the one that would add the low bits of the address.
  Address = here();
  const uint64_t AdrZero = addFunction({a64::adr(31, Address, K), a64::ret()});
  Address = here();
  const uint64_t AdrpZero =
      addFunction({a64::adrp(31, Address, K), a64::ret()});
  create();

  EXPECT_EQ(check(Adr), std::nullopt);
  EXPECT_EQ(check(AdrpAdd), std::nullopt);
  EXPECT_EQ(check(Adr30), std::nullopt);
  EXPECT_EQ(check(AdrZero), MoveObstacle::PCRelativeAddressWithoutDestination);
  EXPECT_EQ(check(AdrpZero), MoveObstacle::PCRelativeAddressWithoutDestination);
}

TEST_F(FunctionBytesTest, PCRelativeLoads) {
  const uint64_t K = Constants->Address;
  const uint64_t D = Data->Address;
  // PC-relative literal loads cannot yet run at a new address, and the
  // function is skipped as UnsupportedInstruction.
  uint64_t Address = here();
  const uint64_t LoadsConstant =
      addFunction({a64::ldrLiteral(0, Address, K), a64::ret()});
  Address = here();
  const uint64_t LoadsVariable =
      addFunction({a64::ldrLiteral(0, Address, D, /*Size=*/4), a64::ret()});
  Address = here();
  const uint64_t VectorConstant = addFunction(
      {a64::ldrLiteralVector(0, Address, K, /*Size=*/16), a64::ret()});
  // The fourth size of a load into a vector register does not exist.
  Address = here();
  const uint64_t NoSuchLoad =
      addFunction({0xdc000000 | a64::literalField(Address, K), a64::ret()});
  create();
  EXPECT_EQ(check(LoadsConstant), MoveObstacle::UnsupportedInstruction);
  EXPECT_EQ(check(LoadsVariable), MoveObstacle::UnsupportedInstruction);
  EXPECT_EQ(check(VectorConstant), MoveObstacle::UnsupportedInstruction);
  EXPECT_EQ(check(NoSuchLoad), MoveObstacle::UnsupportedInstruction);
}

TEST_F(FunctionBytesTest, Branches) {
  const uint64_t Other = addFunction({a64::ret()});
  uint64_t Address = here();
  const uint64_t ToOther = addFunction({a64::b(Address, Other)});
  // BOLT assumes that a branch to the end of a function is never executed. The
  // padding that follows a function is not a part of it.
  Address = here();
  const uint64_t ToPadding = addFunction(
      {a64::cbz(0, Address, Address + 8), a64::ret()}, /*NumPaddingWords=*/2);
  Address = here();
  const uint64_t ToSecondWordOfPadding =
      addFunction({a64::b(Address, Address + 8)}, /*NumPaddingWords=*/2);
  // What follows the padding is the next function.
  Address = here();
  const uint64_t ToNext =
      addFunction({a64::b(Address, Address + 8)}, /*NumPaddingWords=*/1);
  addFunction({a64::ret()});
  Address = here();
  const uint64_t ToConstants =
      addFunction({a64::cbz(0, Address, Constants->Address), a64::ret()});
  Address = here();
  const uint64_t ToNoSection = addFunction({a64::b(Address, Address + 0x800)});
  Address = here();
  const uint64_t CallsNoCode =
      addFunction({a64::bl(Address, Data->Address), a64::ret()});
  create();

  EXPECT_EQ(check(ToOther), std::nullopt);
  EXPECT_EQ(check(ToPadding), MoveObstacle::BranchToPadding);
  EXPECT_EQ(check(ToSecondWordOfPadding), MoveObstacle::BranchToPadding);
  EXPECT_EQ(check(ToNext), std::nullopt);
  EXPECT_EQ(check(ToConstants), MoveObstacle::BranchToNoCode);
  EXPECT_EQ(check(ToNoSection), MoveObstacle::BranchToNoCode);
  EXPECT_EQ(check(CallsNoCode), MoveObstacle::BranchToNoCode);
}

TEST_F(FunctionBytesTest, Sizes) {
  const uint64_t Address = addFunction({a64::nop(), a64::ret()});
  create();
  BinaryContext &BC = Image.getBC();
  BinaryFunction &Function = *BC.getBinaryFunctionAtAddress(Address);
  EXPECT_EQ(checkFunctionBytes(Function), std::nullopt);
  // A size that is not a number of instructions.
  Function.setSize(6);
  EXPECT_EQ(checkFunctionBytes(Function), MoveObstacle::NoInstructions);
  Function.setSize(0);
  EXPECT_EQ(checkFunctionBytes(Function), MoveObstacle::NoInstructions);
}

#endif // AARCH64_AVAILABLE

} // namespace
