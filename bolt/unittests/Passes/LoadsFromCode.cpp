//===- bolt/unittests/Passes/LoadsFromCode.cpp ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Passes/LoadsFromCode.h"
#include "AArch64TestImage.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

using SectionKind = AArch64TestImage::SectionKind;

/// An image with a section of code, which the tests fill with functions and
/// with bytes that belong to no function, and a section of constants.
class LoadsFromCodeTest : public testing::Test {
protected:
  void SetUp() override {
    Text = &Image.addSection(".text", 0x10000);
    Constants = &Image.addSection(".rodata", 0x20000, SectionKind::Constants);
    Constants->emit({0, 0, 0, 0});
  }

  /// The address of what is added next to the code section.
  uint64_t here() const { return Text->here(); }

  /// Add a function with the instructions \p Words and return its address. The
  /// \p NumPaddingWords words that are added next belong to it as far as the
  /// symbols show.
  uint64_t addFunction(std::initializer_list<uint32_t> Words,
                       unsigned NumPaddingWords = 0) {
    Functions.push_back({here(), Words.size(), NumPaddingWords});
    return Text->emit(Words);
  }

  /// Add \p NumWords words of zeros that belong to no function and return their
  /// address.
  uint64_t addData(unsigned NumWords) {
    const uint64_t Address = here();
    for (unsigned I = 0; I < NumWords; ++I)
      Text->emit(0);
    return Address;
  }

  /// Complete the image and look for the loads.
  void scan() {
    ASSERT_TRUE(Image.create());
    for (const FunctionInfo &F : Functions)
      Image
          .addFunction("function_" + utohexstr(F.Address), F.Address,
                       F.NumWords)
          .setMaxSize(4 * (F.NumWords + F.NumPaddingWords));
    Loads.scan(Image.getBC());
  }

  using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;

  /// Return the bytes that count as loaded, in the code section and in the
  /// 16 bytes before it and after it.
  Ranges loaded() const {
    Ranges Result;
    for (uint64_t Address = Text->Address - 16; Address < Text->here() + 16;
         ++Address) {
      if (!Loads.isLoaded(Address, Address + 1))
        continue;
      if (!Result.empty() && Result.back().second == Address)
        ++Result.back().second;
      else
        Result.emplace_back(Address, Address + 1);
    }
    return Result;
  }

  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  AArch64TestImage::Section *Constants;
  LoadsFromCode Loads;

private:
  struct FunctionInfo {
    uint64_t Address;
    uint64_t NumWords;
    unsigned NumPaddingWords;
  };
  std::vector<FunctionInfo> Functions;
};

TEST_F(LoadsFromCodeTest, NoLoads) {
  addFunction({a64::nop(), a64::ret()});
  scan();
  EXPECT_TRUE(loaded().empty());
  EXPECT_FALSE(Loads.isLoaded(0, UINT64_MAX));
}

TEST_F(LoadsFromCodeTest, PCRelativeLoads) {
  const uint64_t Address = here();
  const uint64_t K = Address + 4 * 8;
  addFunction({a64::ldrLiteral(0, Address, K),
               a64::ldrLiteral(1, Address + 4, K + 12, /*Size=*/4),
               a64::ldrswLiteral(2, Address + 8, K + 20),
               // A prefetch reads nothing.
               a64::prfmLiteral(Address + 12, K + 28),
               a64::ldrLiteralVector(0, Address + 16, K + 36, /*Size=*/4),
               a64::ldrLiteralVector(1, Address + 20, K + 44, /*Size=*/8),
               a64::ldrLiteralVector(2, Address + 24, K + 56, /*Size=*/16),
               a64::ret()});
  ASSERT_EQ(addData(20), K);
  scan();
  EXPECT_EQ(loaded(), Ranges({{K, K + 8},
                              {K + 12, K + 16},
                              {K + 20, K + 24},
                              {K + 36, K + 40},
                              {K + 44, K + 52},
                              {K + 56, K + 72}}));
  // A range counts as loaded if one byte of it is.
  EXPECT_TRUE(Loads.isLoaded(K + 7, K + 12));
  EXPECT_TRUE(Loads.isLoaded(K + 8, K + 13));
  EXPECT_FALSE(Loads.isLoaded(K + 8, K + 12));
  EXPECT_TRUE(Loads.isLoaded(Address, K + 1));
  EXPECT_FALSE(Loads.isLoaded(Address, K));
}

