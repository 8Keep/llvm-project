//===- bolt/unittests/Rewrite/MachOTestUtils.cpp --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MachOTestUtils.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ObjectYAML/yaml2obj.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Testing/Support/SupportHelpers.h"
#include "gtest/gtest.h"
#include <array>
#include <cstddef>
#include <cstring>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using namespace llvm::support::endian;

extern const char *TestMainArgv0;

namespace {

/// Collects the bytes of a file or of a part of it.
class ByteBuffer {
  std::string Data;

public:
  std::string take() { return std::move(Data); }

  void be32(uint32_t V) {
    char Bytes[4];
    write32be(Bytes, V);
    Data.append(Bytes, sizeof(Bytes));
  }
  void bytes(StringRef S) { Data.append(S.data(), S.size()); }
  void alignTo(size_t Alignment) {
    Data.resize(llvm::alignTo(Data.size(), Alignment), '\0');
  }
};

} // namespace

template <typename... Ts>
static Error makeError(const char *Format, Ts &&...Args) {
  return createStringError(inconvertibleErrorCode(),
                           formatv(Format, std::forward<Ts>(Args)...).str());
}

/// Return \p Size bytes of \p Data at \p Offset, or an error that names
/// \p What.
static Expected<StringRef> slice(StringRef Data, uint64_t Offset, uint64_t Size,
                                 const char *What) {
  if (Offset > Data.size() || Size > Data.size() - Offset)
    return makeError("{0} is outside of its container: offset {1}, size {2}",
                     What, Offset, Size);
  return Data.substr(Offset, Size);
}

/// Return the string at \p Offset of \p Data, without its terminator.
static Expected<StringRef> cstringAt(StringRef Data, uint64_t Offset,
                                     const char *What) {
  size_t End = Offset < Data.size() ? Data.find('\0', Offset) : StringRef::npos;
  if (End == StringRef::npos)
    return makeError("{0} at offset {1} is not terminated", What, Offset);
  return Data.slice(Offset, End);
}

static StringRef fixedName(const char *Name) {
  return StringRef(Name, strnlen(Name, 16));
}

StringRef Segment::name() const { return fixedName(Cmd.segname); }

StringRef machotest::sectionName(const MachO::section_64 &S) {
  return fixedName(S.sectname);
}

//===----------------------------------------------------------------------===//
// TestImage
//===----------------------------------------------------------------------===//

Expected<std::unique_ptr<TestImage>> TestImage::create(StringRef Bytes,
                                                       StringRef Name) {
  std::unique_ptr<TestImage> Image(new TestImage());
  Image->Buffer = MemoryBuffer::getMemBufferCopy(Bytes, Name);
  Expected<std::unique_ptr<object::MachOObjectFile>> ObjOrErr =
      object::ObjectFile::createMachOObjectFile(
          Image->Buffer->getMemBufferRef());
  if (!ObjOrErr)
    return ObjOrErr.takeError();
  Image->Obj = std::move(*ObjOrErr);

  const object::MachOObjectFile &Obj = *Image->Obj;
  unsigned Index = 0;
  for (const object::MachOObjectFile::LoadCommandInfo &L :
       Obj.load_commands()) {
    Image->Commands.push_back(
        {L.C.cmd,
         static_cast<uint64_t>(L.Ptr - Image->Buffer->getBufferStart()),
         StringRef(L.Ptr, L.C.cmdsize)});
    if (L.C.cmd == MachO::LC_SEGMENT_64) {
      Segment S;
      S.CommandIndex = Index;
      S.Cmd = Obj.getSegment64LoadCommand(L);
      for (unsigned I = 0; I != S.Cmd.nsects; ++I)
        S.Sections.push_back(Obj.getSection64(L, I));
      Image->Segments.push_back(std::move(S));
    }
    ++Index;
  }
  return std::move(Image);
}

const LoadCommand *TestImage::findCommand(uint32_t Cmd) const {
  for (const LoadCommand &C : Commands)
    if (C.Cmd == Cmd)
      return &C;
  return nullptr;
}

