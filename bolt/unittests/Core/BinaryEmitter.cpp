//===- bolt/unittests/Core/BinaryEmitter.cpp ------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests that the emitter writes for a function what the passes that lay out the
// output expect it to write.
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Core/BinaryEmitter.h"
#include "AArch64TestImage.h"
#include "bolt/Core/BinaryFunction.h"
#include "llvm/MC/MCSection.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/Endian.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

/// A function that loads constants into registers which cannot hold an
/// address, in an image whose code moves without relocations. Such a load
/// has no form that reaches a distant address: it keeps its form and reads
/// a copy of the constant that is emitted after the code of its fragment
/// (BinaryFunction::LiteralCopy). The parameter is the offset of each
/// fragment in its section.
class LiteralCopyTest : public testing::TestWithParam<unsigned> {
protected:
  void SetUp() override {
    Text = &Image.addSection(".text", 0x2000);
    Constants = &Image.addSection(".rodata", 0x8000,
                                  AArch64TestImage::SectionKind::Constants);
    // Constants of 4, 8, 16 and 8 bytes. No two bytes are the same.
    for (unsigned I = 0; I < 0x28; ++I)
      Constants->emitBytes({static_cast<uint8_t>(0x80 + I)});
    Function = Text->here();
  }

  static constexpr uint64_t Float = 0x8000;
  static constexpr uint64_t Double = 0x8008;
  static constexpr uint64_t Vector = 0x8010;
  static constexpr uint64_t OtherDouble = 0x8020;

  /// Add a load of the \p Size bytes at \p Address to the function.
  void load(unsigned Reg, uint64_t Address, unsigned Size) {
    Text->emit(a64::ldrLiteralVector(Reg, Text->here(), Address, Size));
  }

  /// Give the function a control flow graph, split it before the
  /// instructions that the input has at \p SplitPoints, and emit each
  /// fragment into a section of its own.
  void emit(std::vector<uint64_t> SplitPoints = {}) {
    ASSERT_TRUE(Image.create());
    BinaryContext &BC = Image.getBC();
    BC.setCodeMovementMode(CodeMovementMode::EntryRedirect);
    BF =
        &Image.addFunction("function", Function, (Text->here() - Function) / 4);
    ASSERT_FALSE(errorToBool(BF->disassemble()));
    ASSERT_FALSE(errorToBool(BF->buildCFG(/*AllocatorId=*/0)));
    ASSERT_TRUE(BF->isSimple());

    BinaryFunction::BasicBlockOrderType Order(BF->getLayout().block_begin(),
                                              BF->getLayout().block_end());
    for (BinaryBasicBlock *BB : Order)
      BB->setFragmentNum(
          FragmentNum(llvm::count_if(SplitPoints, [&](uint64_t Address) {
            return Function + BB->getOffset() >= Address;
          })));
    BF->getLayout().update(Order);
    ASSERT_EQ(BF->getLayout().fragment_size(), SplitPoints.size() + 1);

    // Where a pass that lays out the output expects each fragment to end. The
    // pass makes the query before the emitter runs, which gives the loads of a
    // split fragment the symbols of the copies of that fragment.
    for (const FunctionFragment &FF : BF->getLayout().fragments()) {
      uint64_t NumInsts = 0;
      for (const BinaryBasicBlock *BB : FF)
        NumInsts += BB->getNumNonPseudos();
      LaidOutEnd.push_back(
          BF->layoutLiteralCopies(FF, GetParam() + 4 * NumInsts));
    }

    SmallString<0> Object;
    raw_svector_ostream OS(Object);
    std::unique_ptr<MCStreamer> Streamer = BC.createStreamer(OS);
    Streamer->initSections(*BC.STI);
    for (FunctionFragment &FF : BF->getLayout().fragments()) {
      MCSection *Section = BC.getCodeSection(
          (".text.fragment." + Twine(FF.getFragmentNum().get())).str());
      Section->setHasInstructions(true);
      Streamer->switchSection(Section);
      Streamer->emitZeros(GetParam());
      emitFunctionBody(*Streamer, *BF, FF, /*EmitCodeOnly=*/false);
    }
    Streamer->finish();
    ASSERT_FALSE(BC.Ctx->hadError());

    Expected<std::unique_ptr<object::ObjectFile>> ObjOrErr =
        object::ObjectFile::createObjectFile(
            MemoryBufferRef(Object.str(), "object"));
    if (!ObjOrErr)
      FAIL() << "cannot read what was emitted: "
             << toString(ObjOrErr.takeError());
    Emitted.resize(SplitPoints.size() + 1);
    for (const object::SectionRef &Section : (*ObjOrErr)->sections()) {
      StringRef Name = cantFail(Section.getName());
      unsigned Num;
      if (Name.consume_front(".text.fragment.") && !Name.getAsInteger(10, Num))
        Emitted[Num] = cantFail(Section.getContents()).str();
    }
  }

