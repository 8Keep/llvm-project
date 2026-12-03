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
#include "bolt/Utils/CommandLineOpts.h"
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

/// An image with the code section ".text", which starts with a function that
/// has the instructions of a test, and with three more code sections: ".low"
/// before it, ".second" after it and ".third", which ends at the end
/// of a page. ".bare" has code and no function.
class SectionBoundsImage {
public:
  /// The address of the first instruction of the function of the test.
  static constexpr uint64_t Start = 0x10010;
  static constexpr uint64_t TextEnd = 0x10100;
  static constexpr uint64_t LowEnd = 0x8808;
  static constexpr uint64_t SecondStart = 0x20000;
  static constexpr uint64_t SecondEnd = 0x20010;
  static constexpr uint64_t ThirdEnd = 0x31000;
  static constexpr uint64_t BareEnd = 0x40008;

  /// \p NumBytes is the size of the function if it is not that of
  /// \p Words.
  explicit SectionBoundsImage(std::initializer_list<uint32_t> Words,
                              uint64_t NumBytes = 0)
      : OS(Output) {
    AArch64TestImage::Section &Low = Image.addSection(".low", LowEnd - 8);
    Low.emit({a64::nop(), a64::ret()});
    AArch64TestImage::Section &Text = Image.addSection(".text", Start - 16);
    for (unsigned I = 0; I < 4; ++I)
      Text.emit(a64::ret());
    Text.emit(Words);
    while (Text.here() < TextEnd)
      Text.emit(a64::ret());
    AArch64TestImage::Section &Second =
        Image.addSection(".second", SecondStart);
    for (unsigned I = 0; I < 4; ++I)
      Second.emit(a64::ret());
    AArch64TestImage::Section &Third = Image.addSection(".third", ThirdEnd - 8);
    Third.emit({a64::nop(), a64::ret()});
    AArch64TestImage::Section &Bare = Image.addSection(".bare", BareEnd - 8);
    Bare.emit({a64::nop(), a64::ret()});
    if (!Image.create(OS))
      return;
    Image.addFunction("low", LowEnd - 8, 2);
    Image.addFunction("first", Start - 16, 4);
    BinaryContext &BC = Image.getBC();
    ErrorOr<BinarySection &> Section = BC.getSectionForAddress(Start);
    User = BC.createBinaryFunction("user", *Section, Start,
                                   NumBytes ? NumBytes : 4 * Words.size());
    User->setMaxSize(4 * Words.size());
    SecondA = &Image.addFunction("second_a", SecondStart, 2);
    SecondB = &Image.addFunction("second_b", SecondStart + 8, 2);
    Image.addFunction("third", ThirdEnd - 8, 2);
  }

  BinaryContext &getBC() { return Image.getBC(); }

  /// Return the names of the sections that are found, in address
  /// order. The section ".text" is the main one unless
  /// \p HasMainSection is false.
  std::string find(bool HasMainSection = true) {
    BinaryContext &BC = Image.getBC();
    ErrorOr<BinarySection &> Main = BC.getUniqueSectionByName(".text");
    EXPECT_TRUE(Main);
    const DenseSet<const BinarySection *> Found = findSectionsWithAddressOfEnd(
        BC, HasMainSection && Main ? &*Main : nullptr);
    std::vector<const BinarySection *> Sections(Found.begin(), Found.end());
    llvm::sort(Sections, [](const BinarySection *A, const BinarySection *B) {
      return A->getAddress() < B->getAddress();
    });
    std::string Names;
    for (const BinarySection *Section : Sections)
      Names += (Names.empty() ? "" : " ") + Section->getName().str();
    return Names;
  }

  /// BOLT's output for the image.
  std::string Output;

  BinaryFunction *User{nullptr};
  BinaryFunction *SecondA{nullptr};
  BinaryFunction *SecondB{nullptr};

private:
  raw_string_ostream OS;
  AArch64TestImage Image;
};

