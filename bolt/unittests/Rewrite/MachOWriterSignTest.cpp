//===- bolt/unittests/Rewrite/MachOWriterSignTest.cpp ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of what MachOWriterSign reads of the signature of an image and of
// what it signs. readSigningInfo() is given the signatures of two linkers and
// signatures in the layout of codesign. The latter are constructed here, by
// resignImage() and by changing fields of what it writes: codesign did not
// make them and no system has verified them. The ad hoc signature that
// writeSignature() writes is compared with the signatures that ld64.lld wrote
// into two images and, for bytes that no linker signed, with that of
// buildLinkerSignature(), the reference of the tests for what ld64.lld
// writes. The tests of MachOWriterInputs check that reference and the reader
// of the tests.
//
//===----------------------------------------------------------------------===//

#include "../../lib/Rewrite/MachOWriterSign.h"
#include "MachOTestUtils.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace llvm;
using namespace llvm::bolt::machotest;
using namespace llvm::bolt::macho_writer;
using namespace llvm::support::endian;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

static const char *const Resign = "re-sign the output with codesign to "
                                  "restore the original signing properties";

/// Offset of the CodeDirectory in \p Signature, a SuperBlob whose first blob
/// it is. The SuperBlob starts with magic, length and number of blobs; type
/// and offset of each blob follow. All numbers of a signature are big endian.
static size_t directoryOf(StringRef Signature) {
  return read32be(Signature.data() + 16);
}

/// The signature that resignImage() gives \p Image with \p Options.
static Expected<std::string> signatureWith(const TestImage &Image,
                                           const SignatureOptions &Options) {
  Expected<std::string> Bytes = resignImage(Image, Options);
  if (!Bytes)
    return Bytes.takeError();
  Expected<std::unique_ptr<TestImage>> Signed = TestImage::create(*Bytes);
  if (!Signed)
    return Signed.takeError();
  // The reader of the tests finds the hash of every page in it.
  Expected<CodeSignature> Parsed = readCodeSignature(**Signed);
  if (!Parsed)
    return Parsed.takeError();
  return (*Signed)->linkEditBytes(MachO::LC_CODE_SIGNATURE).str();
}

/// The notes of readSigningInfo() on \p Signature.
static std::vector<std::string> notesOf(StringRef Signature) {
  Expected<SigningInfo> Info = readSigningInfo(Signature);
  if (!Info) {
    ADD_FAILURE() << toString(Info.takeError());
    return {};
  }
  return Info->Notes;
}

// A linker signs ad hoc and has nothing to sign but the code: there is
// nothing that the output loses. Apple's ld leaves bytes after its SuperBlob
// in what the load command names.
TEST(MachOWriterSign, SignaturesOfLinkers) {
  for (auto [Name, Identifier] :
       {std::pair("lld-arm64-exe.yaml", "lld-arm64-exe"),
        std::pair("lld-arm64-dylib.yaml", "libfixture.dylib"),
        std::pair("apple-ld-arm64-exe.yaml", "t1"),
        std::pair("apple-ld-arm64-exe-dyld-info.yaml", "apple-legacy")}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const StringRef Signature = Image->linkEditBytes(MachO::LC_CODE_SIGNATURE);
    ASSERT_GE(Signature.size(), 20u);
    Expected<SigningInfo> Info = readSigningInfo(Signature);
    ASSERT_THAT_EXPECTED(Info, Succeeded());
    EXPECT_EQ(Info->Identifier, Identifier);
    EXPECT_THAT(Info->Notes, IsEmpty());

    // The CodeDirectory without a SuperBlob around it is a signature too.
    const size_t Directory = directoryOf(Signature);
    ASSERT_LE(Directory + 8, Signature.size());
    Info = readSigningInfo(Signature.substr(
        Directory, read32be(Signature.data() + Directory + 4)));
    ASSERT_THAT_EXPECTED(Info, Succeeded());
    EXPECT_EQ(Info->Identifier, Identifier);
    EXPECT_THAT(Info->Notes, IsEmpty());
  }
}