TEST_F(LoadsFromCodeTest, LoadsAcrossABranch) {
  // A function forms the address of another one and branches to a load
  // after the first instruction of a third one.
  const uint64_t Victim = addFunction({a64::nop(), a64::ret()});
  const uint64_t Former = here();
  const uint64_t Loader = Former + 4 * 3;
  addFunction({a64::adr(8, Former, Victim), a64::nop(),
               a64::b(Former + 8, Loader + 4)});
  ASSERT_EQ(addFunction({a64::nop(), a64::ldr(0, 8), a64::ret()}), Loader);
  // The same inside one function, with the load more than four
  // instructions after the one that forms the address.
  const uint64_t Second = addFunction({a64::nop(), a64::ret()});
  const uint64_t Far = here();
  addFunction({a64::adr(8, Far, Second), a64::cbz(0, Far + 4, Far + 28),
               a64::nop(), a64::nop(), a64::nop(), a64::nop(), a64::ret(),
               a64::ldrb(0, 8), a64::ret()});
  // The code at the target of the branch loads another value into the
  // register before the load through it: nothing but its age ends
  // the address of a register, as inside a function.
  const uint64_t Third = addFunction({a64::nop(), a64::ret()});
  const uint64_t Other = here();
  addFunction({a64::adr(8, Other, Third), a64::cbz(0, Other + 4, Other + 28),
               a64::nop(), a64::nop(), a64::nop(), a64::nop(), a64::ret(),
               a64::ldr(8, 9), a64::ldr(0, 8), a64::ret()});
  scan();
  EXPECT_EQ(
      loaded(),
      Ranges({{Victim, Victim + 8}, {Second, Second + 1}, {Third, Third + 8}}));
}

TEST_F(LoadsFromCodeTest, LoadsThroughAnAddress) {
  const uint64_t Address = here();
  const uint64_t K = Address + 4 * 13;
  addFunction(
      {a64::adr(1, Address, K), a64::ldr(0, 1), a64::ldrb(0, 1, 12),
       // A store reads nothing.
       a64::str(0, 1, 16),
       // The address is followed over four instructions.
       a64::ldr(0, 1, 24), a64::ldr(0, 1, 40), a64::adrp(2, Address + 24, K),
       a64::addImm(2, 2, K & 0xfff), a64::ldr(0, 2, 48),
       // A register that no instruction of the function set to an
       // address.
       a64::ldr(0, 3),
       // Register 31 is the zero register in the first instruction
       // and the stack pointer in the second one.
       a64::adr(31, Address + 40, K + 64), a64::ldr(0, 31, 8), a64::ret()});
  ASSERT_EQ(addData(20), K);
  scan();
  EXPECT_EQ(
      loaded(),
      Ranges(
          {{K, K + 8}, {K + 12, K + 13}, {K + 24, K + 32}, {K + 48, K + 56}}));
}

TEST_F(LoadsFromCodeTest, OtherLoads) {
  const uint64_t Address = here();
  const uint64_t K = Address + 4 * 9;
  addFunction({a64::adr(1, Address, K + 16), a64::ldur(0, 1, -8),
               a64::adr(2, Address + 8, K + 32), a64::ldp(3, 4, 2, 16),
               // An exclusive load counts with twice its size: some of them
               // load a pair.
               a64::adr(5, Address + 16, K + 80), a64::ldxr(0, 5),
               // A load of vectors counts as a load of four of them.
               a64::adr(6, Address + 24, K + 112), a64::ld1(0, 6), a64::ret()});
  ASSERT_EQ(addData(48), K);
  scan();
  EXPECT_EQ(loaded(), Ranges({{K + 8, K + 16},
                              {K + 48, K + 64},
                              {K + 80, K + 96},
                              {K + 112, K + 176}}));
}

