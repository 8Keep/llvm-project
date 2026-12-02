//===- bolt/unittests/Rewrite/MachOWriter.cpp -----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOWriter.h"
#include "MachOTestUtils.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Endian.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using namespace llvm::support::endian;
using ::testing::HasSubstr;

/// The page size of an arm64 image.
const uint64_t Page = 0x4000;

static std::string createFailure(const TestImage &In) {
  auto Writer = MachOWriter::create(In.object());
  if (!Writer)
    return toString(Writer.takeError());
  ADD_FAILURE() << "create() accepted the input";
  return {};
}

/// Parse a synthetic image.
static std::unique_ptr<TestImage> build(const ImageSpec &Spec,
                                        ImageLayout *Layout = nullptr) {
  Expected<std::unique_ptr<TestImage>> Image =
      TestImage::create(buildImage(Spec, Layout), "synthetic");
  if (!Image) {
    ADD_FAILURE() << "bad synthetic image: " << toString(Image.takeError());
    return nullptr;
  }
  return std::move(*Image);
}

//===----------------------------------------------------------------------===//
// The inputs themselves
//===----------------------------------------------------------------------===//

namespace {

const char *const Fixtures[] = {"apple-ld-arm64-exe.yaml",
                                "apple-ld-arm64-exe-dyld-info.yaml",
                                "lld-arm64-exe.yaml", "lld-arm64-dylib.yaml"};

// The test's reader of chained fixups and that of llvm::object find the
// same fixups; function starts have the canonical encoding. This checks the
// readers of the tests, which the tests of the writer rely on.
TEST(MachOWriterInputs, ReadersAgree) {
  std::vector<std::unique_ptr<TestImage>> Images;
  for (const char *Name : Fixtures)
    Images.push_back(loadFixture(Name));
  Images.push_back(build(ImageSpec()));
  ImageSpec WithDyldInfo;
  WithDyldInfo.ChainedFixups = false;
  WithDyldInfo.HasStabs = true;
  Images.push_back(build(WithDyldInfo));
  for (const std::unique_ptr<TestImage> &Image : Images) {
    ASSERT_TRUE(Image);
    SCOPED_TRACE(Image->object().getFileName().str());
    Expected<DyldTables> Tables = readDyldTables(*Image);
    ASSERT_THAT_EXPECTED(Tables, Succeeded());
    Expected<std::vector<uint64_t>> Starts = readFunctionStarts(*Image);
    ASSERT_THAT_EXPECTED(Starts, Succeeded());
    EXPECT_EQ(toHex(encodeFunctionStarts(*Starts, Image->imageBase())),
              toHex(Image->linkEditBytes(MachO::LC_FUNCTION_STARTS)));
    if (!Image->findCommand(MachO::LC_DYLD_CHAINED_FIXUPS)) {
      EXPECT_FALSE(Tables->Rebases.empty());
      EXPECT_FALSE(Tables->Binds.empty());
      continue;
    }
    Expected<ChainedFixups> Fixups = readChainedFixups(*Image);
    ASSERT_THAT_EXPECTED(Fixups, Succeeded());
    ASSERT_EQ(Fixups->Fixups.size(), Tables->ChainedFixups.size());
    EXPECT_FALSE(Fixups->Fixups.empty());
    for (size_t I = 0, E = Fixups->Fixups.size(); I != E; ++I)
      EXPECT_EQ(StringRef(Fixups->Fixups[I]).split(' ').first,
                StringRef(Tables->ChainedFixups[I]).split(' ').first);
  }
}

TEST(MachOWriter, Queries) {
  for (const char *Name : Fixtures) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> In = loadFixture(Name);
    ASSERT_TRUE(In);
    Expected<std::unique_ptr<MachOWriter>> Writer =
        MachOWriter::create(In->object());
    ASSERT_THAT_EXPECTED(Writer, Succeeded());
    EXPECT_EQ((*Writer)->getImageBase(), In->imageBase());
    EXPECT_EQ((*Writer)->getPageSize(), Page);
    EXPECT_EQ((*Writer)->getNewSegmentAddress(),
              In->segments().back().Cmd.vmaddr);
  }
  EXPECT_EQ(MachOWriter::getSegmentCommandSize(0), 72u);
  EXPECT_EQ(MachOWriter::getSegmentCommandSize(3), 72u + 3 * 80);
}

} // namespace

//===----------------------------------------------------------------------===//
// Inputs the writer has to reject
//===----------------------------------------------------------------------===//