// The properties that the ad hoc signature of the output does not carry over.
// A note names each of them; the advice to sign again follows when a signing
// property is among them, and not for another layout of a plain ad hoc
// signature.
TEST(MachOWriterSign, Notes) {
  std::unique_ptr<TestImage> Plain = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Plain);
  const char *RequirementsSeal =
      "CodeDirectory: dropping seal for requirements (special slot -2)";
  struct {
    const char *Name;
    std::vector<std::string> Notes;
    SignatureOptions Options;
  } Cases[] = {
      {"ad hoc", {}, {}},
      {"second digest", {"dropping alternate CodeDirectory (slot 0x1000)"}, {}},
      {"requirement",
       {RequirementsSeal, "dropping requirements blob (slot 0x2)", Resign},
       {}},
      {"entitlements",
       {"CodeDirectory: dropping seal for XML entitlements (special slot -5)",
        "dropping XML entitlements blob (slot 0x5)", Resign},
       {}},
      {"hardened runtime",
       {"CodeDirectory: dropping signing flags 0x10000 (hardened runtime)",
        Resign},
       {}},
      {"library validation",
       {"CodeDirectory: dropping signing flags 0x2000 (library validation)",
        Resign},
       {}},
      {"team", {"CodeDirectory: dropping team identifier", Resign}, {}},
      {"identity",
       {"CodeDirectory: replacing a non-ad-hoc signature with an ad hoc "
        "signature",
        RequirementsSeal, "dropping requirements blob (slot 0x2)",
        "dropping CMS signature blob (slot 0x10000)", Resign},
       {}},
  };
  // codesign gives an ad hoc signature an empty set of requirements and a
  // CMS blob without a signature.
  Cases[0].Options.CMS = "";
  Cases[1].Options.CMS = "";
  Cases[1].Options.AlternateDirectory = true;
  Cases[2].Options.Requirement = "anchor";
  Cases[3].Options.Entitlements = "<plist><dict/></plist>";
  Cases[4].Options.Flags = MachO::CS_ADHOC | MachO::CS_RUNTIME;
  Cases[5].Options.Flags = MachO::CS_ADHOC | MachO::CS_REQUIRE_LV;
  Cases[6].Options.Team = "TEAM123456";
  Cases[7].Options.Flags = 0;
  Cases[7].Options.Requirement = "anchor";
  Cases[7].Options.CMS = "signature";
  for (auto &Case : Cases) {
    SCOPED_TRACE(Case.Name);
    Case.Options.Linker = false;
    Expected<std::string> Signature = signatureWith(*Plain, Case.Options);
    ASSERT_THAT_EXPECTED(Signature, Succeeded());
    Expected<SigningInfo> Info = readSigningInfo(*Signature);
    ASSERT_THAT_EXPECTED(Info, Succeeded());
    EXPECT_EQ(Info->Identifier, "lld-arm64-exe");
    EXPECT_THAT(Info->Notes, ElementsAreArray(Case.Notes));
  }
}