  /// Check what was emitted for the fragment \p Num, which has the
  /// \p NumInsts instructions that the input has at \p Address. It has to
  /// have a copy of each of \p Sizes bytes after its code, in this order.
  void checkFragment(unsigned Num, uint64_t Address, uint64_t NumInsts,
                     std::initializer_list<uint64_t> Sizes) {
    ASSERT_LT(Num, Emitted.size()) << "the function was not emitted";
    const RawCodeHandler &Handler = Image.getBC().getRawCodeHandler();
    const std::string &Bytes = Emitted[Num];
    const uint64_t CodeEnd = GetParam() + 4 * NumInsts;
    ASSERT_GE(Bytes.size(), CodeEnd);

    // A copy is aligned to its size.
    uint64_t End = CodeEnd;
    for (uint64_t Size : Sizes)
      End = alignTo(End, Size) + Size;
    EXPECT_EQ(Bytes.size(), End);

    // The emitter ends the fragment where the layout expects its end.
    EXPECT_EQ(LaidOutEnd[Num], Bytes.size());

    // Each load reads, from a copy after the code of its fragment, the
    // bytes that the instruction reads in the input.
    for (uint64_t I = 0; I < NumInsts; ++I) {
      const uint64_t InputPC = Address + 4 * I;
      const std::optional<RawCodeHandler::PCRelativeLoad> InputLoad =
          Handler.matchPCRelativeLoad(
              support::endian::read32le(Text->Bytes.data() +
                                        (InputPC - Text->Address)),
              InputPC);
      if (!InputLoad)
        continue;
      const uint64_t PC = GetParam() + 4 * I;
      const std::optional<RawCodeHandler::PCRelativeLoad> Load =
          Handler.matchPCRelativeLoad(
              support::endian::read32le(Bytes.data() + PC), PC);
      ASSERT_TRUE(Load);
      EXPECT_EQ(Load->Size, InputLoad->Size);
      ASSERT_GE(Load->Address, CodeEnd);
      ASSERT_LE(Load->Address + Load->Size, Bytes.size());
      EXPECT_EQ(Load->Address % Load->Size, 0u);
      EXPECT_EQ(Bytes.substr(Load->Address, Load->Size),
                Constants->Bytes.substr(InputLoad->Address - Constants->Address,
                                        Load->Size))
          << "the load at 0x" << utohexstr(InputPC);
    }
  }

  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  AArch64TestImage::Section *Constants;
  uint64_t Function;
  BinaryFunction *BF = nullptr;
  /// The offset of the end of each fragment in its section, as
  /// BinaryFunction::layoutLiteralCopies() returns it.
  std::vector<uint64_t> LaidOutEnd;
  /// The bytes of the section of each fragment.
  std::vector<std::string> Emitted;
};

INSTANTIATE_TEST_SUITE_P(Offsets, LiteralCopyTest,
                         testing::Values(0u, 4u, 8u, 12u));

TEST_P(LiteralCopyTest, OneFragment) {
  load(0, Float, 4);
  load(1, Vector, 16);
  load(2, Double, 8);
  // A second load of a constant reads the copy of the first one.
  load(3, Float, 4);
  // A load of other bytes at the address of a constant has a copy of its
  // own.
  load(4, Double, 4);
  Text->emit(a64::ret());
  emit();

  ASSERT_TRUE(BF->hasLiteralCopies());
  checkFragment(0, Function, 6, {4, 16, 8, 4});
}

TEST_P(LiteralCopyTest, SplitFunction) {
  // The first fragment.
  const uint64_t ToSecond = Text->emit(a64::nop());
  const uint64_t ToThird = Text->emit(a64::nop());
  load(0, Float, 4);
  load(1, Vector, 16);
  load(2, Double, 8);
  Text->emit(a64::ret());
  // The second fragment loads a constant that the first one loads and one
  // of its own.
  const uint64_t Second = Text->here();
  load(1, Vector, 16);
  load(4, OtherDouble, 8);
  Text->emit(a64::ret());
  // The third fragment loads constants that the other two load, in another
  // order.
  const uint64_t Third = Text->here();
  load(4, OtherDouble, 8);
  load(0, Float, 4);
  load(1, Vector, 16);
  Text->emit(a64::ret());
  support::endian::write32le(&Text->Bytes[ToSecond - Text->Address],
                             a64::cbz(0, ToSecond, Second));
  support::endian::write32le(&Text->Bytes[ToThird - Text->Address],
                             a64::cbz(1, ToThird, Third));
  emit({Second, Third});

  // Each fragment has copies of the constants that its code loads, in the
  // order of the first load of each.
  checkFragment(0, Function, 6, {4, 16, 8});
  checkFragment(1, Second, 3, {16, 8});
  checkFragment(2, Third, 4, {8, 4, 16});
}

TEST_P(LiteralCopyTest, FunctionWithoutSuchALoad) {
  Text->emit({a64::nop(), a64::ret()});
  emit();

  EXPECT_FALSE(BF->hasLiteralCopies());
  checkFragment(0, Function, 2, {});
}

} // namespace

#endif // AARCH64_AVAILABLE