/// The error for the image \p Spec describes, which llvm::object accepts.
static std::string rejection(const ImageSpec &Spec) {
  std::unique_ptr<TestImage> In = build(Spec);
  return In ? createFailure(*In) : std::string();
}

/// The error for the default synthetic image after \p Change to its bytes.
static std::string
rejectionAfter(function_ref<void(std::string &, const TestImage &)> Change,
               ImageSpec Spec = ImageSpec()) {
  std::string Bytes = buildImage(Spec);
  std::unique_ptr<TestImage> Good = build(Spec);
  if (!Good)
    return std::string();
  Change(Bytes, *Good);
  Expected<std::unique_ptr<TestImage>> In = TestImage::create(Bytes);
  if (!In) {
    ADD_FAILURE() << "llvm::object rejects the image, the writer is not "
                     "tested: "
                  << toString(In.takeError());
    return std::string();
  }
  return createFailure(**In);
}

namespace {

// The stabs of a function end with N_ENSYM. Apple's classic linker (ld64) up
// to version 760 gives it the size of the function, the linkers of Apple
// after it the address. A size is not an address: it does not make the image
// one that refers to __LINKEDIT.
TEST(MachOWriter, StabWithTheSizeOfAFunction) {
  ImageSpec Spec;
  Spec.FileType = MachO::MH_DYLIB;
  Spec.HasStabs = true;
  ImageLayout L;
  std::unique_ptr<TestImage> In = build(Spec, &L);
  ASSERT_TRUE(In);
  ASSERT_EQ(L.ImageBase, 0u);

  // The N_ENSYM of the image, which has the size 16.
  const MachO::symtab_command Table = In->object().getSymtabLoadCommand();
  std::optional<size_t> Stab;
  for (uint32_t I = 0; I != Table.nsyms; ++I) {
    const size_t Entry = Table.symoff + I * sizeof(MachO::nlist_64);
    if (uint8_t(In->data()[Entry + offsetof(MachO::nlist_64, n_type)]) ==
        MachO::N_ENSYM)
      Stab = Entry;
  }
  ASSERT_TRUE(Stab);
  auto WithSize = [&](uint64_t Size) -> std::unique_ptr<TestImage> {
    std::string Bytes = In->data().str();
    support::endian::write64le(
        &Bytes[*Stab + offsetof(MachO::nlist_64, n_value)], Size);
    Expected<std::unique_ptr<TestImage>> Image = TestImage::create(Bytes);
    if (!Image) {
      ADD_FAILURE() << toString(Image.takeError());
      return nullptr;
    }
    return std::move(*Image);
  };

  // An address of __LINKEDIT: the image is not rejected.
  std::unique_ptr<TestImage> Image = WithSize(L.LinkEditAddress + 8);
  ASSERT_TRUE(Image);
  EXPECT_THAT_EXPECTED(MachOWriter::create(Image->object()), Succeeded());
}

TEST(MachOWriterRejects, UnsupportedKindsOfFiles) {
  // An object file, arm64e, other CPUs.
  EXPECT_THAT(rejectionAfter([](std::string &Bytes, const TestImage &) {
                write32le(&Bytes[offsetof(MachO::mach_header_64, filetype)],
                          MachO::MH_OBJECT);
              }),
              HasSubstr("unsupported Mach-O file type"));
  EXPECT_THAT(rejectionAfter([](std::string &Bytes, const TestImage &) {
                write32le(&Bytes[offsetof(MachO::mach_header_64, cpusubtype)],
                          MachO::CPU_SUBTYPE_ARM64E);
              }),
              HasSubstr("arm64e"));
  EXPECT_THAT(rejectionAfter([](std::string &Bytes, const TestImage &) {
                write32le(&Bytes[offsetof(MachO::mach_header_64, cputype)],
                          MachO::CPU_TYPE_POWERPC64);
              }),
              HasSubstr("unsupported Mach-O CPU type"));
  EXPECT_THAT(rejectionAfter([](std::string &Bytes, const TestImage &) {
                write32le(&Bytes[offsetof(MachO::mach_header_64, cputype)],
                          MachO::CPU_TYPE_X86_64);
                write32le(&Bytes[offsetof(MachO::mach_header_64, cpusubtype)],
                          MachO::CPU_SUBTYPE_X86_64_ALL);
              }),
              HasSubstr("unsupported Mach-O CPU type"));

  // 32 bits; big endian.
  for (const char *Header : {"IsLittleEndian: true\n"
                             "FileHeader:\n"
                             "  magic: 0xFEEDFACE\n"
                             "  cputype: 0x7\n"
                             "  cpusubtype: 0x3\n",
                             "IsLittleEndian: false\n"
                             "FileHeader:\n"
                             "  magic: 0xFEEDFACF\n"
                             "  cputype: 0x1000012\n"
                             "  cpusubtype: 0x0\n"}) {
    std::string YAML =
        (Twine("--- !mach-o\n") + Header +
         "  filetype: 0x2\n"
         "  ncmds: 0\n"
         "  sizeofcmds: 0\n"
         "  flags: 0x85\n" +
         (StringRef(Header).contains("FEEDFACF") ? "  reserved: 0x0\n" : "") +
         "...\n")
            .str();
    std::unique_ptr<TestImage> In = imageFromYAML(YAML, "header only");
    ASSERT_TRUE(In);
    EXPECT_THAT(createFailure(*In), HasSubstr("64-bit little-endian"));
  }
}

TEST(MachOWriterRejects, UnsupportedLayout) {
  ImageSpec Spec;
  Spec.HasBoltSegment = true;
  EXPECT_THAT(rejection(Spec), HasSubstr("already processed"));

  Spec = ImageSpec();
  Spec.HasSegmentAfterLinkEdit = true;
  EXPECT_THAT(rejection(Spec),
              HasSubstr("__LINKEDIT must be the final segment"));

  // A section of __LINKEDIT, over bytes that are padding without it.
  Spec = ImageSpec();
  Spec.UnclaimedLinkEditBytes = std::string(8, '\0');
  Spec.LinkEditHasSection = true;
  EXPECT_THAT(rejection(Spec), HasSubstr("__LINKEDIT has sections"));

  // The file continues after __LINKEDIT.
  Spec = ImageSpec();
  Spec.TrailingBytes = std::string(16, '\0');
  EXPECT_THAT(rejection(Spec), HasSubstr("end at EOF"));

  // Bytes of __LINKEDIT that belong to no load command.
  Spec = ImageSpec();
  Spec.UnclaimedLinkEditBytes = "\x01\x02\x03\x04\x05\x06\x07\x08";
  EXPECT_THAT(rejection(Spec), HasSubstr("unclaimed bytes in __LINKEDIT"));

  // Tables of LC_DYSYMTAB other than the indirect symbols; relocations.
  Spec = ImageSpec();
  Spec.HasTableOfContents = true;
  EXPECT_THAT(rejection(Spec), HasSubstr("LC_DYSYMTAB"));
  Spec = ImageSpec();
  Spec.HasSectionRelocation = true;
  EXPECT_THAT(rejection(Spec), HasSubstr("section relocations"));
}

// A command the writer does not know, or one with a file offset it does not
// keep up to date: the error names the command.
TEST(MachOWriterRejects, UnsupportedLoadCommands) {
  struct {
    const char *Name;
    std::function<std::string(const ImageLayout &)> Make;
  } Cases[] = {
      {"LC_NOTE",
       [](const ImageLayout &L) {
         // Owner (16 bytes), offset and size (64 bits each) of data that is
         // in the pad after the load commands.
         return makeCommand(MachO::LC_NOTE,
                            {0x656e6f6e, 0, 0, 0,
                             static_cast<uint32_t>(L.EndOfCommands + 16), 0, 8,
                             0});
       }},
      {"LC_TWOLEVEL_HINTS",
       [](const ImageLayout &L) {
         return makeCommand(MachO::LC_TWOLEVEL_HINTS,
                            {static_cast<uint32_t>(L.UnclaimedOffset), 2});
       }},
      {"LC_LINKER_OPTIMIZATION_HINT",
       [](const ImageLayout &L) {
         return makeCommand(MachO::LC_LINKER_OPTIMIZATION_HINT,
                            {static_cast<uint32_t>(L.UnclaimedOffset), 8});
       }},
      {"LC_ATOM_INFO",
       [](const ImageLayout &L) {
         return makeCommand(MachO::LC_ATOM_INFO,
                            {static_cast<uint32_t>(L.UnclaimedOffset), 8});
       }},
      {"LC_ROUTINES_64",
       [](const ImageLayout &) {
         return makeCommand(MachO::LC_ROUTINES_64, std::vector<uint32_t>(16));
       }},
      {"LC_ENCRYPTION_INFO_64",
       [](const ImageLayout &L) {
         // Offset, size, cryptid: encrypted.
         return makeCommand(MachO::LC_ENCRYPTION_INFO_64,
                            {static_cast<uint32_t>(L.TextOffset), 16, 1, 0});
       }},
      // Not a load command at all.
      {"load command 0x7b",
       [](const ImageLayout &) { return makeCommand(0x7b, {0, 0}); }},
  };
  for (const auto &Case : Cases) {
    SCOPED_TRACE(Case.Name);
    ImageSpec Spec;
    Spec.UnclaimedLinkEditBytes = std::string(8, '\0');
    Spec.ExtraCommands = [&](const ImageLayout &L) {
      return std::vector<std::string>{Case.Make(L)};
    };
    EXPECT_THAT(rejection(Spec), HasSubstr(Case.Name));
  }

  // Commands that only take space are fine, and so is an image that could
  // be encrypted and is not.
  ImageSpec Spec;
  Spec.ExtraCommands = [](const ImageLayout &L) {
    return std::vector<std::string>{
        makeRPathCommand("@loader_path/../lib"),
        makeCommand(MachO::LC_ENCRYPTION_INFO_64,
                    {static_cast<uint32_t>(L.TextOffset), 16, 0, 0})};
  };
  std::unique_ptr<TestImage> In = build(Spec);
  ASSERT_TRUE(In);
  EXPECT_THAT_EXPECTED(MachOWriter::create(In->object()), Succeeded());
}

// Tables that contradict themselves or the rest of the file.
TEST(MachOWriterRejects, InconsistentTables) {
  auto Fixups = [](const TestImage &Image) {
    return Image.linkEditData(MachO::LC_DYLD_CHAINED_FIXUPS)->dataoff;
  };
  // Chained fixups: one segment too many or too few; the starts, the
  // imports, the symbols or the starts of a segment are outside of the data.
  // The starts have to be before the imports, and one check has both.
  for (int Delta : {1, -1})
    EXPECT_THAT(rejectionAfter([&](std::string &Bytes, const TestImage &Image) {
                  char *Count = &Bytes[Fixups(Image) + 32];
                  write32le(Count, read32le(Count) + Delta);
                }),
                HasSubstr("chained segment count"));
  const std::pair<unsigned, const char *> Fields[] = {
      {offsetof(MachO::dyld_chained_fixups_header, starts_offset),
       "chained starts offset"},
      {offsetof(MachO::dyld_chained_fixups_header, imports_offset),
       "chained starts offset"},
      {offsetof(MachO::dyld_chained_fixups_header, symbols_offset),
       "chained imports or symbols extent"}};
  for (const auto &Case : Fields)
    EXPECT_THAT(rejectionAfter([&](std::string &Bytes, const TestImage &Image) {
                  write32le(&Bytes[Fixups(Image) + Case.first], 0x10000);
                }),
                HasSubstr(Case.second))
        << "field at " << Case.first;
  EXPECT_THAT(rejectionAfter([&](std::string &Bytes, const TestImage &Image) {
                // seg_info_offset of __DATA, the third segment.
                write32le(&Bytes[Fixups(Image) + 32 + 4 + 2 * 4], 0x10000);
              }),
              HasSubstr("chained segment record offset"));

  // Function starts: a delta that does not end.
  EXPECT_THAT(rejectionAfter([](std::string &Bytes, const TestImage &Image) {
                MachO::linkedit_data_command Starts =
                    *Image.linkEditData(MachO::LC_FUNCTION_STARTS);
                memset(&Bytes[Starts.dataoff], 0x80, Starts.datasize);
              }),
              HasSubstr("LC_FUNCTION_STARTS delta"));

  // An indirect symbol that is not in the symbol table.
  EXPECT_THAT(rejectionAfter([](std::string &Bytes, const TestImage &Image) {
                const MachO::dysymtab_command Table =
                    Image.object().getDysymtabLoadCommand();
                write32le(&Bytes[Table.indirectsymoff], 1000);
              }),
              HasSubstr("indirect symbol index outside LC_SYMTAB"));

  // A symbol whose name is not in the string table.
  EXPECT_THAT(rejectionAfter([](std::string &Bytes, const TestImage &Image) {
                const MachO::symtab_command Table =
                    Image.object().getSymtabLoadCommand();
                write32le(&Bytes[Table.symoff], Table.strsize + 100);
              }),
              HasSubstr("unterminated LC_SYMTAB string"));
}

} // namespace