// Properties that resignImage() does not write: here fields of the
// CodeDirectory of a plain ad hoc signature in the layout of codesign are
// changed. The hashes stay as they are; readSigningInfo() does not check
// what they cover.
TEST(MachOWriterSign, NotesOfFieldsOfTheCodeDirectory) {
  using CD = MachO::CS_CodeDirectory;
  std::unique_ptr<TestImage> Plain = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Plain);
  SignatureOptions Options;
  Options.Linker = false;
  Options.CMS = "";
  Expected<std::string> AdHoc = signatureWith(*Plain, Options);
  ASSERT_THAT_EXPECTED(AdHoc, Succeeded());
  ASSERT_THAT(notesOf(*AdHoc), IsEmpty());
  const size_t Directory = directoryOf(*AdHoc);

  // The platform of a binary of the system.
  std::string Signature = *AdHoc;
  Signature[Directory + offsetof(CD, platform)] = 2;
  EXPECT_THAT(
      notesOf(Signature),
      ElementsAre("CodeDirectory: dropping signing platform 2", Resign));

  // A flag of the executable segment next to that of a main binary.
  Signature = *AdHoc;
  write64be(&Signature[Directory + offsetof(CD, execSegFlags)],
            MachO::CS_EXECSEG_MAIN_BINARY | MachO::CS_EXECSEG_ALLOW_UNSIGNED);
  EXPECT_THAT(
      notesOf(Signature),
      ElementsAre("CodeDirectory: dropping executable-segment flags 0x10",
                  Resign));

  // The hash of an Info.plist, which special slot -1 is for.
  Signature = *AdHoc;
  const size_t Hashes =
      Directory + read32be(&Signature[Directory + offsetof(CD, hashOffset)]);
  ASSERT_GE(read32be(&Signature[Directory + offsetof(CD, nSpecialSlots)]), 1u);
  Signature[Hashes - MachO::CS_SHA256_LEN] = 1;
  EXPECT_THAT(
      notesOf(Signature),
      ElementsAre("CodeDirectory: dropping seal for Info.plist (special "
                  "slot -1)",
                  Resign));

  // Other layouts of the same signature: hashes that are cut to 20 bytes,
  // and pages of 8 KiB, which takes half the hashes.
  Signature = *AdHoc;
  Signature[Directory + offsetof(CD, hashType)] =
      MachO::CS_HASHTYPE_SHA256_TRUNCATED;
  Signature[Directory + offsetof(CD, hashSize)] =
      MachO::CS_SHA256_TRUNCATED_LEN;
  EXPECT_THAT(notesOf(Signature),
              ElementsAre("CodeDirectory: replacing hash type 3 with SHA-256"));

  Signature = *AdHoc;
  Signature[Directory + offsetof(CD, pageSize)] = 13;
  const uint32_t Limit =
      read32be(&Signature[Directory + offsetof(CD, codeLimit)]);
  write32be(&Signature[Directory + offsetof(CD, nCodeSlots)],
            divideCeil(Limit, 8192));
  EXPECT_THAT(notesOf(Signature),
              ElementsAre("CodeDirectory: replacing page-size exponent 13 "
                          "with 12 (4 KiB)"));

  // A CodeDirectory of version 0x20500 has two more fields before the
  // identifier: the version of the hardened runtime and the offset of a
  // second table of hashes. They are added to the signature of the linker,
  // whose only blob is the CodeDirectory, and move what follows.
  Signature = Plain->linkEditBytes(MachO::LC_CODE_SIGNATURE).str();
  const size_t Linker = directoryOf(Signature);
  const char Runtime[8] = {0x00, 0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  Signature.insert(Linker + sizeof(CD), Runtime, sizeof(Runtime));
  write32be(&Signature[Linker + offsetof(CD, version)],
            MachO::CS_SUPPORTSRUNTIME);
  for (size_t Field :
       {size_t(4), Linker + offsetof(CD, length),
        Linker + offsetof(CD, hashOffset), Linker + offsetof(CD, identOffset)})
    write32be(&Signature[Field], read32be(&Signature[Field]) + 8);
  EXPECT_THAT(
      notesOf(Signature),
      ElementsAre("CodeDirectory: dropping runtime version 0xd0000", Resign));

  // A scatter vector describes code that is not in one piece. One entry
  // that ends the vector is added after the hashes of the linker: another
  // layout again.
  Signature = Plain->linkEditBytes(MachO::LC_CODE_SIGNATURE).str();
  const uint32_t Length = read32be(&Signature[Linker + offsetof(CD, length)]);
  ASSERT_EQ(Linker + Length, Signature.size());
  Signature.append(24, '\0');
  write32be(&Signature[Linker + offsetof(CD, scatterOffset)], Length);
  for (size_t Field : {size_t(4), Linker + offsetof(CD, length)})
    write32be(&Signature[Field], read32be(&Signature[Field]) + 24);
  EXPECT_THAT(notesOf(Signature),
              ElementsAre("CodeDirectory: dropping scatter vector"));
}