unsigned TestImage::countCommands(uint32_t Cmd) const {
  return llvm::count_if(Commands,
                        [Cmd](const LoadCommand &C) { return C.Cmd == Cmd; });
}

const Segment *TestImage::findSegment(StringRef Name) const {
  for (const Segment &S : Segments)
    if (S.name() == Name)
      return &S;
  return nullptr;
}

const MachO::section_64 *TestImage::findSection(StringRef SegmentName,
                                                StringRef Section) const {
  const Segment *S = findSegment(SegmentName);
  if (!S)
    return nullptr;
  for (const MachO::section_64 &Sec : S->Sections)
    if (sectionName(Sec) == Section)
      return &Sec;
  return nullptr;
}

std::optional<MachO::linkedit_data_command>
TestImage::linkEditData(uint32_t Cmd) const {
  const LoadCommand *C = findCommand(Cmd);
  if (!C || C->Data.size() < sizeof(MachO::linkedit_data_command))
    return std::nullopt;
  MachO::linkedit_data_command Result;
  Result.cmd = C->Cmd;
  Result.cmdsize = C->Data.size();
  using Command = MachO::linkedit_data_command;
  Result.dataoff = read32le(C->Data.data() + offsetof(Command, dataoff));
  Result.datasize = read32le(C->Data.data() + offsetof(Command, datasize));
  return Result;
}

StringRef TestImage::linkEditBytes(uint32_t Cmd) const {
  std::optional<MachO::linkedit_data_command> C = linkEditData(Cmd);
  if (!C || C->dataoff > size() || C->datasize > size() - C->dataoff)
    return StringRef();
  return data().substr(C->dataoff, C->datasize);
}

uint64_t TestImage::imageBase() const {
  const Segment *Text = findSegment("__TEXT");
  return Text ? Text->Cmd.vmaddr : 0;
}

std::unique_ptr<TestImage> machotest::imageFromYAML(StringRef YAML,
                                                    StringRef Name) {
  SmallString<0> Bytes;
  raw_svector_ostream OS(Bytes);
  std::string Messages;
  yaml::Input Input(YAML);
  bool Converted = yaml::convertYAML(Input, OS, [&](const Twine &Message) {
    Messages += Message.str();
    Messages += '\n';
  });
  if (!Converted) {
    ADD_FAILURE() << "yaml2obj failed for " << Name.str() << ": " << Messages;
    return nullptr;
  }
  Expected<std::unique_ptr<TestImage>> Image = TestImage::create(Bytes, Name);
  if (!Image) {
    ADD_FAILURE() << "cannot parse " << Name.str() << ": "
                  << toString(Image.takeError());
    return nullptr;
  }
  return std::move(*Image);
}

std::unique_ptr<TestImage> machotest::loadFixture(StringRef Name) {
  SmallString<128> Path = unittest::getInputFileDirectory(TestMainArgv0);
  sys::path::append(Path, Name);
  ErrorOr<std::unique_ptr<MemoryBuffer>> YAML =
      MemoryBuffer::getFile(Path, /*IsText=*/true);
  if (!YAML) {
    ADD_FAILURE() << "cannot read " << Path.c_str() << ": "
                  << YAML.getError().message();
    return nullptr;
  }
  return imageFromYAML((*YAML)->getBuffer(), Name);
}

