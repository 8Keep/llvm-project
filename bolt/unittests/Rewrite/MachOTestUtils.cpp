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
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Testing/Support/SupportHelpers.h"
#include "gtest/gtest.h"
#include <array>
#include <cassert>
#include <cstddef>
#include <cstring>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using namespace llvm::support::endian;

extern const char *TestMainArgv0;

namespace {

/// A buffer that collects the bytes of a file or of a part of it; integers are
/// little endian unless the name of the method says otherwise.
class ByteBuffer {
  std::string Data;

public:
  size_t size() const { return Data.size(); }
  const std::string &str() const { return Data; }
  std::string take() { return std::move(Data); }

  void u8(uint8_t V) { Data.push_back(static_cast<char>(V)); }
  void u16(uint16_t V) {
    char Bytes[2];
    write16le(Bytes, V);
    Data.append(Bytes, sizeof(Bytes));
  }
  void u32(uint32_t V) {
    char Bytes[4];
    write32le(Bytes, V);
    Data.append(Bytes, sizeof(Bytes));
  }
  void u64(uint64_t V) {
    char Bytes[8];
    write64le(Bytes, V);
    Data.append(Bytes, sizeof(Bytes));
  }
  void be32(uint32_t V) {
    char Bytes[4];
    write32be(Bytes, V);
    Data.append(Bytes, sizeof(Bytes));
  }
  void uleb(uint64_t V) {
    do {
      uint8_t Byte = V & 0x7f;
      V >>= 7;
      if (V)
        Byte |= 0x80;
      u8(Byte);
    } while (V);
  }
  void bytes(StringRef S) { Data.append(S.data(), S.size()); }
  /// A string and its terminator.
  void cstring(StringRef S) {
    bytes(S);
    u8(0);
  }
  /// A segment or section name: 16 bytes, padded with zeros.
  void name16(StringRef S) {
    assert(S.size() <= 16 && "name too long");
    bytes(S);
    fill(16 - S.size());
  }
  void fill(size_t Count, uint8_t Byte = 0) {
    Data.append(Count, static_cast<char>(Byte));
  }
  /// Repeat \p Pattern up to \p Count bytes.
  void fillPattern(size_t Count, StringRef Pattern) {
    for (size_t I = 0; I != Count; ++I)
      Data.push_back(Pattern[I % Pattern.size()]);
  }
  void alignTo(size_t Alignment) {
    Data.resize(llvm::alignTo(Data.size(), Alignment), '\0');
  }
};

/// A range of the file.
struct Range {
  uint64_t Offset = 0;
  uint64_t Size = 0;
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
  unsigned Ordinal = 1;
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
      S.FirstOrdinal = Ordinal;
      for (unsigned I = 0; I != S.Cmd.nsects; ++I)
        S.Sections.push_back(Obj.getSection64(L, I));
      Ordinal += S.Cmd.nsects;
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

unsigned TestImage::numSections() const {
  unsigned Count = 0;
  for (const Segment &S : Segments)
    Count += S.Sections.size();
  return Count;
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

uint64_t TestImage::firstSectionOffset() const {
  uint64_t First = size();
  for (const Segment &S : Segments)
    for (const MachO::section_64 &Sec : S.Sections)
      if (Sec.offset && Sec.size)
        First = std::min<uint64_t>(First, Sec.offset);
  return First;
}

std::optional<uint64_t> TestImage::fileOffsetOf(uint64_t Address) const {
  for (const Segment &S : Segments)
    if (Address >= S.Cmd.vmaddr && Address - S.Cmd.vmaddr < S.Cmd.filesize)
      return S.Cmd.fileoff + (Address - S.Cmd.vmaddr);
  return std::nullopt;
}

unsigned TestImage::sectionOrdinalOf(uint64_t Address) const {
  for (const Segment &S : Segments)
    for (unsigned I = 0, E = S.Sections.size(); I != E; ++I)
      if (Address >= S.Sections[I].addr &&
          Address - S.Sections[I].addr < S.Sections[I].size)
        return S.FirstOrdinal + I;
  return 0;
}

StringRef TestImage::uuid() const {
  const LoadCommand *C = findCommand(MachO::LC_UUID);
  return C ? C->Data.substr(8, 16) : StringRef();
}

bool TestImage::requiresSignature() const {
  if (const LoadCommand *C = findCommand(MachO::LC_BUILD_VERSION))
    return read32le(C->Data.data() + 8) == MachO::PLATFORM_MACOS;
  return findCommand(MachO::LC_VERSION_MIN_MACOSX) != nullptr;
}

StringRef TestImage::installBaseName() const {
  const LoadCommand *C = findCommand(MachO::LC_ID_DYLIB);
  if (!C)
    return StringRef();
  uint32_t NameOffset = read32le(C->Data.data() + 8);
  if (NameOffset >= C->Data.size())
    return StringRef();
  StringRef Name = C->Data.substr(NameOffset);
  return sys::path::filename(Name.substr(0, Name.find('\0')),
                             sys::path::Style::posix);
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

//===----------------------------------------------------------------------===//
// Synthetic images
//===----------------------------------------------------------------------===//

std::string machotest::makeCommand(uint32_t Cmd, ArrayRef<uint32_t> Fields) {
  assert(Fields.size() % 2 == 0 && "command size has to be a multiple of 8");
  ByteBuffer B;
  B.u32(Cmd);
  B.u32(8 + 4 * Fields.size());
  for (uint32_t Field : Fields)
    B.u32(Field);
  return B.take();
}

/// A load command that consists of the offset of a string and the string.
static std::string makeStringCommand(uint32_t Cmd, StringRef String) {
  ByteBuffer B;
  B.u32(Cmd);
  B.u32(alignTo(12 + String.size() + 1, 8));
  B.u32(12);
  B.cstring(String);
  B.alignTo(8);
  return B.take();
}

std::string machotest::makeRPathCommand(StringRef Path) {
  return makeStringCommand(MachO::LC_RPATH, Path);
}

/// LC_ID_DYLIB or one of the commands that load a dylib.
static std::string makeDylibCommand(uint32_t Cmd, StringRef Name) {
  ByteBuffer B;
  B.u32(Cmd);
  B.u32(alignTo(24 + Name.size() + 1, 8));
  B.u32(24);
  B.u32(2);       // timestamp
  B.u32(0x10000); // current version 1.0.0
  B.u32(0x10000); // compatibility version 1.0.0
  B.cstring(Name);
  B.alignTo(8);
  return B.take();
}

namespace {

/// A section header of a synthetic image.
struct SectionHeader {
  StringRef Name;
  uint64_t Address;
  uint64_t Size;
  uint64_t Offset;
  uint32_t Align;
  uint32_t Flags = 0;
  uint32_t RelocationOffset = 0;
  uint32_t NumRelocations = 0;
};

/// File ranges that the load commands of a synthetic image refer to.
struct LinkEditRanges {
  Range Rebase, Bind, Export;
  Range ChainedFixups, ExportsTrie;
  Range SplitInfo, FunctionStarts, DataInCode, CodeSignDRs;
  Range TableOfContents, Relocations;
  Range Symbols, IndirectSymbols, Strings;
  Range Signature;
  uint64_t Size = 0;
};

} // namespace

/// Size of the signature that buildLinkerSignature() returns.
static uint64_t linkerSignatureSize(uint64_t CodeSize, size_t IdentifierSize) {
  uint64_t HashesOffset = alignTo(24 + 88 + IdentifierSize + 1, 16);
  return alignTo(HashesOffset + 32 * divideCeil(CodeSize, 4096), 16);
}

std::string machotest::buildImage(const ImageSpec &Spec,
                                  ImageLayout *LayoutOut) {
  const uint64_t Page = 0x4000;
  // The identifier of the signature.
  const StringRef Identifier = "synthetic";
  const bool IsExecutable = Spec.FileType == MachO::MH_EXECUTE;
  const bool HasUnwindInfo = Spec.UnwindInfoSize != 0;
  const bool HasEHFrame = Spec.EHFrameSize != 0;
  const uint32_t ReadExecute = MachO::VM_PROT_READ | MachO::VM_PROT_EXECUTE;
  const uint32_t ReadWrite = MachO::VM_PROT_READ | MachO::VM_PROT_WRITE;

  ImageLayout L{};
  L.PageSize = Page;
  L.ImageBase = IsExecutable ? 0x100000000ULL : 0;
  L.TextSegmentSize = Spec.TextSegmentSize ? Spec.TextSegmentSize : Page;

  unsigned NumSegments = IsExecutable ? 1 : 0; // __PAGEZERO
  ++NumSegments;                               // __TEXT
  const unsigned DataIndex = NumSegments++;
  if (Spec.HasBoltSegment)
    ++NumSegments;
  ++NumSegments; // __LINKEDIT
  if (Spec.HasSegmentAfterLinkEdit)
    ++NumSegments;
  L.NumSegments = NumSegments;

  const unsigned NumTextSections = 1 + HasUnwindInfo + HasEHFrame;
  const unsigned TextOrdinal = 1;
  const unsigned DataOrdinal = NumTextSections + 2;
  L.NumSections = NumTextSections + 2 + Spec.LinkEditHasSection;

  L.NumLocals = (Spec.HasStabs ? 9 : 0) + 3 + HasEHFrame;
  L.NumExternals = 2;
  L.NumUndefined = 2;
  const unsigned NumSymbols = L.NumLocals + L.NumExternals + L.NumUndefined;
  const unsigned AbortIndex = L.NumLocals + L.NumExternals;
  const unsigned PutsIndex = AbortIndex + 1;

  // Write the load commands for the layout L and the ranges R. The size of
  // the result does not depend on them.
  unsigned NumCommands = 0;
  auto EmitCommands = [&](const LinkEditRanges &R) {
    ByteBuffer C;
    NumCommands = 0;
    auto Segment = [&](StringRef Name, uint64_t Address, uint64_t VMSize,
                       uint64_t Offset, uint64_t FileSize, uint32_t Prot,
                       ArrayRef<SectionHeader> Sections = {},
                       uint32_t Flags = 0) {
      ++NumCommands;
      C.u32(MachO::LC_SEGMENT_64);
      C.u32(72 + 80 * Sections.size());
      C.name16(Name);
      C.u64(Address);
      C.u64(VMSize);
      C.u64(Offset);
      C.u64(FileSize);
      C.u32(Spec.MaxProt && FileSize ? Spec.MaxProt : Prot);
      C.u32(Prot);
      C.u32(Sections.size());
      C.u32(Flags);
      for (const SectionHeader &S : Sections) {
        C.name16(S.Name);
        C.name16(Name);
        C.u64(S.Address);
        C.u64(S.Size);
        C.u32(S.Offset);
        C.u32(S.Align);
        C.u32(S.RelocationOffset);
        C.u32(S.NumRelocations);
        C.u32(S.Flags);
        C.u32(0); // reserved1: index of the first indirect symbol
        C.u32(0);
        C.u32(0);
      }
    };
    auto Command = [&](StringRef Bytes) {
      ++NumCommands;
      C.bytes(Bytes);
    };
    auto LinkEditData = [&](uint32_t Cmd, const Range &Where) {
      Command(makeCommand(Cmd, {static_cast<uint32_t>(Where.Offset),
                                static_cast<uint32_t>(Where.Size)}));
    };

    if (IsExecutable)
      Segment("__PAGEZERO", 0, L.ImageBase, 0, 0, 0);

    std::vector<SectionHeader> Sections;
    Sections.push_back(
        {"__text", L.ImageBase + L.TextOffset, L.TextSize, L.TextOffset, 2,
         MachO::S_ATTR_PURE_INSTRUCTIONS | MachO::S_ATTR_SOME_INSTRUCTIONS});
    if (HasUnwindInfo)
      Sections.push_back({"__unwind_info", L.ImageBase + L.UnwindInfoOffset,
                          Spec.UnwindInfoSize, L.UnwindInfoOffset, 2});
    if (HasEHFrame)
      Sections.push_back({"__eh_frame", L.ImageBase + L.EHFrameOffset,
                          Spec.EHFrameSize, L.EHFrameOffset, 3});
    Segment("__TEXT", L.ImageBase, L.TextSegmentSize, 0, L.TextSegmentSize,
            ReadExecute, Sections);

    Sections.clear();
    Sections.push_back({"__got", L.DataAddress, 32, L.DataOffset, 3,
                        MachO::S_NON_LAZY_SYMBOL_POINTERS});
    Sections.push_back({"__data", L.DataAddress + 32, 32, L.DataOffset + 32, 3,
                        0, static_cast<uint32_t>(R.Relocations.Offset),
                        static_cast<uint32_t>(R.Relocations.Size / 8)});
    Segment(Spec.DataConstFlags ? "__DATA_CONST" : "__DATA", L.DataAddress,
            Page, L.DataOffset, Page, ReadWrite, Sections,
            Spec.DataConstFlags.value_or(0));

    if (Spec.HasBoltSegment)
      Segment("__BOLT", L.DataAddress + Page, Page, L.DataOffset + Page, Page,
              ReadExecute);

    Sections.clear();
    if (Spec.LinkEditHasSection)
      Sections.push_back(
          {"__junk", L.LinkEditAddress + L.UnclaimedOffset - L.LinkEditOffset,
           8, L.UnclaimedOffset, 0});
    Segment("__LINKEDIT", L.LinkEditAddress, alignTo(R.Size, Page),
            L.LinkEditOffset, R.Size, MachO::VM_PROT_READ, Sections);

    if (Spec.HasSegmentAfterLinkEdit) {
      uint64_t Offset = alignTo(L.LinkEditOffset + R.Size, Page);
      Segment("__EXTRA", L.ImageBase + Offset, Page, Offset, Page, ReadWrite);
    }

    if (Spec.ChainedFixups) {
      LinkEditData(MachO::LC_DYLD_CHAINED_FIXUPS, R.ChainedFixups);
      LinkEditData(MachO::LC_DYLD_EXPORTS_TRIE, R.ExportsTrie);
    } else {
      auto Offset = [](const Range &Where) -> uint32_t {
        return Where.Size ? Where.Offset : 0;
      };
      Command(makeCommand(
          MachO::LC_DYLD_INFO_ONLY,
          {Offset(R.Rebase), static_cast<uint32_t>(R.Rebase.Size),
           Offset(R.Bind), static_cast<uint32_t>(R.Bind.Size), 0, 0, 0, 0,
           Offset(R.Export), static_cast<uint32_t>(R.Export.Size)}));
    }

    Command(makeCommand(MachO::LC_SYMTAB,
                        {static_cast<uint32_t>(R.Symbols.Offset), NumSymbols,
                         static_cast<uint32_t>(R.Strings.Offset),
                         static_cast<uint32_t>(R.Strings.Size)}));
    Command(makeCommand(
        MachO::LC_DYSYMTAB,
        {0, L.NumLocals, L.NumLocals, L.NumExternals,
         L.NumLocals + L.NumExternals, L.NumUndefined,
         static_cast<uint32_t>(R.TableOfContents.Offset),
         static_cast<uint32_t>(R.TableOfContents.Size / 8), 0, 0, 0, 0,
         static_cast<uint32_t>(R.IndirectSymbols.Offset),
         static_cast<uint32_t>(R.IndirectSymbols.Size / 4), 0, 0, 0, 0}));

    if (IsExecutable)
      Command(makeStringCommand(MachO::LC_LOAD_DYLINKER, "/usr/lib/dyld"));
    if (Spec.FileType == MachO::MH_DYLIB)
      Command(
          makeDylibCommand(MachO::LC_ID_DYLIB, "@rpath/libsynthetic.dylib"));

    if (Spec.HasUUID) {
      ByteBuffer UUID;
      UUID.u32(MachO::LC_UUID);
      UUID.u32(24);
      UUID.bytes(StringRef("\x11\x22\x33\x44\x55\x66\x37\x88"
                           "\x99\xaa\xbb\xcc\xdd\xee\xff\x01",
                           16));
      Command(UUID.str());
    }

    std::vector<uint32_t> BuildVersion = {Spec.Platform, 0x000d0000, 0x000e0000,
                                          Spec.NumBuildTools};
    for (unsigned I = 0; I != Spec.NumBuildTools; ++I) {
      BuildVersion.push_back(MachO::TOOL_LD);
      BuildVersion.push_back(0x04b00000 + I);
    }
    Command(makeCommand(MachO::LC_BUILD_VERSION, BuildVersion));

    if (Spec.HasSourceVersion)
      Command(makeCommand(MachO::LC_SOURCE_VERSION, {0, 0}));
    if (IsExecutable)
      Command(makeCommand(MachO::LC_MAIN,
                          {static_cast<uint32_t>(L.TextOffset + 32), 0, 0, 0}));
    Command(
        makeDylibCommand(MachO::LC_LOAD_DYLIB, "/usr/lib/libSystem.B.dylib"));

    if (Spec.ExtraCommands)
      for (const std::string &Extra : Spec.ExtraCommands(L))
        Command(Extra);

    if (Spec.HasFunctionStarts)
      LinkEditData(MachO::LC_FUNCTION_STARTS, R.FunctionStarts);
    if (Spec.DataInCode != ImageSpec::NoDataInCode)
      LinkEditData(MachO::LC_DATA_IN_CODE, R.DataInCode);
    if (Spec.HasSplitInfo)
      LinkEditData(MachO::LC_SEGMENT_SPLIT_INFO, R.SplitInfo);
    if (Spec.HasCodeSignDRs)
      LinkEditData(MachO::LC_DYLIB_CODE_SIGN_DRS, R.CodeSignDRs);
    if (Spec.Signed)
      LinkEditData(MachO::LC_CODE_SIGNATURE, R.Signature);
    return C.take();
  };

  // Lay out the segments before __LINKEDIT.
  const size_t CommandsSize = EmitCommands(LinkEditRanges()).size();
  L.EndOfCommands = sizeof(MachO::mach_header_64) + CommandsSize;
  L.TextOffset = L.EndOfCommands + Spec.HeaderPad;
  const uint64_t AfterText = Spec.UnwindInfoSize +
                             (HasUnwindInfo ? Spec.UnwindInfoGap : 0) +
                             Spec.EHFrameSize + Spec.TextSlack;
  assert(L.TextOffset + AfterText + 64 <= L.TextSegmentSize &&
         "__TEXT is too small for the requested layout");
  L.TextSize = L.TextSegmentSize - L.TextOffset - AfterText;
  uint64_t Cursor = L.TextOffset + L.TextSize;
  L.TextSectionsEnd = Cursor;
  if (HasUnwindInfo) {
    L.UnwindInfoOffset = Cursor;
    L.TextSectionsEnd = Cursor + Spec.UnwindInfoSize;
    Cursor += Spec.UnwindInfoSize + Spec.UnwindInfoGap;
  }
  if (HasEHFrame) {
    L.EHFrameOffset = Cursor;
    L.TextSectionsEnd = Cursor + Spec.EHFrameSize;
  }
  L.DataOffset = L.TextSegmentSize;
  L.DataAddress = L.ImageBase + L.DataOffset;
  L.LinkEditOffset = L.DataOffset + Page + (Spec.HasBoltSegment ? Page : 0);
  L.LinkEditAddress = L.ImageBase + L.LinkEditOffset;
  for (unsigned I = 0; I != 3; ++I)
    L.Functions.push_back(L.ImageBase + L.TextOffset + 16 * I);
  const uint64_t Data2 = L.DataAddress + 48;

  // The contents of __LINKEDIT before the signature.
  ByteBuffer LinkEdit;
  LinkEditRanges R;
  auto Place = [&](Range &Where, StringRef Bytes) {
    LinkEdit.alignTo(8);
    Where.Offset = L.LinkEditOffset + LinkEdit.size();
    Where.Size = Bytes.size();
    LinkEdit.bytes(Bytes);
  };

  if (Spec.ChainedFixups) {
    // The header, the offsets of the starts of each segment, the starts of
    // __DATA (one page, the chain starts with its first pointer), the imports
    // and their names.
    const uint32_t StartsOffset = 32;
    const uint32_t SegInfoOffset = alignTo(4 + 4 * NumSegments, 8);
    const uint32_t ImportsOffset = StartsOffset + SegInfoOffset + 24;
    ByteBuffer B;
    B.u32(0);
    B.u32(StartsOffset);
    B.u32(ImportsOffset);
    B.u32(ImportsOffset + 8);
    B.u32(2);
    B.u32(MachO::DYLD_CHAINED_IMPORT);
    B.u32(MachO::DYLD_CHAINED_SYMBOL_UNCOMPRESSED);
    B.alignTo(8);
    B.u32(NumSegments);
    for (unsigned I = 0; I != NumSegments; ++I)
      B.u32(I == DataIndex ? SegInfoOffset : 0);
    B.alignTo(8);
    B.u32(24);
    B.u16(Page);
    B.u16(MachO::DYLD_CHAINED_PTR_64_OFFSET);
    B.u64(L.DataAddress - L.ImageBase);
    B.u32(0);
    B.u16(1);
    B.u16(0);
    // Library ordinal 1, not weak, offset of the name.
    B.u32(1 | (1u << 9));
    B.u32(1 | (8u << 9));
    B.u8(0);
    B.cstring("_abort");
    B.cstring("_puts");
    B.alignTo(8);
    Place(R.ChainedFixups, B.str());

    ByteBuffer Trie;
    ByteBuffer Info;
    Info.uleb(0); // flags: a regular symbol
    Info.uleb(L.Functions[1] - L.ImageBase);
    Trie.u8(0); // the root is not a symbol
    Trie.u8(1); // and has one child
    Trie.cstring("_exported");
    Trie.uleb(Trie.size() + 1);
    Trie.u8(Info.size());
    Trie.bytes(Info.str());
    Trie.u8(0);
    Trie.alignTo(8);
    Place(R.ExportsTrie, Trie.str());
  } else {
    ByteBuffer Rebase;
    Rebase.u8(MachO::REBASE_OPCODE_SET_TYPE_IMM | MachO::REBASE_TYPE_POINTER);
    Rebase.u8(MachO::REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | DataIndex);
    Rebase.uleb(8);
    Rebase.u8(MachO::REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1);
    Rebase.u8(MachO::REBASE_OPCODE_ADD_ADDR_IMM_SCALED | 2);
    Rebase.u8(MachO::REBASE_OPCODE_DO_REBASE_IMM_TIMES | 2);
    Rebase.u8(MachO::REBASE_OPCODE_DONE);
    Rebase.alignTo(8);
    Place(R.Rebase, Rebase.str());

    // Bind the last pointer of __data first and go back to the start of the
    // segment from there, as Apple's ld does: with a negative delta.
    ByteBuffer Bind;
    Bind.u8(MachO::BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 1);
    Bind.u8(MachO::BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM);
    Bind.cstring("_puts");
    Bind.u8(MachO::BIND_OPCODE_SET_TYPE_IMM | MachO::BIND_TYPE_POINTER);
    Bind.u8(MachO::BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | DataIndex);
    Bind.uleb(56);
    Bind.u8(MachO::BIND_OPCODE_DO_BIND);
    Bind.u8(MachO::BIND_OPCODE_ADD_ADDR_ULEB);
    Bind.uleb(static_cast<uint64_t>(-64));
    Bind.u8(MachO::BIND_OPCODE_DO_BIND);
    Bind.u8(MachO::BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM);
    Bind.cstring("_abort");
    Bind.u8(MachO::BIND_OPCODE_ADD_ADDR_ULEB);
    Bind.uleb(8);
    Bind.u8(MachO::BIND_OPCODE_DO_BIND);
    Bind.u8(MachO::BIND_OPCODE_DONE);
    Bind.alignTo(8);
    Place(R.Bind, Bind.str());

    ByteBuffer Trie;
    ByteBuffer Info;
    Info.uleb(0);
    Info.uleb(L.Functions[1] - L.ImageBase);
    Trie.u8(0);
    Trie.u8(1);
    Trie.cstring("_exported");
    Trie.uleb(Trie.size() + 1);
    Trie.u8(Info.size());
    Trie.bytes(Info.str());
    Trie.u8(0);
    Trie.alignTo(8);
    Place(R.Export, Spec.ExportTrie ? StringRef(*Spec.ExportTrie) : Trie.str());
  }

  if (Spec.HasSplitInfo)
    Place(R.SplitInfo, StringRef("\x7f\x01\x02\x01\x01\x04\x00\x00"
                                 "\x00\x00\x00\x00\x00\x00\x00\x00",
                                 16));

  ByteBuffer DataInCode;
  if (Spec.DataInCode == ImageSpec::OneDataInCodeEntry) {
    DataInCode.u32(L.TextOffset + 40);
    DataInCode.u16(4);
    DataInCode.u16(MachO::DICE_KIND_DATA);
  }
  const std::string FunctionStarts =
      encodeFunctionStarts(L.Functions, L.ImageBase);
  auto PlaceFunctionStarts = [&] {
    if (Spec.HasFunctionStarts)
      Place(R.FunctionStarts, FunctionStarts);
  };
  auto PlaceDataInCode = [&] {
    if (Spec.DataInCode != ImageSpec::NoDataInCode)
      Place(R.DataInCode, DataInCode.str());
  };
  if (Spec.FunctionStartsAfterDataInCode) {
    PlaceDataInCode();
    PlaceFunctionStarts();
  } else {
    PlaceFunctionStarts();
    PlaceDataInCode();
  }

  if (Spec.HasCodeSignDRs) {
    ByteBuffer DRs;
    DRs.be32(0xfade0c05);
    DRs.be32(12);
    DRs.be32(0);
    DRs.alignTo(8);
    Place(R.CodeSignDRs, DRs.str());
  }
  if (!Spec.UnclaimedLinkEditBytes.empty()) {
    Range Unclaimed;
    Place(Unclaimed, Spec.UnclaimedLinkEditBytes);
    L.UnclaimedOffset = Unclaimed.Offset;
  }
  if (Spec.HasTableOfContents)
    Place(R.TableOfContents, StringRef("\x02\0\0\0\0\0\0\0", 8));
  if (Spec.HasSectionRelocation)
    Place(R.Relocations, StringRef("\0\0\0\0\x02\0\0\x06", 8));

  ByteBuffer Symbols;
  ByteBuffer Strings;
  Strings.u8(0);
  auto AddSymbol = [&](StringRef Name, uint8_t Type, uint8_t Section,
                       uint16_t Desc, uint64_t Value) {
    uint32_t StringIndex = 0;
    if (!Name.empty()) {
      StringIndex = Strings.size();
      Strings.cstring(Name);
    }
    Symbols.u32(StringIndex);
    Symbols.u8(Type);
    Symbols.u8(Section);
    Symbols.u16(Desc);
    Symbols.u64(Value);
  };
  if (Spec.HasStabs) {
    // Construct the STABS debug-map records consumed by dsymutil: the source
    // file, the object file (its n_sect is the CPU subtype), a function, a
    // static variable and a global one. The closing N_SO names section 1 by
    // convention.
    AddSymbol("/src/", MachO::N_SO, MachO::NO_SECT, 0, 0);
    AddSymbol("t.c", MachO::N_SO, MachO::NO_SECT, 0, 0);
    AddSymbol("/src/t.o", MachO::N_OSO, MachO::CPU_SUBTYPE_ARM64_V8, 1,
              0x5f000000);
    AddSymbol("", MachO::N_BNSYM, TextOrdinal, 0, L.Functions[0]);
    AddSymbol("_local_fn", MachO::N_FUN, TextOrdinal, 0, L.Functions[0]);
    AddSymbol("", MachO::N_FUN, MachO::NO_SECT, 0, 16);
    AddSymbol("", MachO::N_ENSYM, TextOrdinal, 0, 16);
    AddSymbol("_local_data", MachO::N_STSYM, DataOrdinal, 0, Data2);
    AddSymbol("_global_data", MachO::N_GSYM, MachO::NO_SECT, 0, 0);
  }
  AddSymbol("_local_fn", MachO::N_SECT, TextOrdinal, 0, L.Functions[0]);
  AddSymbol("_local_data", MachO::N_SECT, DataOrdinal, 0, Data2);
  AddSymbol("_absolute", MachO::N_ABS, MachO::NO_SECT, 0, 0x1234);
  if (HasEHFrame)
    AddSymbol("_eh_frame_start", MachO::N_SECT, NumTextSections, 0,
              L.ImageBase + L.EHFrameOffset);
  AddSymbol("_exported", MachO::N_SECT | MachO::N_EXT, TextOrdinal, 0,
            L.Functions[1]);
  AddSymbol(IsExecutable ? "_main" : "_other", MachO::N_SECT | MachO::N_EXT,
            TextOrdinal, 0, L.Functions[2]);
  // Undefined symbols name the library that defines them in n_desc.
  AddSymbol("_abort", MachO::N_UNDF | MachO::N_EXT, MachO::NO_SECT, 0x100, 0);
  AddSymbol("_puts", MachO::N_UNDF | MachO::N_EXT, MachO::NO_SECT, 0x100, 0);
  assert(Symbols.size() == NumSymbols * sizeof(MachO::nlist_64));
  Strings.alignTo(8);

  // One entry for each pointer of __got.
  ByteBuffer Indirect;
  Indirect.u32(PutsIndex);
  Indirect.u32(MachO::INDIRECT_SYMBOL_LOCAL);
  Indirect.u32(AbortIndex);
  Indirect.u32(MachO::INDIRECT_SYMBOL_LOCAL | MachO::INDIRECT_SYMBOL_ABS);

  Place(R.Symbols, Symbols.str());
  Place(R.IndirectSymbols, Indirect.str());
  Place(R.Strings, Strings.str());
  if (Spec.Signed) {
    LinkEdit.alignTo(16);
    R.Signature.Offset = L.LinkEditOffset + LinkEdit.size();
    R.Signature.Size =
        linkerSignatureSize(R.Signature.Offset, Identifier.size());
  }
  R.Size = LinkEdit.size() + R.Signature.Size;

  // Put the file together.
  const std::string Commands = EmitCommands(R);
  assert(Commands.size() == CommandsSize && "command sizes changed");
  ByteBuffer File;
  File.u32(MachO::MH_MAGIC_64);
  File.u32(MachO::CPU_TYPE_ARM64);
  File.u32(MachO::CPU_SUBTYPE_ARM64_ALL);
  File.u32(Spec.FileType);
  File.u32(NumCommands);
  File.u32(Commands.size());
  File.u32(MachO::MH_NOUNDEFS | MachO::MH_DYLDLINK | MachO::MH_TWOLEVEL |
           (IsExecutable ? MachO::MH_PIE : MachO::MH_NO_REEXPORTED_DYLIBS));
  File.u32(0);
  File.bytes(Commands);
  File.fill(Spec.HeaderPad);

  // __TEXT: functions that return, then recognizable bytes.
  const StringRef Return("\xc0\x03\x5f\xd6", 4);
  File.fillPattern(L.TextSize, Return);
  if (HasUnwindInfo) {
    ByteBuffer Table;
    Table.u32(1); // version
    for (unsigned I = 0; I != 3; ++I) {
      Table.u32(28); // offset of an array
      Table.u32(0);  // its length
    }
    File.bytes(StringRef(Table.str()).substr(0, Spec.UnwindInfoSize));
    if (Spec.UnwindInfoSize > Table.size())
      File.fill(Spec.UnwindInfoSize - Table.size(), 'u');
    File.fill(Spec.UnwindInfoGap);
  }
  File.fill(Spec.EHFrameSize, 'e');
  File.fill(Spec.TextSlack);
  assert(File.size() == L.TextSegmentSize && "wrong __TEXT layout");

  // __DATA: the pointers of __got and of __data.
  const unsigned Bits = 63;
  auto Bind = [&](uint64_t Import, uint64_t Next) {
    return (uint64_t(1) << Bits) | (Next << 51) | Import;
  };
  auto Rebase = [&](uint64_t Address, uint64_t Next) {
    return (Next << 51) | (Address - L.ImageBase);
  };
  if (Spec.ChainedFixups) {
    // The distance to the next fixup counts 4 byte units.
    File.u64(Bind(1, 2));
    File.u64(Rebase(L.Functions[0], 2));
    File.u64(Bind(0, 4));
    File.u64(0x1234);
    File.u64(Rebase(L.Functions[1], 2));
    File.u64(Rebase(Data2, 4));
    File.u64(42);
    File.u64(Bind(1, 0));
  } else {
    File.u64(0);
    File.u64(L.Functions[0]);
    File.u64(0);
    File.u64(0x1234);
    File.u64(L.Functions[1]);
    File.u64(Data2);
    File.u64(42);
    File.u64(0);
  }
  File.fill(Page - 64);
  if (Spec.HasBoltSegment)
    File.fillPattern(Page, Return);
  assert(File.size() == L.LinkEditOffset && "wrong segment layout");

  File.bytes(LinkEdit.str());
  if (Spec.Signed) {
    assert(File.size() == R.Signature.Offset && "wrong __LINKEDIT layout");
    std::string Signature = buildLinkerSignature(
        File.str(), Identifier, 0, L.TextSegmentSize, IsExecutable);
    assert(Signature.size() == R.Signature.Size && "wrong signature size");
    File.bytes(Signature);
  }
  if (Spec.HasSegmentAfterLinkEdit) {
    File.alignTo(Page);
    File.fill(Page);
  }
  File.bytes(Spec.TrailingBytes);

  if (LayoutOut)
    *LayoutOut = L;
  return File.take();
}

//===----------------------------------------------------------------------===//
// __LINKEDIT
//===----------------------------------------------------------------------===//

StringRef machotest::toString(PieceKind Kind) {
  switch (Kind) {
  case PieceKind::Rebase:
    return "rebase";
  case PieceKind::Bind:
    return "bind";
  case PieceKind::WeakBind:
    return "weak bind";
  case PieceKind::LazyBind:
    return "lazy bind";
  case PieceKind::Export:
    return "export";
  case PieceKind::ChainedFixups:
    return "chained fixups";
  case PieceKind::ExportsTrie:
    return "exports trie";
  case PieceKind::SplitInfo:
    return "split info";
  case PieceKind::FunctionStarts:
    return "function starts";
  case PieceKind::DataInCode:
    return "data in code";
  case PieceKind::CodeSignDRs:
    return "code sign DRs";
  case PieceKind::Symbols:
    return "symbols";
  case PieceKind::IndirectSymbols:
    return "indirect symbols";
  case PieceKind::Strings:
    return "strings";
  case PieceKind::CodeSignature:
    return "code signature";
  }
  llvm_unreachable("unknown piece");
}

std::vector<LinkEditPiece>
machotest::getLinkEditPieces(const TestImage &Image) {
  std::vector<LinkEditPiece> Pieces;
  auto Add = [&](PieceKind Kind, uint64_t Offset, uint64_t Size) {
    if (Size)
      Pieces.push_back({Kind, Offset, Size});
  };
  for (const LoadCommand &C : Image.commands()) {
    auto Field = [&](unsigned Offset) -> uint32_t {
      return Offset + 4 <= C.Data.size() ? read32le(C.Data.data() + Offset) : 0;
    };
    switch (C.Cmd) {
    case MachO::LC_DYLD_INFO:
    case MachO::LC_DYLD_INFO_ONLY:
      Add(PieceKind::Rebase, Field(8), Field(12));
      Add(PieceKind::Bind, Field(16), Field(20));
      Add(PieceKind::WeakBind, Field(24), Field(28));
      Add(PieceKind::LazyBind, Field(32), Field(36));
      Add(PieceKind::Export, Field(40), Field(44));
      break;
    case MachO::LC_SYMTAB:
      Add(PieceKind::Symbols, Field(8),
          uint64_t(Field(12)) * sizeof(MachO::nlist_64));
      Add(PieceKind::Strings, Field(16), Field(20));
      break;
    case MachO::LC_DYSYMTAB:
      Add(PieceKind::IndirectSymbols, Field(56), uint64_t(Field(60)) * 4);
      break;
    case MachO::LC_DYLD_CHAINED_FIXUPS:
      Add(PieceKind::ChainedFixups, Field(8), Field(12));
      break;
    case MachO::LC_DYLD_EXPORTS_TRIE:
      Add(PieceKind::ExportsTrie, Field(8), Field(12));
      break;
    case MachO::LC_SEGMENT_SPLIT_INFO:
      Add(PieceKind::SplitInfo, Field(8), Field(12));
      break;
    case MachO::LC_FUNCTION_STARTS:
      Add(PieceKind::FunctionStarts, Field(8), Field(12));
      break;
    case MachO::LC_DATA_IN_CODE:
      Add(PieceKind::DataInCode, Field(8), Field(12));
      break;
    case MachO::LC_DYLIB_CODE_SIGN_DRS:
      Add(PieceKind::CodeSignDRs, Field(8), Field(12));
      break;
    case MachO::LC_CODE_SIGNATURE:
      Add(PieceKind::CodeSignature, Field(8), Field(12));
      break;
    default:
      break;
    }
  }
  llvm::stable_sort(Pieces, [](const LinkEditPiece &A, const LinkEditPiece &B) {
    return A.Offset < B.Offset;
  });
  return Pieces;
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

Expected<std::vector<uint64_t>>
machotest::readFunctionStarts(const TestImage &Image) {
  std::vector<uint64_t> Starts;
  StringRef Data = Image.linkEditBytes(MachO::LC_FUNCTION_STARTS);
  uint64_t Address = Image.imageBase();
  const uint8_t *P = Data.bytes_begin();
  const uint8_t *End = Data.bytes_end();
  while (P != End) {
    unsigned Length = 0;
    const char *Message = nullptr;
    uint64_t Delta = decodeULEB128(P, &Length, End, &Message);
    if (Message)
      return makeError("function starts: {0}", Message);
    P += Length;
    if (!Delta)
      break;
    Address += Delta;
    Starts.push_back(Address);
  }
  for (; P != End; ++P)
    if (*P)
      return makeError("function starts: data after the end of the list");
  return Starts;
}

std::string machotest::encodeFunctionStarts(ArrayRef<uint64_t> Addresses,
                                            uint64_t ImageBase) {
  ByteBuffer B;
  uint64_t Previous = ImageBase;
  for (uint64_t Address : Addresses) {
    assert(Address > Previous && "addresses are not sorted");
    B.uleb(Address - Previous);
    Previous = Address;
  }
  B.u8(0);
  B.alignTo(8);
  return B.take();
}

//===----------------------------------------------------------------------===//
// Fixups
//===----------------------------------------------------------------------===//

Expected<ChainedFixups> machotest::readChainedFixups(const TestImage &Image) {
  ChainedFixups Result;
  StringRef Data = Image.linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS);
  Expected<StringRef> Header = slice(
      Data, 0, sizeof(MachO::dyld_chained_fixups_header), "fixups header");
  if (!Header)
    return Header.takeError();
  MachO::dyld_chained_fixups_header &H = Result.Header;
  H.fixups_version = read32le(Data.data());
  H.starts_offset = read32le(Data.data() + 4);
  H.imports_offset = read32le(Data.data() + 8);
  H.symbols_offset = read32le(Data.data() + 12);
  H.imports_count = read32le(Data.data() + 16);
  H.imports_format = read32le(Data.data() + 20);
  H.symbols_format = read32le(Data.data() + 24);
  if (H.fixups_version != 0)
    return makeError("unknown fixups version {0}", H.fixups_version);
  if (H.symbols_format != MachO::DYLD_CHAINED_SYMBOL_UNCOMPRESSED)
    return makeError("unsupported symbols format {0}", H.symbols_format);

  // The imports and their names.
  unsigned EntrySize;
  switch (H.imports_format) {
  case MachO::DYLD_CHAINED_IMPORT:
    EntrySize = 4;
    break;
  case MachO::DYLD_CHAINED_IMPORT_ADDEND:
    EntrySize = 8;
    break;
  case MachO::DYLD_CHAINED_IMPORT_ADDEND64:
    EntrySize = 16;
    break;
  default:
    return makeError("unknown imports format {0}", H.imports_format);
  }
  Expected<StringRef> Imports =
      slice(Data, H.imports_offset, uint64_t(H.imports_count) * EntrySize,
            "imports table");
  if (!Imports)
    return Imports.takeError();
  Result.Imports = Imports->str();
  if (H.symbols_offset > Data.size())
    return makeError("symbols offset {0} is outside of the fixups",
                     H.symbols_offset);
  StringRef Names = Data.substr(H.symbols_offset);
  uint64_t NamesEnd = 0;
  for (uint32_t I = 0; I != H.imports_count; ++I) {
    const char *Entry = Imports->data() + I * EntrySize;
    int64_t Ordinal;
    bool Weak;
    uint64_t NameOffset;
    int64_t Addend = 0;
    if (H.imports_format == MachO::DYLD_CHAINED_IMPORT_ADDEND64) {
      uint64_t Raw = read64le(Entry);
      Ordinal = static_cast<int16_t>(Raw & 0xffff);
      Weak = (Raw >> 16) & 1;
      NameOffset = Raw >> 32;
      Addend = static_cast<int64_t>(read64le(Entry + 8));
    } else {
      uint32_t Raw = read32le(Entry);
      Ordinal = static_cast<int8_t>(Raw & 0xff);
      Weak = (Raw >> 8) & 1;
      NameOffset = Raw >> 9;
      if (H.imports_format == MachO::DYLD_CHAINED_IMPORT_ADDEND)
        Addend = static_cast<int32_t>(read32le(Entry + 4));
    }
    Expected<StringRef> Name = cstringAt(Names, NameOffset, "import name");
    if (!Name)
      return Name.takeError();
    NamesEnd = std::max<uint64_t>(NamesEnd, NameOffset + Name->size() + 1);
    Result.ImportDescriptions.push_back(formatv("{0} library {1}{2} addend {3}",
                                                *Name, Ordinal,
                                                Weak ? " weak" : "", Addend)
                                            .str());
  }
  Result.Symbols = Names.substr(0, NamesEnd).str();

  // The starts of the chains and the chains themselves.
  Expected<StringRef> SegCount = slice(Data, H.starts_offset, 4, "seg_count");
  if (!SegCount)
    return SegCount.takeError();
  const uint32_t Count = read32le(SegCount->data());
  Expected<StringRef> Offsets =
      slice(Data, H.starts_offset + 4, uint64_t(Count) * 4, "seg_info_offset");
  if (!Offsets)
    return Offsets.takeError();
  for (uint32_t I = 0; I != Count; ++I) {
    const uint32_t Offset = read32le(Offsets->data() + 4 * I);
    Result.SegInfoOffsets.push_back(Offset);
    if (!Offset) {
      Result.SegInfos.emplace_back();
      Result.SegInfoPositions.push_back(0);
      continue;
    }
    const uint64_t Position = uint64_t(H.starts_offset) + Offset;
    Expected<StringRef> Fixed =
        slice(Data, Position, 22, "dyld_chained_starts_in_segment");
    if (!Fixed)
      return Fixed.takeError();
    const uint32_t Size = read32le(Fixed->data());
    const uint16_t PageSize = read16le(Fixed->data() + 4);
    const uint16_t Format = read16le(Fixed->data() + 6);
    const uint64_t SegmentOffset = read64le(Fixed->data() + 8);
    const uint16_t PageCount = read16le(Fixed->data() + 20);
    if (Size < 22 + 2u * PageCount)
      return makeError("starts of segment {0}: size {1} is too small for {2} "
                       "pages",
                       I, Size, PageCount);
    Expected<StringRef> Info =
        slice(Data, Position, Size, "dyld_chained_starts_in_segment");
    if (!Info)
      return Info.takeError();
    Result.SegInfos.push_back(Info->str());
    Result.SegInfoPositions.push_back(Position);
    if (Format != MachO::DYLD_CHAINED_PTR_64 &&
        Format != MachO::DYLD_CHAINED_PTR_64_OFFSET)
      return makeError("unsupported pointer format {0}", Format);

    for (uint16_t Page = 0; Page != PageCount; ++Page) {
      const uint16_t Start = read16le(Info->data() + 22 + 2 * Page);
      if (Start == MachO::DYLD_CHAINED_PTR_START_NONE)
        continue;
      if (Start & MachO::DYLD_CHAINED_PTR_START_MULTI)
        return makeError("unsupported start {0:x} of page {1}", Start, Page);
      uint64_t Address =
          Image.imageBase() + SegmentOffset + uint64_t(Page) * PageSize + Start;
      while (true) {
        std::optional<uint64_t> Offset = Image.fileOffsetOf(Address);
        if (!Offset || Image.size() - *Offset < 8)
          return makeError("fixup at {0:x} is not in the file", Address);
        const uint64_t Raw = read64le(Image.data().data() + *Offset);
        const uint64_t Next = (Raw >> 51) & 0xfff;
        if (Raw >> 63) {
          const uint64_t Import = Raw & 0xffffff;
          if (Import >= Result.ImportDescriptions.size())
            return makeError("fixup at {0:x} binds to import {1} of {2}",
                             Address, Import, Result.ImportDescriptions.size());
          Result.Fixups.push_back(formatv("{0:x} bind {1} + {2}", Address,
                                          Result.ImportDescriptions[Import],
                                          (Raw >> 24) & 0xff)
                                      .str());
        } else {
          uint64_t Target = Raw & 0xfffffffffULL;
          if (Format == MachO::DYLD_CHAINED_PTR_64_OFFSET)
            Target += Image.imageBase();
          Result.Fixups.push_back(formatv("{0:x} rebase {1:x} high8 {2}",
                                          Address, Target, (Raw >> 36) & 0xff)
                                      .str());
        }
        if (!Next)
          break;
        Address += 4 * Next;
      }
    }
  }
  return Result;
}

Expected<DyldTables> machotest::readDyldTables(const TestImage &Image) {
  object::MachOObjectFile &Obj = Image.object();
  DyldTables Tables;
  Error Err = Error::success();
  for (const object::MachORebaseEntry &E : Obj.rebaseTable(Err))
    Tables.Rebases.push_back(formatv("segment {0} + {1:x} {2}",
                                     E.segmentIndex(), E.segmentOffset(),
                                     E.typeName())
                                 .str());
  if (Err)
    return std::move(Err);
  auto Describe = [](const object::MachOBindEntry &E) {
    return formatv("segment {0} + {1:x} {2} {3} library {4} flags {5} addend "
                   "{6}",
                   E.segmentIndex(), E.segmentOffset(), E.typeName(),
                   E.symbolName(), E.ordinal(), E.flags(), E.addend())
        .str();
  };
  for (const object::MachOBindEntry &E : Obj.bindTable(Err))
    Tables.Binds.push_back(Describe(E));
  if (Err)
    return std::move(Err);
  for (const object::MachOBindEntry &E : Obj.lazyBindTable(Err))
    Tables.LazyBinds.push_back(Describe(E));
  if (Err)
    return std::move(Err);
  for (const object::MachOBindEntry &E : Obj.weakBindTable(Err))
    Tables.WeakBinds.push_back(Describe(E));
  if (Err)
    return std::move(Err);
  for (const object::ExportEntry &E : Obj.exports(Err))
    Tables.Exports.push_back(formatv("{0} flags {1} address {2:x} other {3} "
                                     "{4}",
                                     E.name(), E.flags(), E.address(),
                                     E.other(), E.otherName())
                                 .str());
  if (Err)
    return std::move(Err);
  if (Image.findCommand(MachO::LC_DYLD_CHAINED_FIXUPS)) {
    for (const object::MachOChainedFixupEntry &E : Obj.fixupTable(Err))
      Tables.ChainedFixups.push_back(
          formatv("{0:x} {1} {2} library {3} addend {4} value {5:x}",
                  E.address(), E.isBind() ? "bind" : "rebase", E.symbolName(),
                  E.ordinal(), E.addend(), E.pointerValue())
              .str());
    if (Err)
      return std::move(Err);
  }
  return Tables;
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

Expected<std::string> machotest::stripSignature(const TestImage &Image) {
  const LoadCommand *SignatureCommand =
      Image.findCommand(MachO::LC_CODE_SIGNATURE);
  const Segment *LinkEdit = Image.findSegment("__LINKEDIT");
  if (!SignatureCommand || !LinkEdit ||
      SignatureCommand != &Image.commands().back())
    return makeError("LC_CODE_SIGNATURE is not the last load command");
  uint64_t End = LinkEdit->Cmd.fileoff;
  for (const LinkEditPiece &Piece : getLinkEditPieces(Image))
    if (Piece.Kind != PieceKind::CodeSignature)
      End = std::max(End, Piece.Offset + Piece.Size);

  std::string File = Image.data().substr(0, End).str();
  write32le(&File[offsetof(MachO::mach_header_64, ncmds)],
            Image.header().ncmds - 1);
  write32le(&File[offsetof(MachO::mach_header_64, sizeofcmds)],
            Image.header().sizeofcmds - SignatureCommand->Data.size());
  memset(&File[SignatureCommand->Offset], 0, SignatureCommand->Data.size());
  write64le(&File[Image.commands()[LinkEdit->CommandIndex].Offset +
                  offsetof(MachO::segment_command_64, filesize)],
            End - LinkEdit->Cmd.fileoff);
  return File;
}