// writeSignature() writes what ld64.lld wrote: the signature of each image
// that it linked is written again for the bytes before it, with the
// identifier that readSigningInfo() finds.
TEST(MachOWriterSign, SignaturesOfLldAreWrittenAgain) {
  for (const char *Name : {"lld-arm64-exe.yaml", "lld-arm64-dylib.yaml"}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const std::optional<MachO::linkedit_data_command> Command =
        Image->linkEditData(MachO::LC_CODE_SIGNATURE);
    ASSERT_TRUE(Command);
    const StringRef Old = Image->linkEditBytes(MachO::LC_CODE_SIGNATURE);
    Expected<SigningInfo> Info = readSigningInfo(Old);
    ASSERT_THAT_EXPECTED(Info, Succeeded());
    Expected<uint32_t> Size = signatureSize(Command->dataoff, Info->Identifier);
    ASSERT_THAT_EXPECTED(Size, Succeeded());
    ASSERT_EQ(*Size, Old.size());
    const Segment *Text = Image->findSegment("__TEXT");
    ASSERT_NE(Text, nullptr);
    std::string File = Image->data().take_front(Command->dataoff).str();
    File.resize(File.size() + *Size, '\0');
    writeSignature(
        MutableArrayRef(reinterpret_cast<uint8_t *>(File.data()), File.size()),
        Command->dataoff, Info->Identifier, Text->Cmd.fileoff,
        Text->Cmd.filesize, Image->header().filetype == MachO::MH_EXECUTE);
    EXPECT_EQ(toHex(StringRef(File).drop_front(Command->dataoff)), toHex(Old));
  }
}

// The signature covers the bytes before it in pages of 4 KiB, of which
// the last can be shorter. A byte that changes changes the hash of its page.
TEST(MachOWriterSign, HashesFollowTheSignedBytes) {
  const StringRef Identifier = "id";
  struct {
    size_t CodeSize;
    uint32_t SignatureSize;
  } Cases[] = {
      {8192, 192}, // two pages
      {8292, 224}, // two pages and 100 bytes
  };
  for (const auto &Case : Cases) {
    SCOPED_TRACE("code of " + Twine(Case.CodeSize) + " bytes");
    Expected<uint32_t> Size = signatureSize(Case.CodeSize, Identifier);
    ASSERT_THAT_EXPECTED(Size, Succeeded());
    ASSERT_EQ(*Size, Case.SignatureSize);
    auto Sign = [&](StringRef Code) {
      std::string File = Code.str();
      File.resize(Code.size() + *Size, '\0');
      writeSignature(MutableArrayRef(reinterpret_cast<uint8_t *>(File.data()),
                                     File.size()),
                     Code.size(), Identifier, 0, 4096, /*MainExecutable=*/true);
      return File.substr(Code.size());
    };
    // Bytes that differ from page to page.
    std::string Code(Case.CodeSize, '\0');
    for (size_t I = 0; I != Code.size(); ++I)
      Code[I] = static_cast<char>(7 * I + (I >> 8));
    const std::string Old = Sign(Code);
    EXPECT_EQ(toHex(Old),
              toHex(buildLinkerSignature(Code, Identifier, 0, 4096, true)));

    // The last byte that is signed changes.
    Code.back() ^= 1;
    const std::string New = Sign(Code);
    EXPECT_EQ(toHex(New),
              toHex(buildLinkerSignature(Code, Identifier, 0, 4096, true)));
    // The hash of the last page ends the signature. It is the hash of the
    // new bytes of that page; nothing else is different.
    const size_t LastHash = *Size - MachO::CS_SHA256_LEN;
    const size_t LastPage = (divideCeil(Code.size(), 4096) - 1) * 4096;
    const std::array<uint8_t, 32> Hash =
        SHA256::hash(arrayRefFromStringRef(StringRef(Code).substr(LastPage)));
    EXPECT_EQ(toHex(StringRef(New).substr(LastHash)), toHex(Hash));
    EXPECT_NE(toHex(StringRef(Old).substr(LastHash)), toHex(Hash));
    EXPECT_EQ(toHex(StringRef(New).take_front(LastHash)),
              toHex(StringRef(Old).take_front(LastHash)));
  }

  // Values that the fields of a signature cannot hold.
  EXPECT_THAT_EXPECTED(
      signatureSize(uint64_t(1) << 32, Identifier),
      FailedWithMessage(HasSubstr("offset or identifier exceeds 32 bits")));
  EXPECT_THAT_EXPECTED(
      signatureSize(8192, StringRef("i\0d", 3)),
      FailedWithMessage(HasSubstr("identifier contains a NUL")));
}