Expected<std::vector<Symbol>> machotest::readSymbols(const TestImage &Image) {
  std::vector<Symbol> Symbols;
  const LoadCommand *C = Image.findCommand(MachO::LC_SYMTAB);
  if (!C)
    return Symbols;
  using Command = MachO::symtab_command;
  const char *const Fields = C->Data.data();
  const uint32_t Count = read32le(Fields + offsetof(Command, nsyms));
  Expected<StringRef> Table =
      slice(Image.data(), read32le(Fields + offsetof(Command, symoff)),
            uint64_t(Count) * sizeof(MachO::nlist_64), "symbol table");
  if (!Table)
    return Table.takeError();
  Expected<StringRef> Strings =
      slice(Image.data(), read32le(Fields + offsetof(Command, stroff)),
            read32le(Fields + offsetof(Command, strsize)), "string table");
  if (!Strings)
    return Strings.takeError();
  for (uint32_t I = 0; I != Count; ++I) {
    const char *Entry = Table->data() + I * sizeof(MachO::nlist_64);
    Symbol S;
    S.StringIndex = read32le(Entry);
    S.Type = Entry[4];
    S.Section = Entry[5];
    S.Desc = read16le(Entry + 6);
    S.Value = read64le(Entry + 8);
    Expected<StringRef> Name =
        cstringAt(*Strings, S.StringIndex, "symbol name");
    if (!Name)
      return Name.takeError();
    S.Name = Name->str();
    Symbols.push_back(std::move(S));
  }
  return Symbols;
}

Expected<std::vector<uint32_t>>
machotest::readIndirectSymbols(const TestImage &Image) {
  std::vector<uint32_t> Entries;
  const LoadCommand *C = Image.findCommand(MachO::LC_DYSYMTAB);
  if (!C)
    return Entries;
  using Command = MachO::dysymtab_command;
  const char *const Fields = C->Data.data();
  const uint32_t Count = read32le(Fields + offsetof(Command, nindirectsyms));
  Expected<StringRef> Table =
      slice(Image.data(), read32le(Fields + offsetof(Command, indirectsymoff)),
            uint64_t(Count) * 4, "indirect symbol table");
  if (!Table)
    return Table.takeError();
  for (uint32_t I = 0; I != Count; ++I)
    Entries.push_back(read32le(Table->data() + uint64_t(4) * I));
  return Entries;
}

//===----------------------------------------------------------------------===//
// Code signature
//===----------------------------------------------------------------------===//

// Offsets of the fields of a CodeDirectory, all big endian. The identifier
// follows the fields; hashOffset is where the hash of the first page is.
enum : unsigned {
  DirectoryMagic = 0,
  DirectoryLength = 4,
  DirectoryVersion = 8,
  DirectoryFlags = 12,
  DirectoryHashOffset = 16,
  DirectoryIdentOffset = 20,
  DirectoryNumSpecialSlots = 24,
  DirectoryNumCodeSlots = 28,
  DirectoryCodeLimit = 32,
  DirectoryHashSize = 36,
  DirectoryHashType = 37,
  DirectoryPlatform = 38,
  DirectoryPageShift = 39,
  DirectoryTeamOffset = 48,
  DirectoryExecSegBase = 64,
  DirectoryExecSegLimit = 72,
  DirectoryExecSegFlags = 80,
  DirectoryFieldsSize = 88,
};

static constexpr size_t SignaturePageSize = 4096;
static constexpr size_t SignatureHashSize = 32;

/// Write the SHA-256 of each 4 KiB page of \p Code to \p Hashes.
static void hashPages(StringRef Code, char *Hashes) {
  for (size_t Offset = 0; Offset < Code.size(); Offset += SignaturePageSize) {
    std::array<uint8_t, 32> Hash = SHA256::hash(
        arrayRefFromStringRef(Code.substr(Offset, SignaturePageSize)));
    memcpy(Hashes, Hash.data(), Hash.size());
    Hashes += Hash.size();
  }
}