/// Return the names of the sections whose end address the instructions
/// \p Words form.
std::string findSectionBounds(std::initializer_list<uint32_t> Words) {
  return SectionBoundsImage(Words).find();
}

TEST(MoveSafety, AddressOfSectionEndInCode) {
  using Image = SectionBoundsImage;
  const uint64_t S = Image::Start;
  EXPECT_EQ(findSectionBounds({a64::nop(), a64::ret()}), "");

  // `adr`: the end of a section after the code and of one before it.
  // The start of a section is the address of its first function.
  EXPECT_EQ(findSectionBounds({a64::adr(0, S, Image::SecondEnd)}), ".second");
  EXPECT_EQ(findSectionBounds({a64::nop(), a64::adr(30, S + 4, Image::LowEnd)}),
            ".low");
  EXPECT_EQ(findSectionBounds({a64::adr(0, S, Image::SecondStart)}), "");
  EXPECT_EQ(findSectionBounds({a64::adr(0, S, Image::SecondEnd - 4)}), "");
  EXPECT_EQ(findSectionBounds({a64::adr(0, S, Image::SecondEnd + 4)}), "");

  // `adrp` and `add`: the registers of the `add` do not have to be the same,
  // and its first one has to be that of the `adrp`.
  EXPECT_EQ(findSectionBounds(
                {a64::adrp(0, S, Image::SecondEnd), a64::addImm(0, 0, 0x010)}),
            ".second");
  EXPECT_EQ(findSectionBounds(
                {a64::adrp(0, S, Image::SecondStart), a64::addImm(0, 0, 0)}),
            "");
  EXPECT_EQ(findSectionBounds({a64::nop(), a64::adrp(1, S + 4, Image::LowEnd),
                               a64::addImm(2, 1, 0x808)}),
            ".low");
  EXPECT_EQ(findSectionBounds(
                {a64::adrp(1, S, Image::LowEnd), a64::addImm(1, 2, 0x808)}),
            "");
  EXPECT_EQ(findSectionBounds(
                {a64::adrp(1, S, Image::LowEnd), a64::addImm(1, 1, 0x008)}),
            "");
  // The page of an `adrp` is not the address that an `adr` with the same
  // field has: the end of ".second" here.
  const uint64_t NumPages = Image::SecondEnd - S;
  EXPECT_EQ(findSectionBounds(
                {a64::adrp(0, S, ((S >> 12) + NumPages) << 12), a64::ret()}),
            "");

  // The `add` is one of the four instructions that follow the `adrp`.
  EXPECT_EQ(
      findSectionBounds({a64::adrp(0, S, Image::SecondEnd), a64::nop(),
                         a64::nop(), a64::nop(), a64::addImm(0, 0, 0x010)}),
      ".second");
  EXPECT_EQ(findSectionBounds({a64::adrp(0, S, Image::SecondEnd), a64::nop(),
                               a64::nop(), a64::nop(), a64::nop(),
                               a64::addImm(0, 0, 0x010)}),
            "");
  // Without an `adrp` before it.
  EXPECT_EQ(findSectionBounds({a64::addImm(0, 0, 0x010), a64::ret()}), "");
  // The last `adrp` of a register counts.
  EXPECT_EQ(findSectionBounds({a64::adrp(0, S, Image::SecondEnd),
                               a64::adrp(0, S + 4, Image::ThirdEnd - 8),
                               a64::addImm(0, 0, 0x010)}),
            "");
  EXPECT_EQ(findSectionBounds({a64::adrp(0, S, Image::ThirdEnd - 8),
                               a64::adrp(0, S + 4, Image::SecondEnd),
                               a64::addImm(0, 0, 0x010)}),
            ".second");
  // Two registers, two sections.
  EXPECT_EQ(findSectionBounds({a64::adrp(0, S, Image::SecondEnd),
                               a64::adrp(1, S + 4, Image::ThirdEnd),
                               a64::addImm(2, 0, 0x010), a64::addImm(3, 1, 0)}),
            ".second .third");

  // Register 31 is the zero register in `adrp` and the stack pointer in
  // `add`.
  EXPECT_EQ(findSectionBounds({a64::adrp(31, S, Image::SecondEnd),
                               a64::addImm(0, 31, 0x010)}),
            "");

  // An end at the start of a page: the `adrp` alone is no evidence, since
  // every use of the page has it.
  EXPECT_EQ(findSectionBounds({a64::adrp(0, S, Image::ThirdEnd), a64::ret()}),
            "");
  EXPECT_EQ(findSectionBounds(
                {a64::adrp(0, S, Image::ThirdEnd), a64::addImm(0, 0, 0)}),
            ".third");
  // An `add` of a number of pages.
  const uint32_t ShiftBy12 = 1u << 22;
  EXPECT_EQ(findSectionBounds({a64::adrp(0, S, Image::ThirdEnd - 0x1000),
                               a64::addImm(0, 0, 1) | ShiftBy12}),
            ".third");
  EXPECT_EQ(findSectionBounds({a64::adrp(0, S, Image::ThirdEnd - 0x1000),
                               a64::addImm(0, 0, 1)}),
            "");

  // Other instructions with the fields of the `add`: of 32 bits, one that
  // sets the flags, and a subtraction.
  const uint32_t Add = a64::addImm(0, 0, 0x010);
  EXPECT_EQ(
      findSectionBounds({a64::adrp(0, S, Image::SecondEnd), Add & 0x7fffffff}),
      "");
  EXPECT_EQ(
      findSectionBounds({a64::adrp(0, S, Image::SecondEnd), Add | 0x20000000}),
      "");
  EXPECT_EQ(
      findSectionBounds({a64::adrp(0, S, Image::SecondEnd), Add | 0x40000000}),
      "");
}