TEST(MachOWriterSign, RejectedSignatures) {
  using CD = MachO::CS_CodeDirectory;
  std::unique_ptr<TestImage> Plain = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Plain);
  // The signature of the linker: a SuperBlob with one blob, the
  // CodeDirectory, whose hashes end it.
  const std::string Linker =
      Plain->linkEditBytes(MachO::LC_CODE_SIGNATURE).str();
  ASSERT_GE(Linker.size(), 20u);
  const size_t Directory = directoryOf(Linker);
  ASSERT_LE(Directory + sizeof(CD), Linker.size());
  const uint32_t Length = read32be(&Linker[Directory + offsetof(CD, length)]);
  const uint32_t NumPages =
      read32be(&Linker[Directory + offsetof(CD, nCodeSlots)]);
  // A signature with other bits in a field of 32 bits.
  auto With = [](std::string Signature, size_t Offset, uint32_t Value) {
    write32be(&Signature[Offset], Value);
    return Signature;
  };

  // Less than the header of a blob.
  EXPECT_THAT_EXPECTED(readSigningInfo(StringRef(Linker).take_front(7)),
                       FailedWithMessage(HasSubstr("truncated blob header")));
  // A SuperBlob that is longer than what the load command names.
  EXPECT_THAT_EXPECTED(readSigningInfo(With(Linker, 4, Linker.size() + 1)),
                       FailedWithMessage(HasSubstr("invalid blob length")));
  // Neither a SuperBlob nor a CodeDirectory.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(With(Linker, 0, MachO::CSMAGIC_REQUIREMENTS)),
      FailedWithMessage(
          HasSubstr("expected embedded signature or CodeDirectory")));
  // More blobs than the SuperBlob has room to list.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(With(Linker, 8, 1000)),
      FailedWithMessage(HasSubstr("truncated SuperBlob index")));
  // A blob that starts in the list of the blobs.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(With(Linker, 16, 12)),
      FailedWithMessage(HasSubstr("invalid blob offset for slot 0x0")));
  // A version from before the embedded signatures.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(With(Linker, Directory + offsetof(CD, version), 0x10000)),
      FailedWithMessage(
          HasSubstr("unsupported CodeDirectory version 0x10000")));
  // A size of the hashes that differs from the size of their type.
  std::string BadHash = Linker;
  BadHash[Directory + offsetof(CD, hashSize)] = MachO::CS_SHA1_LEN;
  EXPECT_THAT_EXPECTED(
      readSigningInfo(BadHash),
      FailedWithMessage(HasSubstr("unsupported hash type or invalid")));
  // One hash more than the CodeDirectory has room for, and one less than the
  // code has pages.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(
          With(Linker, Directory + offsetof(CD, nCodeSlots), NumPages + 1)),
      FailedWithMessage(HasSubstr("invalid CodeDirectory hash table")));
  EXPECT_THAT_EXPECTED(
      readSigningInfo(
          With(Linker, Directory + offsetof(CD, nCodeSlots), NumPages - 1)),
      FailedWithMessage(HasSubstr(
          "CodeDirectory code slot count does not match code limit")));
  // An identifier in the last byte of the last hash, which no terminator
  // follows.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(
          With(Linker, Directory + offsetof(CD, identOffset), Length - 1)),
      FailedWithMessage(
          HasSubstr("invalid or unterminated CodeDirectory identifier")));

  // The layout of codesign with entitlements: the CodeDirectory, the
  // requirements and the entitlements, in this order.
  SignatureOptions Options;
  Options.Linker = false;
  Options.Entitlements = "<plist><dict/></plist>";
  Expected<std::string> Signed = signatureWith(*Plain, Options);
  ASSERT_THAT_EXPECTED(Signed, Succeeded());
  ASSERT_EQ(read32be(Signed->data() + 8), 3u);
  const size_t First = directoryOf(*Signed);
  // A CodeDirectory that reaches eight bytes into the requirements.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(With(*Signed, First + offsetof(CD, length),
                           read32be(Signed->data() + First + 4) + 8)),
      FailedWithMessage(HasSubstr("overlapping blobs in SuperBlob")));
  // The requirements in the slot of the CodeDirectory.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(With(*Signed, 20, MachO::CSSLOT_CODEDIRECTORY)),
      FailedWithMessage(HasSubstr("duplicate slot 0x0")));
  // The CodeDirectory in the slot of a second one.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(
          With(*Signed, 12, MachO::CSSLOT_ALTERNATE_CODEDIRECTORIES)),
      FailedWithMessage(HasSubstr("missing primary CodeDirectory")));
  // Entitlements that do not start with the magic of entitlements.
  EXPECT_THAT_EXPECTED(
      readSigningInfo(With(*Signed, read32be(Signed->data() + 32),
                           MachO::CSMAGIC_REQUIREMENT)),
      FailedWithMessage(
          HasSubstr("unexpected blob magic for XML entitlements")));
}