/// Write the fields of a CodeDirectory that are the same in every signature
/// the tests make.
static void writeDirectoryFields(char *Directory, uint32_t Length,
                                 uint32_t Flags, uint32_t HashOffset,
                                 uint32_t NumSpecialSlots, StringRef Code,
                                 uint64_t ExecSegBase, uint64_t ExecSegLimit,
                                 bool IsMainExecutable) {
  write32be(Directory + DirectoryMagic, MachO::CSMAGIC_CODEDIRECTORY);
  write32be(Directory + DirectoryLength, Length);
  write32be(Directory + DirectoryVersion, MachO::CS_SUPPORTSEXECSEG);
  write32be(Directory + DirectoryFlags, Flags);
  write32be(Directory + DirectoryHashOffset, HashOffset);
  write32be(Directory + DirectoryIdentOffset, DirectoryFieldsSize);
  write32be(Directory + DirectoryNumSpecialSlots, NumSpecialSlots);
  write32be(Directory + DirectoryNumCodeSlots,
            divideCeil(Code.size(), SignaturePageSize));
  write32be(Directory + DirectoryCodeLimit, Code.size());
  Directory[DirectoryHashSize] = SignatureHashSize;
  Directory[DirectoryHashType] = MachO::kSecCodeSignatureHashSHA256;
  Directory[DirectoryPlatform] = 0;
  Directory[DirectoryPageShift] = 12;
  write64be(Directory + DirectoryExecSegBase, ExecSegBase);
  write64be(Directory + DirectoryExecSegLimit, ExecSegLimit);
  write64be(Directory + DirectoryExecSegFlags,
            IsMainExecutable ? MachO::CS_EXECSEG_MAIN_BINARY : 0);
}

std::string machotest::buildLinkerSignature(StringRef Code,
                                            StringRef Identifier,
                                            uint64_t ExecSegBase,
                                            uint64_t ExecSegLimit,
                                            bool IsMainExecutable) {
  // The SuperBlob: magic, length, number of blobs; one index entry (type,
  // offset); padding to 8 bytes. The CodeDirectory follows: its fields, the
  // identifier, zeros up to a multiple of 16 bytes from the start of the
  // SuperBlob, one hash for each page, zeros up to a multiple of 16 bytes.
  const size_t DirectoryOffset = 24;
  const size_t HashesOffset = alignTo(
      DirectoryOffset + DirectoryFieldsSize + Identifier.size() + 1, 16);
  const size_t NumPages = divideCeil(Code.size(), SignaturePageSize);
  const size_t Size = alignTo(HashesOffset + NumPages * SignatureHashSize, 16);

  std::string Blob(Size, '\0');
  write32be(&Blob[0], MachO::CSMAGIC_EMBEDDED_SIGNATURE);
  write32be(&Blob[4], Size);
  write32be(&Blob[8], 1);
  write32be(&Blob[12], MachO::CSSLOT_CODEDIRECTORY);
  write32be(&Blob[16], DirectoryOffset);
  writeDirectoryFields(&Blob[DirectoryOffset], Size - DirectoryOffset,
                       MachO::CS_ADHOC | MachO::CS_LINKER_SIGNED,
                       HashesOffset - DirectoryOffset, /*NumSpecialSlots=*/0,
                       Code, ExecSegBase, ExecSegLimit, IsMainExecutable);
  memcpy(&Blob[DirectoryOffset + DirectoryFieldsSize], Identifier.data(),
         Identifier.size());
  hashPages(Code, &Blob[HashesOffset]);
  return Blob;
}