TEST(MoveSafety, AddressOfSectionEndCandidates) {
  using Image = SectionBoundsImage;
  const uint64_t S = Image::Start;

  // The main section is not checked.
  {
    Image I({a64::adr(0, S, Image::TextEnd), a64::ret()});
    EXPECT_EQ(I.find(), "");
    EXPECT_EQ(I.find(/*HasMainSection=*/false), ".text");
  }

  // A section is checked if one of its functions is not ignored. The
  // code of functions that are ignored is read.
  {
    Image I({a64::adr(0, S, Image::SecondEnd), a64::ret()});
    I.User->setIgnored();
    EXPECT_EQ(I.find(), ".second");
    I.SecondA->setIgnored();
    EXPECT_EQ(I.find(), ".second");
    I.SecondB->setIgnored();
    EXPECT_EQ(I.find(), "");
  }

  // A section without a function.
  EXPECT_EQ(findSectionBounds({a64::adr(0, S, Image::BareEnd), a64::ret()}),
            "");

  // The bytes of a function that ends in the middle of an instruction: the
  // instruction is not read.
  {
    Image I({a64::nop(), a64::adr(0, S + 4, Image::SecondEnd)}, 6);
    EXPECT_EQ(I.find(), "");
  }
  {
    Image I({a64::adr(0, S, Image::SecondEnd), a64::nop()}, 6);
    EXPECT_EQ(I.find(), ".second");
  }
}

TEST(MoveSafety, AddressOfSectionEndInData) {
  using Image = SectionBoundsImage;
  Image I({a64::nop(), a64::ret()});
  CodeEvidence &Evidence = I.getBC().getCodeEvidence();
  EXPECT_EQ(I.find(), "");
  // Pointers to the end of a section that has no function, and of the main
  // section.
  Evidence.addPointerToCodeEnd(Image::BareEnd);
  Evidence.addPointerToCodeEnd(Image::TextEnd);
  EXPECT_EQ(I.find(), "");
  Evidence.addPointerToCodeEnd(Image::ThirdEnd);
  EXPECT_EQ(I.find(), ".third");
  Evidence.addPointerToCodeEnd(Image::LowEnd);
  EXPECT_EQ(I.find(), ".low .third");
  EXPECT_EQ(I.find(/*HasMainSection=*/false), ".low .text .third");
}