//===----------------------------------------------------------------------===//
// The helpers of the tests
//===----------------------------------------------------------------------===//

// The two tests below check helpers of the tests, not the product: the
// reference for signatures and the reader of signatures, which the tests of
// the Mach-O writer rely on.

// The reference for signatures is checked against the linker it stands for.
TEST(MachOWriterInputs, LinkerSignatureOracleMatchesLld) {
  for (auto [Name, Identifier] :
       {std::pair("lld-arm64-exe.yaml", "lld-arm64-exe"),
        std::pair("lld-arm64-dylib.yaml", "libfixture.dylib")}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    Expected<CodeSignature> Signature = readCodeSignature(*Image);
    ASSERT_THAT_EXPECTED(Signature, Succeeded());
    EXPECT_EQ(Signature->Identifier, Identifier);
    Expected<std::string> Want = expectedLinkerSignature(*Image, Identifier);
    ASSERT_THAT_EXPECTED(Want, Succeeded());
    EXPECT_EQ(toHex(Image->linkEditBytes(MachO::LC_CODE_SIGNATURE)),
              toHex(*Want));
  }
}

// Apple's ld signs with the same hashes and flags but lays the blob out
// differently, so its bytes cannot be the reference for the output.
TEST(MachOWriterInputs, AppleLdSignatureVerifies) {
  for (auto [Name, Identifier] :
       {std::pair("apple-ld-arm64-exe.yaml", "t1"),
        std::pair("apple-ld-arm64-exe-dyld-info.yaml", "apple-legacy")}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    Expected<CodeSignature> Signature = readCodeSignature(*Image);
    ASSERT_THAT_EXPECTED(Signature, Succeeded());
    EXPECT_EQ(Signature->Identifier, Identifier);
    EXPECT_EQ(Signature->Flags, MachO::CS_ADHOC | MachO::CS_LINKER_SIGNED);
    EXPECT_EQ(Signature->DirectoryOffset, 20u);
    Expected<std::string> Lld = expectedLinkerSignature(*Image, Identifier);
    ASSERT_THAT_EXPECTED(Lld, Succeeded());
    EXPECT_NE(toHex(Image->linkEditBytes(MachO::LC_CODE_SIGNATURE)),
              toHex(*Lld));
  }
}