/// A signature of the kind codesign writes: a CodeDirectory with special
/// slots, a requirements blob, and optionally an entitlements blob, a second
/// CodeDirectory and a CMS signature blob (this is not a signature that
/// verifies).
static std::string buildCodesignSignature(StringRef Code, StringRef Identifier,
                                          const SignatureOptions &Options,
                                          uint64_t ExecSegBase,
                                          uint64_t ExecSegLimit,
                                          bool IsMainExecutable) {
  std::vector<std::pair<uint32_t, std::string>> Blobs;
  ByteBuffer Requirements;
  Requirements.be32(MachO::CSMAGIC_REQUIREMENTS);
  if (Options.Requirement.empty()) {
    Requirements.be32(12);
    Requirements.be32(0);
  } else {
    // One designated requirement (type 3): an expression, kind 1.
    Requirements.be32(32 + Options.Requirement.size());
    Requirements.be32(1);
    Requirements.be32(3);
    Requirements.be32(20);
    Requirements.be32(MachO::CSMAGIC_REQUIREMENT);
    Requirements.be32(12 + Options.Requirement.size());
    Requirements.be32(1);
    Requirements.bytes(Options.Requirement);
  }
  Blobs.push_back({MachO::CSSLOT_REQUIREMENTS, Requirements.take()});
  if (!Options.Entitlements.empty()) {
    ByteBuffer Entitlements;
    Entitlements.be32(MachO::CSMAGIC_EMBEDDED_ENTITLEMENTS);
    Entitlements.be32(8 + Options.Entitlements.size());
    Entitlements.bytes(Options.Entitlements);
    Blobs.push_back({MachO::CSSLOT_ENTITLEMENTS, Entitlements.take()});
  }

  // Special slot N holds the hash of the blob of type N and is stored N
  // hashes before the hash of the first page.
  const uint32_t NumSpecialSlots = Options.Entitlements.empty()
                                       ? MachO::CSSLOT_REQUIREMENTS
                                       : MachO::CSSLOT_ENTITLEMENTS;
  const size_t NumPages = divideCeil(Code.size(), SignaturePageSize);
  const size_t TeamOffset = DirectoryFieldsSize + Identifier.size() + 1;
  const size_t HashOffset =
      TeamOffset + (Options.Team.empty() ? 0 : Options.Team.size() + 1) +
      NumSpecialSlots * SignatureHashSize;
  std::string Directory(HashOffset + NumPages * SignatureHashSize, '\0');
  writeDirectoryFields(&Directory[0], Directory.size(), Options.Flags,
                       HashOffset, NumSpecialSlots, Code, ExecSegBase,
                       ExecSegLimit, IsMainExecutable);
  memcpy(&Directory[DirectoryFieldsSize], Identifier.data(), Identifier.size());
  if (!Options.Team.empty()) {
    write32be(&Directory[DirectoryTeamOffset], TeamOffset);
    memcpy(&Directory[TeamOffset], Options.Team.data(), Options.Team.size());
  }
  for (const auto &[Type, Blob] : Blobs) {
    if (Type > NumSpecialSlots)
      continue;
    std::array<uint8_t, 32> Hash = SHA256::hash(arrayRefFromStringRef(Blob));
    memcpy(&Directory[HashOffset - Type * SignatureHashSize], Hash.data(),
           Hash.size());
  }
  hashPages(Code, &Directory[HashOffset]);
  if (Options.AlternateDirectory)
    Blobs.push_back({MachO::CSSLOT_ALTERNATE_CODEDIRECTORIES, Directory});
  if (Options.CMS) {
    ByteBuffer CMS;
    CMS.be32(MachO::CSMAGIC_BLOBWRAPPER);
    CMS.be32(8 + Options.CMS->size());
    CMS.bytes(*Options.CMS);
    Blobs.push_back({MachO::CSSLOT_SIGNATURESLOT, CMS.take()});
  }
  Blobs.insert(Blobs.begin(), {MachO::CSSLOT_CODEDIRECTORY, Directory});

  ByteBuffer SuperBlob;
  size_t Offset = 12 + 8 * Blobs.size();
  size_t Length = Offset;
  for (const auto &[Type, Blob] : Blobs)
    Length += Blob.size();
  SuperBlob.be32(MachO::CSMAGIC_EMBEDDED_SIGNATURE);
  SuperBlob.be32(Length);
  SuperBlob.be32(Blobs.size());
  for (const auto &[Type, Blob] : Blobs) {
    SuperBlob.be32(Type);
    SuperBlob.be32(Offset);
    Offset += Blob.size();
  }
  for (const auto &[Type, Blob] : Blobs)
    SuperBlob.bytes(Blob);
  SuperBlob.alignTo(16);
  return SuperBlob.take();
}