TEST(MoveSafety, AddressOfSectionEndMessages) {
  using Image = SectionBoundsImage;
  const uint64_t S = Image::Start;
  // The end of ".second" is formed twice and that of ".third" is in code
  // and in data.
  Image I({a64::adr(0, S, Image::SecondEnd), a64::adrp(0, S + 4, Image::LowEnd),
           a64::addImm(0, 0, 0x808), a64::adr(0, S + 12, Image::SecondEnd),
           a64::adrp(1, S + 16, Image::ThirdEnd), a64::addImm(1, 1, 0)});
  I.getBC().getCodeEvidence().addPointerToCodeEnd(Image::ThirdEnd);
  EXPECT_EQ(I.find(), ".low .second .third");
  // Without -v=2 nothing is printed.
  EXPECT_EQ(I.Output, "");
  const unsigned Verbosity = opts::Verbosity;
  opts::Verbosity = 1;
  EXPECT_EQ(I.find(), ".low .second .third");
  EXPECT_EQ(I.Output, "");

  opts::Verbosity = 2;
  EXPECT_EQ(I.find(), ".low .second .third");
  opts::Verbosity = Verbosity;
  EXPECT_EQ(I.Output,
            "BOLT-INFO: a pointer in data has the address of the end of the "
            "section .third\n"
            "BOLT-INFO: the code at 0x10010 forms the address of the end of "
            "the section .second\n"
            "BOLT-INFO: the code at 0x10018 forms the address of the end of "
            "the section .low\n");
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
  Obstacle check(uint64_t Address, bool HasUnwindInfo = true) {
    return checkFunctionBytes(
        *Image.getBC().getBinaryFunctionAtAddress(Address), HasUnwindInfo);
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
  EXPECT_EQ(check(Plain, /*HasUnwindInfo=*/false), std::nullopt);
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
  // No register can hold the address of a load into the zero register.
  Address = here();
  const uint64_t NoDestination =
      addFunction({a64::ldrLiteral(31, Address, K), a64::ret()});
  Address = here();
  const uint64_t NoDestinationSigned =
      addFunction({a64::ldrswLiteral(31, Address, K), a64::ret()});
  // The new code of a load into a vector register loads a copy of the
  // value, which has to be a constant.
  Address = here();
  const uint64_t VectorConstant = addFunction(
      {a64::ldrLiteralVector(0, Address, K, /*Size=*/16), a64::ret()});
  // Register 31 of the vector registers is a register like the others.
  Address = here();
  const uint64_t VectorRegister31 = addFunction(
      {a64::ldrLiteralVector(31, Address, K, /*Size=*/16), a64::ret()});
  Address = here();
  const uint64_t VectorVariable = addFunction(
      {a64::ldrLiteralVector(0, Address, D, /*Size=*/4), a64::ret()});
  // The last 16 bytes of the constants, and 16 bytes of which 8 are after
  // them.
  Address = here();
  const uint64_t VectorAtTheEnd = addFunction(
      {a64::ldrLiteralVector(0, Address, K + 16, /*Size=*/16), a64::ret()});
  Address = here();
  const uint64_t VectorPastTheEnd = addFunction(
      {a64::ldrLiteralVector(0, Address, K + 24, /*Size=*/16), a64::ret()});
  Address = here();
  const uint64_t VectorNowhere = addFunction(
      {a64::ldrLiteralVector(0, Address, K + 0x800, /*Size=*/8), a64::ret()});
  // A constant in the code section.
  Address = here();
  const uint64_t VectorInCode =
      addFunction({a64::ldrLiteralVector(0, Address, Address + 8, /*Size=*/8),
                   a64::ret(), 0x33333333, 0x33333333});
  // The fourth size of a load into a vector register does not exist.
  Address = here();
  const uint64_t NoSuchLoad =
      addFunction({0xdc000000 | a64::literalField(Address, K), a64::ret()});
  create();

  EXPECT_EQ(check(LoadsConstant), std::nullopt);
  EXPECT_EQ(check(LoadsVariable), std::nullopt);
  EXPECT_EQ(check(NoDestination),
            MoveObstacle::PCRelativeLoadWithoutDestination);
  EXPECT_EQ(check(NoDestinationSigned),
            MoveObstacle::PCRelativeLoadWithoutDestination);
  EXPECT_EQ(check(VectorConstant), std::nullopt);
  EXPECT_EQ(check(VectorRegister31), std::nullopt);
  EXPECT_EQ(check(VectorVariable), MoveObstacle::PCRelativeLoadOfVariable);
  EXPECT_EQ(check(VectorAtTheEnd), std::nullopt);
  EXPECT_EQ(check(VectorPastTheEnd), MoveObstacle::PCRelativeLoadOfVariable);
  EXPECT_EQ(check(VectorNowhere), MoveObstacle::PCRelativeLoadOfVariable);
  EXPECT_EQ(check(VectorInCode), std::nullopt);
  EXPECT_EQ(check(NoSuchLoad), MoveObstacle::NoInstructions);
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

TEST_F(FunctionBytesTest, BytesThatAreNotInstructions) {
  // The encodings of small numbers are instructions without a defined
  // effect. Code that a compiler describes can have one as a trap.
  const uint64_t SmallNumber = addFunction({a64::udf(7), a64::ret()});
  // Zeros that follow a function are padding if the next symbol is at an
  // address that needs them, which is fewer bytes than the alignment of
  // that address. 4 bytes before a multiple of 16:
  ASSERT_EQ(here() % 16, 8u);
  const uint64_t Padded = addFunction({a64::ret()}, /*NumPaddingWords=*/1);
  ASSERT_EQ(here() % 16, 0u);
  // 8 bytes before an address that is a multiple of 4 only.
  const uint64_t TooManyZeros =
      addFunction({a64::ret()}, /*NumPaddingWords=*/2);
  ASSERT_EQ(here() % 8, 4u);
  // 8 bytes before a multiple of 8 that is not one of 16: as many as
  // the alignment, which is one instruction more than it can need.
  const uint64_t AsManyAsTheAlignment =
      addFunction({a64::ret()}, /*NumPaddingWords=*/2);
  ASSERT_EQ(here() % 16, 8u);
  const uint64_t Last = addFunction({a64::ret()});
  create();

  EXPECT_EQ(check(SmallNumber), std::nullopt);
  EXPECT_EQ(check(SmallNumber, /*HasUnwindInfo=*/false),
            MoveObstacle::NotInstructions);
  EXPECT_EQ(check(Padded), std::nullopt);
  EXPECT_EQ(check(Padded, /*HasUnwindInfo=*/false), std::nullopt);
  EXPECT_EQ(check(TooManyZeros), std::nullopt);
  EXPECT_EQ(check(TooManyZeros, /*HasUnwindInfo=*/false),
            MoveObstacle::NotInstructions);
  EXPECT_EQ(check(AsManyAsTheAlignment), std::nullopt);
  EXPECT_EQ(check(AsManyAsTheAlignment, /*HasUnwindInfo=*/false),
            MoveObstacle::NotInstructions);
  EXPECT_EQ(check(Last, /*HasUnwindInfo=*/false), std::nullopt);
}

TEST_F(FunctionBytesTest, InstructionsWithoutAnEffectAfterAFunction) {
  // The bytes that follow a function can be no-ops.
  // They are padding and they are instructions: only the zeros that are the
  // last bytes count as bytes that are none. 8 bytes of nop before an
  // address that is a multiple of 4 only:
  const uint64_t Nops = Text->emit({a64::ret(), a64::nop(), a64::nop()});
  ASSERT_EQ(here() % 8, 4u);
  // Zeros before a nop.
  const uint64_t ZerosThenNop = Text->emit({a64::ret(), 0, a64::nop()});
  ASSERT_EQ(here() % 16, 8u);
  // 4 bytes of zeros after a nop, before an address that is a
  // multiple of 4 only: as many as the alignment.
  const uint64_t NopThenZeros = Text->emit({a64::ret(), a64::nop(), 0});
  ASSERT_EQ(here() % 8, 4u);
  create();
  for (const uint64_t Address : {Nops, ZerosThenNop, NopThenZeros})
    Image.addFunction("function_" + utohexstr(Address), Address, 1)
        .setMaxSize(12);

  EXPECT_EQ(check(Nops, /*HasUnwindInfo=*/false), std::nullopt);
  EXPECT_EQ(check(ZerosThenNop, /*HasUnwindInfo=*/false), std::nullopt);
  EXPECT_EQ(check(NopThenZeros), std::nullopt);
  EXPECT_EQ(check(NopThenZeros, /*HasUnwindInfo=*/false),
            MoveObstacle::NotInstructions);
}

TEST_F(FunctionBytesTest, Sizes) {
  const uint64_t Address = addFunction({a64::nop(), a64::ret()});
  create();
  BinaryContext &BC = Image.getBC();
  BinaryFunction &Function = *BC.getBinaryFunctionAtAddress(Address);
  EXPECT_EQ(checkFunctionBytes(Function, true), std::nullopt);
  // A size that is not a number of instructions.
  Function.setSize(6);
  EXPECT_EQ(checkFunctionBytes(Function, true), MoveObstacle::NoInstructions);
  Function.setSize(0);
  EXPECT_EQ(checkFunctionBytes(Function, true), MoveObstacle::NoInstructions);
}

TEST(MoveSafety, LoadOfAConstantInALargeFunction) {
  // The copy of a constant that a vector register is loaded with is emitted
  // after the code and has to be in the range of the load, which is 1 MiB.
  // The new code can have twice the size: the limit is 256 KiB of code.
  constexpr uint64_t Limit = 0x40000;
  AArch64TestImage Image;
  AArch64TestImage::Section &Text = Image.addSection(".text", 0x100000);
  auto emitFunction = [&](uint64_t Size) {
    const uint64_t Address = Text.here();
    Text.emit(a64::ldrLiteralVector(0, Address, Address + 16, /*Size=*/16));
    for (uint64_t Offset = 4; Offset + 4 < Size; Offset += 4)
      Text.emit(a64::nop());
    Text.emit(a64::ret());
    return Address;
  };
  const uint64_t Large = emitFunction(Limit);
  const uint64_t NotLarge = emitFunction(Limit - 4);
  ASSERT_TRUE(Image.create());
  const BinaryFunction &LargeFunction =
      Image.addFunction("large", Large, Limit / 4);
  const BinaryFunction &NotLargeFunction =
      Image.addFunction("not_large", NotLarge, Limit / 4 - 1);
  EXPECT_EQ(checkFunctionBytes(LargeFunction, true),
            MoveObstacle::PCRelativeLoadInLargeFunction);
  EXPECT_EQ(checkFunctionBytes(NotLargeFunction, true), std::nullopt);
}

/// An image of functions with control flow graphs, for the rule about the
/// end of a function.
class ContinuationTest : public testing::Test {
protected:
  void SetUp() override { Text = &Image.addSection(".text", 0x10000); }

  uint64_t here() const { return Text->here(); }

  uint64_t addFunction(std::initializer_list<uint32_t> Words) {
    Functions.push_back({here(), Words.size()});
    return Text->emit(Words);
  }

  /// Complete the image and give the functions their control flow graphs,
  /// the way a rewriter does it.
  void create() {
    ASSERT_TRUE(Image.create());
    BinaryContext &BC = Image.getBC();
    BC.setCodeMovementMode(CodeMovementMode::EntryRedirect);
    for (const uint64_t Address : OtherNames)
      Image.addName("name_" + utohexstr(Address), Address, 4);
    std::vector<BinaryFunction *> Created;
    for (const auto &[Address, NumWords] : Functions)
      Created.push_back(&Image.addFunction("function_" + utohexstr(Address),
                                           Address, NumWords));
    for (BinaryFunction *Function : Created)
      ASSERT_FALSE(errorToBool(Function->disassemble()));
    BC.processInterproceduralReferences();
    for (BinaryFunction *Function : Created)
      ASSERT_FALSE(errorToBool(Function->buildCFG(/*AllocatorId=*/0)));
  }

  BinaryFunction &function(uint64_t Address) {
    return *Image.getBC().getBinaryFunctionAtAddress(Address);
  }

  /// addContinuation() for a function whose blocks were built from its
  /// code.
  bool addContinuation(BinaryFunction &Function) {
    return cantFail(bolt::addContinuation(Function));
  }

  /// Return the number of instructions that the function at \p Address has
  /// in its control flow graph.
  unsigned getNumInstructions(uint64_t Address) {
    unsigned Num = 0;
    for (const BinaryBasicBlock &BB : function(Address))
      Num += BB.getNumNonPseudos();
    return Num;
  }

  /// Return the symbol that the last instruction of the function at
  /// \p Address branches to without a call, if it is such a branch.
  const MCSymbol *getContinuation(uint64_t Address) {
    BinaryFunction &Function = function(Address);
    BinaryContext &BC = Image.getBC();
    BinaryBasicBlock *BB =
        Function.getBasicBlockContainingOffset(Function.getSize() - 4);
    if (!BB)
      return nullptr;
    const MCInst *Last = BB->getLastNonPseudoInstr();
    if (!Last || !BC.MIB->isTailCall(*Last))
      return nullptr;
    return BC.MIB->getTargetSymbol(*Last);
  }

  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  /// Addresses that have a name of their own before the functions get
  /// theirs, like a symbol of the input that is not that of a function.
  std::vector<uint64_t> OtherNames;

private:
  std::vector<std::pair<uint64_t, uint64_t>> Functions;
};

TEST_F(ContinuationTest, FunctionsThatEnd) {
  const uint64_t Returns = addFunction({a64::nop(), a64::ret()});
  // The returns that check the address first, with either key.
  const uint64_t ReturnsChecked = addFunction({a64::nop(), a64::retaa()});
  const uint64_t ReturnsCheckedB = addFunction({a64::retab()});
  uint64_t Address = here();
  const uint64_t Branches = addFunction({a64::b(Address, Returns)});
  const uint64_t BranchesToRegister = addFunction({a64::br(16)});
  const uint64_t Traps = addFunction({a64::brk(1)});
  create();

  for (const uint64_t Function : {Returns, ReturnsChecked, ReturnsCheckedB,
                                  Branches, BranchesToRegister, Traps}) {
    const unsigned NumInstructions = getNumInstructions(Function);
    EXPECT_TRUE(addContinuation(function(Function)));
    // Nothing is added to such a function.
    EXPECT_EQ(getNumInstructions(Function), NumInstructions);
  }
}

TEST_F(ContinuationTest, FunctionsThatDoNotEnd) {
  // After a conditional branch, BOLT expects code that cannot be reached.
  uint64_t Address = here();
  const uint64_t EndsInConditionalBranch =
      addFunction({a64::nop(), a64::cbz(0, Address + 4, Address)});
  Address = here();
  const uint64_t EndsInFlagsBranch =
      addFunction({a64::nop(), a64::bcond(Address + 4, Address)});
  Address = here();
  const uint64_t EndsInBitBranch =
      addFunction({a64::nop(), a64::tbz(0, 3, Address + 4, Address)});
  // Where execution continues past the function without a call, what
  // follows can expect any register to have its value, and a branch that has
  // to reach far changes a register.
  const uint64_t FallsThrough = addFunction({a64::nop(), a64::mov(1, 2)});
  // A trap that a debugger continues after.
  const uint64_t EndsInDebuggerTrap = addFunction({a64::brk(0xf000)});
  addFunction({a64::ret()});
  create();

  for (const uint64_t Function :
       {EndsInConditionalBranch, EndsInFlagsBranch, EndsInBitBranch,
        FallsThrough, EndsInDebuggerTrap}) {
    const unsigned NumInstructions = getNumInstructions(Function);
    EXPECT_FALSE(addContinuation(function(Function)));
    EXPECT_EQ(getNumInstructions(Function), NumInstructions);
    EXPECT_EQ(getContinuation(Function), nullptr);
  }
}

TEST_F(ContinuationTest, FunctionsThatEndInACall) {
  const uint64_t Callee = addFunction({a64::ret()});
  // The call can return: execution continues with what follows the
  // function in the input.
  uint64_t Address = here();
  const uint64_t EndsInCall =
      addFunction({a64::nop(), a64::bl(Address + 4, Callee)});
  // The function that follows has another name as well: the branch goes to
  // the symbol of the function.
  OtherNames.push_back(here());
  const uint64_t EndsInCallThroughRegister = addFunction({a64::blr(8)});
  // Nothing follows the last function of the section.
  Address = here();
  const uint64_t Last = addFunction({a64::bl(Address, Callee)});
  const uint64_t End = here();
  create();
  BinaryContext &BC = Image.getBC();

  EXPECT_EQ(getContinuation(EndsInCall), nullptr);
  EXPECT_TRUE(addContinuation(function(EndsInCall)));
  EXPECT_EQ(getNumInstructions(EndsInCall), 3u);
  EXPECT_EQ(getContinuation(EndsInCall),
            function(EndsInCallThroughRegister).getSymbol());

  EXPECT_TRUE(addContinuation(function(EndsInCallThroughRegister)));
  EXPECT_EQ(getNumInstructions(EndsInCallThroughRegister), 2u);
  EXPECT_EQ(getContinuation(EndsInCallThroughRegister),
            function(Last).getSymbol());

  EXPECT_EQ(BC.getBinaryDataAtAddress(End), nullptr);
  EXPECT_TRUE(addContinuation(function(Last)));
  EXPECT_EQ(getNumInstructions(Last), 2u);
  const MCSymbol *Continuation = getContinuation(Last);
  ASSERT_NE(Continuation, nullptr);
  const BinaryData *EndData = BC.getBinaryDataAtAddress(End);
  ASSERT_NE(EndData, nullptr);
  EXPECT_EQ(EndData->getSymbol(), Continuation);
}

TEST_F(ContinuationTest, BlocksThatDoNotEndLikeTheCode) {
  const uint64_t Callee = addFunction({a64::ret()});
  uint64_t Address = here();
  const uint64_t HasSuccessor =
      addFunction({a64::nop(), a64::bl(Address + 4, Callee)});
  Address = here();
  const uint64_t Continued = addFunction({a64::bl(Address, Callee)});
  addFunction({a64::ret()});
  create();

  // The block of the call got a successor: nothing in the code says so.
  BinaryFunction &First = function(HasSuccessor);
  BinaryBasicBlock *BB = First.getBasicBlockContainingOffset(4);
  ASSERT_NE(BB, nullptr);
  BB->addSuccessor(BB);
  Expected<bool> Result = bolt::addContinuation(First);
  ASSERT_FALSE(Result);
  EXPECT_EQ(toString(Result.takeError()),
            "internal error: the code of function_" + utohexstr(HasSuccessor) +
                " ends in a call, and its last block does not");

  // A function has its continuation once: after it, the block ends in a
  // branch.
  EXPECT_TRUE(addContinuation(function(Continued)));
  Result = bolt::addContinuation(function(Continued));
  ASSERT_FALSE(Result);
  consumeError(Result.takeError());
}

TEST_F(ContinuationTest, FunctionWithoutAnInstruction) {
  addFunction({a64::ret()});
  const uint64_t Address = addFunction({a64::ret()});
  create();
  BinaryFunction &Function = function(Address);
  EXPECT_TRUE(addContinuation(Function));
  // The return before the function does not end it.
  Function.setSize(2);
  EXPECT_FALSE(addContinuation(Function));
  Function.setSize(0);
  EXPECT_FALSE(addContinuation(Function));
}

#endif // AARCH64_AVAILABLE

} // namespace