TEST_F(LoadsFromCodeTest, Tables) {
  // A load with an offset in a register, or one that moves on to the next
  // element, reads a table. Where a table ends is not known: what has the
  // address counts as loaded up to its end. Here that is a symbol in the
  // code section, which has four words and two more up to the next symbol.
  const uint64_t Table = addFunction({0, 0, 0, 0}, /*NumPaddingWords=*/2);
  addData(2);
  const uint64_t Next = addFunction({a64::ret()});
  ASSERT_EQ(Next, Table + 24);
  // Bytes that no symbol has.
  const uint64_t Unnamed = addData(8);
  uint64_t Address = here();
  addFunction(
      {a64::adr(1, Address, Table + 8), a64::ldrIndexed(0, 1, 2), a64::ret()});
  Address = here();
  addFunction({a64::adr(1, Address, Unnamed), a64::ldrIndexed(0, 1, 2),
               a64::adr(3, Address + 8, Unnamed + 16),
               a64::ldrPostIndex(0, 3, 8), a64::ret()});
  scan();
  EXPECT_EQ(loaded(), Ranges({{Table + 8, Table + 24},
                              {Unnamed, Unnamed + 8},
                              {Unnamed + 16, Unnamed + 24}}));
}

TEST_F(LoadsFromCodeTest, OtherSections) {
  // Loads of constants in a section of data.
  const uint64_t Address = here();
  addFunction({a64::ldrLiteral(0, Address, Constants->Address),
               a64::adr(1, Address + 4, Constants->Address + 8), a64::ldr(0, 1),
               a64::ldur(0, 1, -8), a64::ret()});
  scan();
  EXPECT_TRUE(loaded().empty());
  EXPECT_FALSE(Loads.isLoaded(0, UINT64_MAX));
}

TEST_F(LoadsFromCodeTest, EndsOfTheCodeSection) {
  // Loads of 8 bytes of which 4 are in the code section: at its start and
  // at its end.
  const uint64_t Address = here();
  const uint64_t End = Address + 4 * 7;
  addFunction({a64::adr(1, Address, Address - 4), a64::ldr(0, 1),
               a64::adr(2, Address + 8, End - 4), a64::ldr(0, 2), a64::ret()});
  addData(2);
  ASSERT_EQ(here(), End);
  scan();
  EXPECT_EQ(loaded(), Ranges({{Address - 4, Address + 4}, {End - 4, End + 4}}));
}

TEST_F(LoadsFromCodeTest, EndsOfTheCodeSectionWithSignedOffsets) {
  const uint64_t Address = here();
  const uint64_t End = Address + 4 * 7;
  addFunction({a64::adr(1, Address, Address + 4), a64::ldur(0, 1, -8),
               a64::adr(2, Address + 8, End - 12), a64::ldur(0, 2, 8),
               a64::ret()});
  addData(2);
  ASSERT_EQ(here(), End);
  scan();
  EXPECT_EQ(loaded(), Ranges({{Address - 4, Address + 4}, {End - 4, End + 4}}));
}

TEST_F(LoadsFromCodeTest, RangesThatOverlap) {
  const uint64_t Address = here();
  const uint64_t K = Address + 4 * 8;
  addFunction({// A load of 64 bytes, and loads of bytes in it.
               a64::adr(1, Address, K), a64::ld1(0, 1), a64::ldr(0, 1, 8),
               a64::ldrb(0, 1, 40),
               // Loads that follow each other.
               a64::ldrLiteral(0, Address + 16, K + 72),
               a64::ldrLiteral(0, Address + 20, K + 80),
               a64::ldrLiteral(0, Address + 24, K + 76), a64::ret()});
  ASSERT_EQ(addData(24), K);
  scan();
  EXPECT_EQ(loaded(), Ranges({{K, K + 64}, {K + 72, K + 88}}));
}

} // namespace

#endif // AARCH64_AVAILABLE