Expected<CodeSignature> machotest::readCodeSignature(const TestImage &Image) {
  std::optional<MachO::linkedit_data_command> Command =
      Image.linkEditData(MachO::LC_CODE_SIGNATURE);
  if (!Command)
    return makeError("the image has no LC_CODE_SIGNATURE");
  Expected<StringRef> Data =
      slice(Image.data(), Command->dataoff, Command->datasize, "signature");
  if (!Data)
    return Data.takeError();
  Expected<StringRef> SuperBlob = slice(*Data, 0, 12, "SuperBlob");
  if (!SuperBlob)
    return SuperBlob.takeError();
  if (read32be(Data->data()) != MachO::CSMAGIC_EMBEDDED_SIGNATURE)
    return makeError("signature: wrong SuperBlob magic {0:x}",
                     read32be(Data->data()));
  const uint32_t Length = read32be(Data->data() + 4);
  const uint32_t Count = read32be(Data->data() + 8);
  if (Length > Data->size())
    return makeError("signature: SuperBlob length {0} exceeds datasize {1}",
                     Length, Data->size());
  // Everything else is read from what the SuperBlob says it contains.
  const StringRef Blobs = Data->take_front(Length);
  Expected<StringRef> Index =
      slice(Blobs, 12, uint64_t(Count) * 8, "blob index");
  if (!Index)
    return Index.takeError();

  CodeSignature Result{};
  bool HasDirectory = false;
  for (uint32_t I = 0; I != Count; ++I) {
    const uint32_t Type = read32be(Index->data() + uint64_t(8) * I);
    const uint32_t Offset = read32be(Index->data() + uint64_t(8) * I + 4);
    Expected<StringRef> Blob = slice(Blobs, Offset, 8, "blob");
    if (!Blob)
      return Blob.takeError();
    Result.Blobs.push_back({Type, read32be(Blob->data())});
    if (Type == MachO::CSSLOT_CODEDIRECTORY) {
      if (HasDirectory)
        return makeError("signature: two CodeDirectories");
      Result.DirectoryOffset = Offset;
      HasDirectory = true;
    }
  }
  if (!HasDirectory)
    return makeError("signature: no CodeDirectory");

  Expected<StringRef> Fields = slice(Blobs, Result.DirectoryOffset,
                                     DirectoryFieldsSize, "CodeDirectory");
  if (!Fields)
    return Fields.takeError();
  const char *D = Fields->data();
  if (read32be(D + DirectoryMagic) != MachO::CSMAGIC_CODEDIRECTORY)
    return makeError("signature: wrong CodeDirectory magic {0:x}",
                     read32be(D + DirectoryMagic));
  Expected<StringRef> Directory =
      slice(Blobs, Result.DirectoryOffset, read32be(D + DirectoryLength),
            "CodeDirectory");
  if (!Directory)
    return Directory.takeError();
  if (Directory->size() < DirectoryFieldsSize)
    return makeError("signature: CodeDirectory of {0} bytes",
                     Directory->size());
  Result.Version = read32be(D + DirectoryVersion);
  Result.Flags = read32be(D + DirectoryFlags);
  Result.NumSpecialSlots = read32be(D + DirectoryNumSpecialSlots);
  Result.NumCodeSlots = read32be(D + DirectoryNumCodeSlots);
  Result.CodeLimit = read32be(D + DirectoryCodeLimit);
  Result.HashSize = D[DirectoryHashSize];
  Result.HashType = D[DirectoryHashType];
  Result.PageShift = D[DirectoryPageShift];
  Result.ExecSegBase = read64be(D + DirectoryExecSegBase);
  Result.ExecSegLimit = read64be(D + DirectoryExecSegLimit);
  Result.ExecSegFlags = read64be(D + DirectoryExecSegFlags);
  Expected<StringRef> Identifier = cstringAt(
      *Directory, read32be(D + DirectoryIdentOffset), "signing identifier");
  if (!Identifier)
    return Identifier.takeError();
  Result.Identifier = Identifier->str();

  // Check what the kernel checks: the hash of every page.
  if (Result.HashType != MachO::kSecCodeSignatureHashSHA256 ||
      Result.HashSize != SignatureHashSize || Result.PageShift != 12)
    return makeError("signature: unsupported hash type {0}, hash size {1} or "
                     "page shift {2}",
                     Result.HashType, Result.HashSize, Result.PageShift);
  if (Result.CodeLimit != Command->dataoff)
    return makeError("signature: code limit {0} is not the offset of the "
                     "signature {1}",
                     Result.CodeLimit, Command->dataoff);
  if (Result.NumCodeSlots != divideCeil(Result.CodeLimit, SignaturePageSize))
    return makeError("signature: {0} code slots for {1} bytes",
                     Result.NumCodeSlots, Result.CodeLimit);
  Expected<StringRef> Hashes =
      slice(*Directory, read32be(D + DirectoryHashOffset),
            uint64_t(Result.NumCodeSlots) * SignatureHashSize, "code hashes");
  if (!Hashes)
    return Hashes.takeError();
  std::string Computed(Hashes->size(), '\0');
  hashPages(Image.data().substr(0, Result.CodeLimit), Computed.data());
  for (uint32_t I = 0; I != Result.NumCodeSlots; ++I)
    if (Hashes->substr(I * SignatureHashSize, SignatureHashSize) !=
        StringRef(Computed).substr(I * SignatureHashSize, SignatureHashSize))
      return makeError("signature: wrong hash of page {0}", I);
  return Result;
}

Expected<std::string> machotest::expectedLinkerSignature(const TestImage &Image,
                                                         StringRef Identifier) {
  std::optional<MachO::linkedit_data_command> Command =
      Image.linkEditData(MachO::LC_CODE_SIGNATURE);
  const Segment *Text = Image.findSegment("__TEXT");
  if (!Command || !Text || Command->dataoff > Image.size())
    return makeError("the image has no signature or no __TEXT");
  return buildLinkerSignature(Image.data().substr(0, Command->dataoff),
                              Identifier, Text->Cmd.fileoff, Text->Cmd.filesize,
                              Image.header().filetype == MachO::MH_EXECUTE);
}

Expected<std::string> machotest::resignImage(const TestImage &Image,
                                             const SignatureOptions &Options) {
  std::optional<MachO::linkedit_data_command> Command =
      Image.linkEditData(MachO::LC_CODE_SIGNATURE);
  const LoadCommand *SignatureCommand =
      Image.findCommand(MachO::LC_CODE_SIGNATURE);
  const Segment *Text = Image.findSegment("__TEXT");
  const Segment *LinkEdit = Image.findSegment("__LINKEDIT");
  if (!Command || !Text || !LinkEdit ||
      uint64_t(Command->dataoff) + Command->datasize != Image.size())
    return makeError("the signature of the image is not the end of the file");
  std::string Identifier = Options.Identifier;
  if (Identifier.empty()) {
    Expected<CodeSignature> Old = readCodeSignature(Image);
    if (!Old)
      return Old.takeError();
    Identifier = Old->Identifier;
  }

  std::string File = Image.data().substr(0, Command->dataoff).str();
  const bool IsMainExecutable = Image.header().filetype == MachO::MH_EXECUTE;
  auto Sign = [&] {
    if (Options.Linker)
      return buildLinkerSignature(File, Identifier, Text->Cmd.fileoff,
                                  Text->Cmd.filesize, IsMainExecutable);
    return buildCodesignSignature(File, Identifier, Options, Text->Cmd.fileoff,
                                  Text->Cmd.filesize, IsMainExecutable);
  };
  // The size of the signature is in the load commands, which are signed:
  // find the size, update the commands, sign.
  const uint64_t Size = Sign().size();
  const uint64_t LinkEditSize = Command->dataoff + Size - LinkEdit->Cmd.fileoff;
  const uint64_t SegmentOffset =
      Image.commands()[LinkEdit->CommandIndex].Offset;
  write32le(&File[SignatureCommand->Offset + 12], Size);
  write64le(
      &File[SegmentOffset + offsetof(MachO::segment_command_64, filesize)],
      LinkEditSize);
  if (LinkEditSize > LinkEdit->Cmd.vmsize)
    write64le(
        &File[SegmentOffset + offsetof(MachO::segment_command_64, vmsize)],
        alignTo(LinkEditSize, 0x4000));
  File += Sign();
  return File;
}
