//===- bolt/unittests/Rewrite/MachOWriter.cpp -----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOWriter.h"
#include "MachOTestUtils.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <algorithm>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using namespace llvm::support::endian;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

namespace {

/// The request of a test to the writer.
struct Request {
  struct Patch {
    uint64_t Address;
    std::vector<uint8_t> Bytes;
  };
  struct NewSymbol {
    std::string Name;
    uint64_t Address;
  };

  std::vector<MachOWriter::Segment> Segments;
  std::vector<Patch> Patches;
  std::optional<std::string> UnwindInfo;
  std::vector<NewSymbol> Symbols;
  std::vector<uint64_t> FunctionStarts;
  bool KeepUUID = false;
  std::optional<uint64_t> Entry;
  bool MatchImageOffset = false;
  std::string OutputName;
  // Expected unmapped padding before the new segments.
  uint64_t ExpectedFilePadding = 0;
};

/// The changes that the writer made to the load commands of the input, among
/// those that it may make.
struct Changes {
  /// Types of the commands that are gone, in the order of the input.
  std::vector<uint32_t> Removed;
  bool BuildToolsRemoved = false;
  bool SignatureAdded = false;
};

struct Output {
  std::unique_ptr<TestImage> Image;
  std::vector<std::string> Notes;
  Changes Made;
};

const uint32_t CodeFlags =
    MachO::S_ATTR_PURE_INSTRUCTIONS | MachO::S_ATTR_SOME_INSTRUCTIONS;
const uint32_t ReadExecute = MachO::VM_PROT_READ | MachO::VM_PROT_EXECUTE;
const uint32_t ReadWrite = MachO::VM_PROT_READ | MachO::VM_PROT_WRITE;
/// The page size of an arm64 image.
const uint64_t Page = 0x4000;

} // namespace

static bool isZero(StringRef Bytes) {
  return llvm::all_of(Bytes, [](char C) { return C == 0; });
}

/// Bytes that change from one position to the next.
static std::string pattern(size_t Size, uint8_t Seed) {
  std::string Bytes(Size, '\0');
  for (size_t I = 0; I != Size; ++I)
    Bytes[I] = static_cast<char>((Seed + 7 * I + (I >> 8)) | 1);
  return Bytes;
}

/// An executable segment at \p Address with \p Size bytes of contents and
/// \p NumSections sections that share them.
static MachOWriter::Segment codeSegment(uint64_t Address, size_t Size = 256,
                                        unsigned NumSections = 1,
                                        StringRef Name = "__BOLT") {
  MachOWriter::Segment S;
  S.Name = Name.str();
  S.Address = Address;
  S.Contents = pattern(Size, 0x40);
  S.VMSize = Size;
  S.Prot = ReadExecute;
  for (unsigned I = 0; I != NumSections; ++I) {
    MachOWriter::Section Sec;
    Sec.Name = I ? ("__text" + Twine(I)).str() : "__text";
    Sec.Size = Size / NumSections;
    Sec.Address = Address + I * Sec.Size;
    Sec.Align = 2;
    Sec.Flags = CodeFlags;
    S.Sections.push_back(std::move(Sec));
  }
  return S;
}

/// Return the address at which the segment after \p S has to start.
static uint64_t addressAfter(const MachOWriter::Segment &S, uint64_t Page) {
  return alignTo(S.Address + std::max<uint64_t>(S.VMSize, S.Contents.size()),
                 Page);
}

/// A failed write must not emit even a partial file.
static Expected<SmallString<0>> serialize(MachOWriter &Writer) {
  SmallString<0> Bytes;
  raw_svector_ostream OS(Bytes);
  if (Error E = Writer.write(OS)) {
    EXPECT_EQ(Bytes.size(), 0u);
    return std::move(E);
  }
  return Bytes;
}

/// Reparse successful output independently of the writer.
static Expected<std::unique_ptr<TestImage>> writeImage(MachOWriter &Writer) {
  auto Bytes = serialize(Writer);
  if (!Bytes)
    return Bytes.takeError();
  auto Image = TestImage::create(*Bytes, "out");
  if (!Image)
    return createFileError("reparsing writer output", Image.takeError());
  return Image;
}

static Expected<std::unique_ptr<MachOWriter>> createWriter(const TestImage &In,
                                                           const Request &R) {
  Expected<std::unique_ptr<MachOWriter>> WriterOrErr =
      MachOWriter::create(In.object());
  if (!WriterOrErr)
    return WriterOrErr.takeError();
  MachOWriter &Writer = **WriterOrErr;
  for (const MachOWriter::Segment &S : R.Segments)
    Writer.addSegment(S);
  for (const Request::Patch &P : R.Patches)
    Writer.addPatch(P.Address, P.Bytes);
  if (R.UnwindInfo)
    Writer.setUnwindInfo(*R.UnwindInfo);
  for (const Request::NewSymbol &S : R.Symbols)
    Writer.addSymbol(S.Name, S.Address);
  for (uint64_t Address : R.FunctionStarts)
    Writer.addFunctionStart(Address);
  if (R.Entry)
    Writer.setEntryAddress(*R.Entry);
  if (R.KeepUUID)
    Writer.setKeepUUID(true);
  if (R.MatchImageOffset)
    Writer.setMatchImageOffset(true);
  if (!R.OutputName.empty())
    Writer.setOutputName(R.OutputName);
  return WriterOrErr;
}

static Expected<Output> write(const TestImage &In, const Request &R) {
  auto Writer = createWriter(In, R);
  if (!Writer)
    return createFileError("creating writer", Writer.takeError());
  auto Image = writeImage(**Writer);
  if (!Image)
    return Image.takeError();
  Output Out;
  Out.Notes.assign((*Writer)->getNotes().begin(), (*Writer)->getNotes().end());
  Out.Image = std::move(*Image);
  return std::move(Out);
}

static std::string createFailure(const TestImage &In) {
  auto Writer = MachOWriter::create(In.object());
  if (!Writer)
    return toString(Writer.takeError());
  ADD_FAILURE() << "create() accepted the input";
  return {};
}

static std::string writeFailure(const TestImage &In, const Request &R) {
  auto Writer = createWriter(In, R);
  if (!Writer) {
    ADD_FAILURE() << "create() failed before write(): "
                  << toString(Writer.takeError());
    return {};
  }
  auto Bytes = serialize(**Writer);
  if (!Bytes)
    return toString(Bytes.takeError());
  ADD_FAILURE() << "write() succeeded with " << Bytes->size() << " bytes";
  return {};
}

static bool hasNote(const Output &Out, StringRef Text) {
  return llvm::any_of(Out.Notes, [&](const std::string &Note) {
    return StringRef(Note).contains_insensitive(Text);
  });
}

//===----------------------------------------------------------------------===//
// Checks that every output has to pass
//===----------------------------------------------------------------------===//

static bool isRemovable(const LoadCommand &C) {
  switch (C.Cmd) {
  case MachO::LC_SOURCE_VERSION:
  case MachO::LC_SEGMENT_SPLIT_INFO:
  case MachO::LC_DYLIB_CODE_SIGN_DRS:
    return true;
  case MachO::LC_DATA_IN_CODE:
    return read32le(C.Data.data() + 12) == 0;
  default:
    return false;
  }
}

static bool isLinkEdit(const LoadCommand &C) {
  return C.Cmd == MachO::LC_SEGMENT_64 &&
         C.Data.substr(8, 16).rtrim('\0') == "__LINKEDIT";
}

/// Compare a load command of the input with its counterpart in the output.
/// Fields that the writer has to update are ignored here: other checks examine
/// their values.
static void checkKeptCommand(const Request &R, const LoadCommand &Old,
                             const LoadCommand &New, Changes &Made) {
  std::string A = Old.Data.str();
  std::string B = New.Data.str();
  auto Ignore = [&](size_t Offset, size_t Size) {
    for (std::string *S : {&A, &B})
      if (Offset + Size <= S->size())
        memset(&(*S)[Offset], 0, Size);
  };
  switch (Old.Cmd) {
  case MachO::LC_SEGMENT_64:
    // Section headers are compared by checkSections().
    if (isLinkEdit(Old))
      Ignore(offsetof(MachO::segment_command_64, vmaddr), 32);
    A.resize(std::min(A.size(), sizeof(MachO::segment_command_64)));
    B.resize(std::min(B.size(), sizeof(MachO::segment_command_64)));
    break;
  case MachO::LC_SYMTAB:
    Ignore(8, 16);
    break;
  case MachO::LC_DYSYMTAB:
    Ignore(offsetof(MachO::dysymtab_command, nlocalsym), 8);
    Ignore(offsetof(MachO::dysymtab_command, iundefsym), 4);
    Ignore(offsetof(MachO::dysymtab_command, indirectsymoff), 4);
    break;
  case MachO::LC_DYLD_INFO:
  case MachO::LC_DYLD_INFO_ONLY:
    for (unsigned Offset = 8; Offset != 48; Offset += 8)
      Ignore(Offset, 4);
    Ignore(offsetof(MachO::dyld_info_command, export_size), 4);
    break;
  case MachO::LC_DYLD_EXPORTS_TRIE:
  case MachO::LC_DYLD_CHAINED_FIXUPS:
  case MachO::LC_FUNCTION_STARTS:
  case MachO::LC_CODE_SIGNATURE:
    Ignore(8, 8);
    break;
  case MachO::LC_SEGMENT_SPLIT_INFO:
  case MachO::LC_DATA_IN_CODE:
  case MachO::LC_DYLIB_CODE_SIGN_DRS:
    Ignore(8, 4);
    break;
  case MachO::LC_UUID:
    if (!R.KeepUUID)
      Ignore(8, 16);
    break;
  case MachO::LC_BUILD_VERSION:
    if (A != B) {
      // The tool entries may go; the rest of the command stays.
      EXPECT_EQ(B.size(), 24u);
      EXPECT_EQ(StringRef(B).substr(8, 12), StringRef(A).substr(8, 12))
          << "platform, minos or sdk changed";
      EXPECT_NE(read32le(A.data() + 20), 0u);
      EXPECT_EQ(read32le(B.data() + 20), 0u) << "ntools";
      Made.BuildToolsRemoved = true;
      return;
    }
    break;
  default:
    break;
  }
  EXPECT_EQ(toHex(A), toHex(B))
      << formatv("load command {0:x} at {1} changed", Old.Cmd, Old.Offset)
             .str();
}

/// Check the Mach-O header and the load commands: the commands of the input
/// in their order, without the ones the writer may remove, and the new
/// segments directly before __LINKEDIT.
static Changes checkCommands(const TestImage &In, const Request &R,
                             const TestImage &Out) {
  Changes Made;
  const MachO::mach_header_64 &Old = In.header();
  const MachO::mach_header_64 &New = Out.header();
  EXPECT_EQ(New.magic, Old.magic);
  EXPECT_EQ(New.cputype, Old.cputype);
  EXPECT_EQ(New.cpusubtype, Old.cpusubtype);
  EXPECT_EQ(New.filetype, Old.filetype);
  EXPECT_EQ(New.flags, Old.flags);
  EXPECT_EQ(New.reserved, Old.reserved);
  EXPECT_LE(Out.endOfCommands(), Out.firstSectionOffset());

  ArrayRef<LoadCommand> Commands = Out.commands();
  size_t Next = 0;
  // Commands that the output may have and the input does not.
  auto SkipAdded = [&] {
    for (; Next != Commands.size(); ++Next) {
      const uint32_t Cmd = Commands[Next].Cmd;
      if (Cmd == MachO::LC_CODE_SIGNATURE &&
          !In.findCommand(MachO::LC_CODE_SIGNATURE))
        Made.SignatureAdded = true;
      else
        break;
    }
  };
  for (const LoadCommand &C : In.commands()) {
    SkipAdded();
    if (isLinkEdit(C)) {
      for (const MachOWriter::Segment &S : R.Segments) {
        if (Next == Commands.size() ||
            Commands[Next].Cmd != MachO::LC_SEGMENT_64 ||
            Commands[Next].Data.substr(8, 16).rtrim('\0') != S.Name) {
          ADD_FAILURE() << "no command for segment " << S.Name
                        << " directly before __LINKEDIT";
          return Made;
        }
        ++Next;
      }
    }
    if (Next != Commands.size() && Commands[Next].Cmd == C.Cmd) {
      checkKeptCommand(R, C, Commands[Next++], Made);
      continue;
    }
    if (isRemovable(C)) {
      Made.Removed.push_back(C.Cmd);
      continue;
    }
    ADD_FAILURE() << formatv("load command {0:x} of the input is missing or "
                             "not where it was",
                             C.Cmd)
                         .str();
    return Made;
  }
  SkipAdded();
  EXPECT_EQ(Next, Commands.size()) << "unexpected load commands at the end";
  return Made;
}

/// Check the section headers of the segments of the input. Returns, for
/// each section ordinal of the input, the ordinal in the output.
static std::vector<unsigned>
checkSections(const TestImage &In, const Request &R, const TestImage &Out) {
  std::vector<unsigned> Map(In.numSections() + 1, 0);
  const size_t NumNew = R.Segments.size();
  if (Out.segments().size() != In.segments().size() + NumNew) {
    ADD_FAILURE() << "wrong number of segments";
    return Map;
  }
  for (size_t I = 0, E = In.segments().size(); I != E; ++I) {
    const Segment &Old = In.segments()[I];
    const Segment &New = Out.segments()[I + 1 == E ? I + NumNew : I];
    SCOPED_TRACE(Old.name().str());
    EXPECT_EQ(New.name(), Old.name());
    if (!Old.Sections.empty())
      EXPECT_EQ(New.FirstOrdinal, Old.FirstOrdinal);
    if (New.Sections.size() != Old.Sections.size()) {
      ADD_FAILURE() << "wrong number of sections";
      continue;
    }
    std::vector<unsigned> Others;
    bool Moved = false;
    for (unsigned J = 0, N = Old.Sections.size(); J != N; ++J) {
      const MachO::section_64 &S = Old.Sections[J];
      auto Found = llvm::find_if(New.Sections, [&](const MachO::section_64 &T) {
        return sectionName(T) == sectionName(S);
      });
      if (Found == New.Sections.end()) {
        ADD_FAILURE() << "section " << sectionName(S).str() << " is gone";
        continue;
      }
      const MachO::section_64 &T = *Found;
      const unsigned Position = Found - New.Sections.begin();
      Map[Old.FirstOrdinal + J] = New.FirstOrdinal + Position;
      const bool IsTable = R.UnwindInfo && Old.name() == "__TEXT" &&
                           sectionName(S) == "__unwind_info";
      SCOPED_TRACE(sectionName(S).str());
      if (IsTable) {
        Moved = T.addr != S.addr;
        if (!Moved)
          EXPECT_EQ(Position, J);
      } else {
        Others.push_back(Position);
        EXPECT_EQ(T.addr, S.addr);
        EXPECT_EQ(T.size, S.size);
        EXPECT_EQ(T.offset, S.offset);
      }
      EXPECT_EQ(StringRef(T.segname, 16), StringRef(S.segname, 16));
      EXPECT_EQ(T.align, S.align);
      EXPECT_EQ(T.reloff, S.reloff);
      EXPECT_EQ(T.nreloc, S.nreloc);
      EXPECT_EQ(T.flags, S.flags);
      EXPECT_EQ(T.reserved1, S.reserved1);
      EXPECT_EQ(T.reserved2, S.reserved2);
      EXPECT_EQ(T.reserved3, S.reserved3);
    }
    EXPECT_TRUE(llvm::is_sorted(Others)) << "sections changed their order";
    // A table that moved takes the position that its address gives it.
    if (Moved)
      for (unsigned J = 1, N = New.Sections.size(); J < N; ++J)
        EXPECT_LT(New.Sections[J - 1].addr, New.Sections[J].addr)
            << "section headers are not in address order";
  }
  return Map;
}

/// Check the new segments and where __LINKEDIT went.
static void checkLayout(const TestImage &In, const Request &R,
                        const TestImage &Out) {
  const Segment &OldLinkEdit = In.segments().back();
  ASSERT_EQ(OldLinkEdit.name(), "__LINKEDIT");
  ASSERT_EQ(Out.segments().size(), In.segments().size() + R.Segments.size());
  const size_t NumOld = In.segments().size() - 1;
  uint64_t Address = OldLinkEdit.Cmd.vmaddr;
  uint64_t Offset = OldLinkEdit.Cmd.fileoff + R.ExpectedFilePadding;
  ASSERT_LE(Offset, Out.size());
  EXPECT_TRUE(isZero(Out.data().slice(OldLinkEdit.Cmd.fileoff, Offset)));
  unsigned Ordinal = In.numSections() + 1;
  for (size_t I = 0, E = R.Segments.size(); I != E; ++I) {
    const MachOWriter::Segment &Want = R.Segments[I];
    const Segment &Got = Out.segments()[NumOld + I];
    SCOPED_TRACE("new segment " + Want.Name);
    const uint64_t FileSize = alignTo(Want.Contents.size(), Page);
    const uint64_t VMSize = std::max<uint64_t>(Want.VMSize, FileSize);
    EXPECT_EQ(Want.Address, Address) << "the test broke the layout rule";
    EXPECT_EQ(Got.name(), Want.Name);
    EXPECT_EQ(Got.Cmd.vmaddr, Want.Address);
    EXPECT_GE(Got.Cmd.vmsize, VMSize);
    EXPECT_LE(Got.Cmd.vmsize, alignTo(VMSize, Page));
    EXPECT_EQ(Got.Cmd.filesize, FileSize);
    if (FileSize)
      EXPECT_EQ(Got.Cmd.fileoff, Offset);
    EXPECT_EQ(Got.Cmd.initprot, Want.Prot);
    EXPECT_EQ(Got.Cmd.maxprot, Want.Prot);
    EXPECT_EQ(Got.Cmd.flags, 0u);
    EXPECT_EQ(Got.FirstOrdinal, Ordinal);
    ASSERT_EQ(Got.Sections.size(), Want.Sections.size());
    for (size_t J = 0, N = Want.Sections.size(); J != N; ++J) {
      const MachO::section_64 &S = Got.Sections[J];
      const MachOWriter::Section &W = Want.Sections[J];
      SCOPED_TRACE(W.Name);
      EXPECT_EQ(sectionName(S), W.Name);
      EXPECT_EQ(StringRef(S.segname, 16).rtrim('\0'), Want.Name);
      EXPECT_EQ(S.addr, W.Address);
      EXPECT_EQ(S.size, W.Size);
      EXPECT_EQ(S.align, W.Align);
      EXPECT_EQ(S.flags, W.Flags);
      EXPECT_EQ(S.reloff, 0u);
      EXPECT_EQ(S.nreloc, 0u);
      if (W.Address + W.Size <= Want.Address + Want.Contents.size())
        EXPECT_EQ(S.offset, Got.Cmd.fileoff + (W.Address - Want.Address));
    }
    ASSERT_LE(Got.Cmd.fileoff + FileSize, Out.size());
    EXPECT_EQ(toHex(Out.data().substr(Got.Cmd.fileoff, Want.Contents.size())),
              toHex(Want.Contents))
        << "wrong contents";
    EXPECT_TRUE(isZero(Out.data().substr(Got.Cmd.fileoff + Want.Contents.size(),
                                         FileSize - Want.Contents.size())));
    Ordinal += Want.Sections.size();
    Address = alignTo(Want.Address + VMSize, Page);
    Offset += FileSize;
  }
  const Segment &LinkEdit = Out.segments().back();
  EXPECT_EQ(LinkEdit.name(), "__LINKEDIT");
  EXPECT_EQ(LinkEdit.Cmd.vmaddr, Address);
  EXPECT_EQ(LinkEdit.Cmd.fileoff, Offset);
  EXPECT_GE(LinkEdit.Cmd.vmsize, LinkEdit.Cmd.filesize);
  EXPECT_EQ(LinkEdit.fileEnd(), Out.size())
      << "the file has to end where __LINKEDIT ends";
}

/// Check the bytes before the old __LINKEDIT: they are the bytes of the
/// input but for the header, the load commands, the patches and the unwind
/// table.
static void checkContents(const TestImage &In, const Request &R,
                          const TestImage &Out) {
  const uint64_t End = In.segments().back().Cmd.fileoff;
  ASSERT_GE(Out.size(), End);
  std::vector<bool> MayChange(End, false);
  auto Mark = [&](uint64_t Offset, uint64_t Size) {
    for (uint64_t I = Offset; I < Offset + Size && I < End; ++I)
      MayChange[I] = true;
  };
  Mark(0, std::max(In.endOfCommands(), Out.endOfCommands()));

  for (const Request::Patch &P : R.Patches) {
    std::optional<uint64_t> Offset = In.fileOffsetOf(P.Address);
    ASSERT_TRUE(Offset);
    EXPECT_EQ(toHex(Out.data().substr(*Offset, P.Bytes.size())),
              toHex(P.Bytes));
    Mark(*Offset, P.Bytes.size());
  }

  if (R.UnwindInfo) {
    const MachO::section_64 *Old = In.findSection("__TEXT", "__unwind_info");
    const MachO::section_64 *New = Out.findSection("__TEXT", "__unwind_info");
    const Segment *Text = Out.findSegment("__TEXT");
    ASSERT_TRUE(Old && New && Text);
    const uint64_t NewEnd = New->offset + New->size;
    EXPECT_EQ(New->size, R.UnwindInfo->size());
    EXPECT_EQ(New->offset % 4, 0u);
    EXPECT_EQ(New->addr - Text->Cmd.vmaddr, New->offset - Text->Cmd.fileoff);
    EXPECT_GE(New->offset, Out.endOfCommands());
    ASSERT_LE(NewEnd, Text->fileEnd());
    EXPECT_EQ(toHex(Out.data().substr(New->offset, New->size)),
              toHex(*R.UnwindInfo))
        << "wrong table";
    for (const MachO::section_64 &S : Text->Sections)
      if (&S != New && S.size)
        EXPECT_TRUE(S.offset >= NewEnd || S.offset + S.size <= New->offset)
            << "the table overlaps " << sectionName(S).str();
    for (uint64_t I = Old->offset, E = Old->offset + Old->size; I != E; ++I)
      if ((I < New->offset || I >= NewEnd) && Out.data()[I]) {
        ADD_FAILURE() << "byte " << I << " of the old table is not zero";
        break;
      }
    Mark(Old->offset, Old->size);
    Mark(New->offset, New->size);
  }

  for (uint64_t I = 0; I != End; ++I)
    if (!MayChange[I] && In.data()[I] != Out.data()[I]) {
      ADD_FAILURE() << "byte " << I << " of the input changed";
      break;
    }
}

static std::vector<std::string>
kindsIn(const std::vector<LinkEditPiece> &Pieces,
        const std::vector<LinkEditPiece> &Other) {
  std::vector<std::string> Names;
  for (const LinkEditPiece &P : Pieces)
    if (llvm::any_of(Other,
                     [&](const LinkEditPiece &O) { return O.Kind == P.Kind; }))
      Names.push_back(toString(P.Kind).str());
  return Names;
}

/// Check __LINKEDIT: every byte belongs to a piece or is zero padding before
/// an aligned piece, and the pieces have the order of the input.
static void checkLinkEdit(const TestImage &In, const TestImage &Out) {
  std::vector<LinkEditPiece> Pieces = getLinkEditPieces(Out);
  uint64_t Position = Out.segments().back().Cmd.fileoff;
  for (const LinkEditPiece &P : Pieces) {
    SCOPED_TRACE(toString(P.Kind).str());
    const uint64_t Alignment = P.Kind == PieceKind::CodeSignature ? 16 : 8;
    EXPECT_EQ(P.Offset % Alignment, 0u);
    ASSERT_GE(P.Offset, Position) << "overlaps the piece before it";
    ASSERT_LE(P.Offset + P.Size, Out.size());
    EXPECT_LT(P.Offset - Position, Alignment) << "unexplained gap";
    EXPECT_TRUE(isZero(Out.data().substr(Position, P.Offset - Position)));
    Position = P.Offset + P.Size;
  }
  EXPECT_EQ(Position, Out.size());
  if (Out.findCommand(MachO::LC_CODE_SIGNATURE) && !Pieces.empty())
    EXPECT_EQ(Pieces.back().Kind, PieceKind::CodeSignature);
  std::vector<LinkEditPiece> OldPieces = getLinkEditPieces(In);
  EXPECT_EQ(kindsIn(Pieces, OldPieces), kindsIn(OldPieces, Pieces));
}

static std::string describe(const Symbol &S) {
  return formatv("{0} strx {1} type {2:x} sect {3} desc {4:x} value {5:x}",
                 S.Name, S.StringIndex, S.Type, S.Section, S.Desc, S.Value)
      .str();
}

/// Check the symbol table, the indirect symbols and the strings. \p Map
/// gives the new ordinal of each section of the input.
static void checkSymbols(const TestImage &In, const Request &R,
                         const TestImage &Out, ArrayRef<unsigned> Map) {
  Expected<std::vector<Symbol>> Old = readSymbols(In);
  Expected<std::vector<Symbol>> New = readSymbols(Out);
  ASSERT_THAT_EXPECTED(Old, Succeeded());
  ASSERT_THAT_EXPECTED(New, Succeeded());
  const size_t Added = R.Symbols.size();
  ASSERT_EQ(New->size(), Old->size() + Added);
  const MachO::dysymtab_command OD = In.object().getDysymtabLoadCommand();
  const MachO::dysymtab_command ND = Out.object().getDysymtabLoadCommand();
  const size_t Insert = OD.ilocalsym + OD.nlocalsym;
  EXPECT_EQ(ND.ilocalsym, OD.ilocalsym);
  EXPECT_EQ(ND.nlocalsym, OD.nlocalsym + Added);
  EXPECT_EQ(ND.iextdefsym, OD.iextdefsym + Added);
  EXPECT_EQ(ND.nextdefsym, OD.nextdefsym);
  EXPECT_EQ(ND.iundefsym, OD.iundefsym + Added);
  EXPECT_EQ(ND.nundefsym, OD.nundefsym);

  // The symbols of the input: unchanged, but n_sect follows its section.
  // The n_sect of N_OSO is a CPU subtype.
  for (size_t I = 0, E = Old->size(); I != E; ++I) {
    Symbol Want = (*Old)[I];
    if (Want.Section != MachO::NO_SECT && Want.Type != MachO::N_OSO &&
        Want.Section < Map.size())
      Want.Section = Map[Want.Section];
    EXPECT_EQ(describe((*New)[I < Insert ? I : I + Added]), describe(Want))
        << "symbol " << I;
  }

  // The new ones: local, at the end of the local symbols.
  std::vector<std::pair<std::string, uint64_t>> Want, Got;
  for (const Request::NewSymbol &S : R.Symbols)
    Want.push_back({S.Name, S.Address});
  for (size_t I = 0; I != Added; ++I) {
    const Symbol &S = (*New)[Insert + I];
    EXPECT_EQ(S.Type, MachO::N_SECT) << S.Name;
    EXPECT_EQ(S.Desc, 0u) << S.Name;
    EXPECT_EQ(S.Section, Out.sectionOrdinalOf(S.Value)) << S.Name;
    EXPECT_GT(S.Section, In.numSections()) << S.Name;
    Got.push_back({S.Name, S.Value});
  }
  llvm::sort(Want);
  llvm::sort(Got);
  EXPECT_EQ(Got, Want);

  const LoadCommand *OldTable = In.findCommand(MachO::LC_SYMTAB);
  const LoadCommand *NewTable = Out.findCommand(MachO::LC_SYMTAB);
  ASSERT_TRUE(OldTable && NewTable);
  StringRef OldStrings = In.data().substr(read32le(OldTable->Data.data() + 16),
                                          read32le(OldTable->Data.data() + 20));
  StringRef NewStrings =
      Out.data().substr(read32le(NewTable->Data.data() + 16),
                        read32le(NewTable->Data.data() + 20));
  EXPECT_EQ(NewStrings.size() % 8, 0u);
  EXPECT_TRUE(NewStrings.starts_with(OldStrings.rtrim('\0')))
      << "the strings of the input changed";

  Expected<std::vector<uint32_t>> OldIndirect = readIndirectSymbols(In);
  Expected<std::vector<uint32_t>> NewIndirect = readIndirectSymbols(Out);
  ASSERT_THAT_EXPECTED(OldIndirect, Succeeded());
  ASSERT_THAT_EXPECTED(NewIndirect, Succeeded());
  ASSERT_EQ(NewIndirect->size(), OldIndirect->size());
  for (size_t I = 0, E = OldIndirect->size(); I != E; ++I) {
    uint32_t Entry = (*OldIndirect)[I];
    if (!(Entry &
          (MachO::INDIRECT_SYMBOL_LOCAL | MachO::INDIRECT_SYMBOL_ABS)) &&
        Entry >= Insert)
      Entry += Added;
    EXPECT_EQ((*NewIndirect)[I], Entry) << "indirect symbol " << I;
  }
}

static void checkFunctionStarts(const TestImage &In, const Request &R,
                                const TestImage &Out) {
  if (!In.findCommand(MachO::LC_FUNCTION_STARTS)) {
    EXPECT_FALSE(Out.findCommand(MachO::LC_FUNCTION_STARTS));
    return;
  }
  Expected<std::vector<uint64_t>> Old = readFunctionStarts(In);
  Expected<std::vector<uint64_t>> New = readFunctionStarts(Out);
  ASSERT_THAT_EXPECTED(Old, Succeeded());
  ASSERT_THAT_EXPECTED(New, Succeeded());
  std::vector<uint64_t> Want = *Old;
  Want.insert(Want.end(), R.FunctionStarts.begin(), R.FunctionStarts.end());
  llvm::sort(Want);
  Want.erase(std::unique(Want.begin(), Want.end()), Want.end());
  EXPECT_EQ(*New, Want);
  EXPECT_EQ(toHex(Out.linkEditBytes(MachO::LC_FUNCTION_STARTS)),
            toHex(encodeFunctionStarts(Want, Out.imageBase())));
}

/// Check the chained fixups: the header describes the segments of the output
/// and still leads to the tables and to the chains of the input.
static void checkChainedFixups(const TestImage &In, const TestImage &Out) {
  Expected<ChainedFixups> Old = readChainedFixups(In);
  Expected<ChainedFixups> New = readChainedFixups(Out);
  ASSERT_THAT_EXPECTED(Old, Succeeded());
  ASSERT_THAT_EXPECTED(New, Succeeded());
  EXPECT_EQ(New->Header.starts_offset, Old->Header.starts_offset);
  EXPECT_EQ(New->Header.imports_count, Old->Header.imports_count);
  EXPECT_EQ(New->Header.imports_format, Old->Header.imports_format);
  EXPECT_EQ(New->Header.symbols_format, Old->Header.symbols_format);
  ASSERT_EQ(New->SegInfoOffsets.size(), Out.segments().size())
      << "seg_count is not the number of segments";
  ASSERT_EQ(Old->SegInfoOffsets.size(), In.segments().size());

  const size_t NumOld = In.segments().size() - 1;
  const size_t NumNew = Out.segments().size() - In.segments().size();
  const StringRef Data = Out.linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS);
  // Parts of the data: (offset, size).
  std::vector<std::pair<uint64_t, uint64_t>> Parts = {
      {0, sizeof(MachO::dyld_chained_fixups_header)},
      {New->Header.starts_offset, 4 + 4 * New->SegInfoOffsets.size()},
      {New->Header.imports_offset, New->Imports.size()},
      {New->Header.symbols_offset, New->Symbols.size()}};
  for (size_t I = 0, E = New->SegInfos.size(); I != E; ++I) {
    SCOPED_TRACE("segment " + Twine(I));
    if (I >= NumOld && I < NumOld + NumNew) {
      EXPECT_EQ(New->SegInfoOffsets[I], 0u) << "a new segment has no fixups";
      continue;
    }
    EXPECT_EQ(toHex(New->SegInfos[I]),
              toHex(Old->SegInfos[I < NumOld ? I : I - NumNew]));
    EXPECT_EQ(New->SegInfoPositions[I] % 8, 0u);
    if (New->SegInfoPositions[I])
      Parts.push_back({New->SegInfoPositions[I], New->SegInfos[I].size()});
  }
  llvm::sort(Parts);
  for (size_t I = 0, E = Parts.size(); I != E; ++I) {
    EXPECT_LE(Parts[I].first + Parts[I].second,
              I + 1 == E ? Data.size() : Parts[I + 1].first)
        << "part at " << Parts[I].first << " overlaps what follows";
  }
  EXPECT_EQ(toHex(New->Imports), toHex(Old->Imports));
  EXPECT_EQ(New->Symbols, Old->Symbols);
  EXPECT_EQ(New->ImportDescriptions, Old->ImportDescriptions);
  EXPECT_EQ(New->Fixups, Old->Fixups);
}

/// Check what dyld reads: the same rebases, binds and exports as before.
static void checkFixups(const TestImage &In, const TestImage &Out) {
  Expected<DyldTables> Old = readDyldTables(In);
  Expected<DyldTables> New = readDyldTables(Out);
  ASSERT_THAT_EXPECTED(Old, Succeeded());
  ASSERT_THAT_EXPECTED(New, Succeeded());
  EXPECT_EQ(New->Rebases, Old->Rebases);
  EXPECT_EQ(New->Binds, Old->Binds);
  EXPECT_EQ(New->LazyBinds, Old->LazyBinds);
  EXPECT_EQ(New->WeakBinds, Old->WeakBinds);
  EXPECT_EQ(New->Exports, Old->Exports);
  EXPECT_EQ(New->ChainedFixups, Old->ChainedFixups);

  // Byte copies.
  object::MachOObjectFile &A = In.object();
  object::MachOObjectFile &B = Out.object();
  EXPECT_EQ(B.getDyldInfoRebaseOpcodes(), A.getDyldInfoRebaseOpcodes());
  EXPECT_EQ(B.getDyldInfoBindOpcodes(), A.getDyldInfoBindOpcodes());
  EXPECT_EQ(B.getDyldInfoWeakBindOpcodes(), A.getDyldInfoWeakBindOpcodes());
  EXPECT_EQ(B.getDyldInfoLazyBindOpcodes(), A.getDyldInfoLazyBindOpcodes());
  auto Exports = [](const TestImage &Image) {
    if (Image.findCommand(MachO::LC_DYLD_EXPORTS_TRIE))
      return Image.linkEditBytes(MachO::LC_DYLD_EXPORTS_TRIE);
    return toStringRef(Image.object().getDyldInfoExportsTrie());
  };
  // Only freshly generated pointer-alignment zeros may follow the copied
  // prefix. The last live bytes can themselves be zero.
  StringRef OldExports = Exports(In), NewExports = Exports(Out);
  EXPECT_EQ(NewExports.size() % 8, 0u);
  EXPECT_TRUE(OldExports.starts_with(NewExports.rtrim('\0')));
  for (uint32_t Cmd : {MachO::LC_DATA_IN_CODE, MachO::LC_DYLIB_CODE_SIGN_DRS})
    if (Out.findCommand(Cmd))
      EXPECT_EQ(toHex(Out.linkEditBytes(Cmd)), toHex(In.linkEditBytes(Cmd)));

  if (In.findCommand(MachO::LC_DYLD_CHAINED_FIXUPS))
    checkChainedFixups(In, Out);
}

static void checkUUID(const TestImage &In, const Request &R,
                      const TestImage &Out) {
  EXPECT_EQ(Out.uuid().size(), In.uuid().size());
  if (In.uuid().empty())
    return;
  if (R.KeepUUID) {
    EXPECT_EQ(toHex(Out.uuid()), toHex(In.uuid()));
    return;
  }
  EXPECT_NE(toHex(Out.uuid()), toHex(In.uuid()));
  EXPECT_FALSE(isZero(Out.uuid()));
}

/// Check the signature: byte for byte what ld64.lld writes for this file.
static void checkSignature(const TestImage &In, const Request &R,
                           const TestImage &Out) {
  const bool WasSigned = In.findCommand(MachO::LC_CODE_SIGNATURE);
  if (!WasSigned && !In.requiresSignature()) {
    EXPECT_FALSE(Out.findCommand(MachO::LC_CODE_SIGNATURE));
    EXPECT_GE(Out.firstSectionOffset() - Out.endOfCommands(), 16u)
        << "no room for the load command of a signature added later";
    return;
  }
  ASSERT_EQ(Out.countCommands(MachO::LC_CODE_SIGNATURE), 1u);
  Expected<CodeSignature> New = readCodeSignature(Out);
  ASSERT_THAT_EXPECTED(New, Succeeded());
  std::string Identifier = New->Identifier;
  if (WasSigned) {
    Expected<CodeSignature> Old = readCodeSignature(In);
    ASSERT_THAT_EXPECTED(Old, Succeeded());
    Identifier = Old->Identifier;
  } else if (!R.OutputName.empty()) {
    Identifier = sys::path::filename(R.OutputName).str();
  } else if (!In.installBaseName().empty()) {
    Identifier = In.installBaseName().str();
  }
  EXPECT_EQ(New->Identifier, Identifier);
  EXPECT_FALSE(New->Identifier.empty());

  Expected<std::string> Want = expectedLinkerSignature(Out, Identifier);
  ASSERT_THAT_EXPECTED(Want, Succeeded());
  const MachO::linkedit_data_command Where =
      *Out.linkEditData(MachO::LC_CODE_SIGNATURE);
  EXPECT_EQ(Where.datasize, Want->size());
  EXPECT_EQ(uint64_t(Where.dataoff) + Where.datasize, Out.size());
  EXPECT_EQ(toHex(Out.linkEditBytes(MachO::LC_CODE_SIGNATURE)), toHex(*Want))
      << "not the signature ld64.lld writes for this file";
}

/// Check everything that follows from the input and the request.
static Changes verify(const TestImage &In, const Request &R,
                      const TestImage &Out) {
  Changes Made = checkCommands(In, R, Out);
  std::vector<unsigned> Map = checkSections(In, R, Out);
  checkLayout(In, R, Out);
  checkContents(In, R, Out);
  checkLinkEdit(In, Out);
  checkSymbols(In, R, Out, Map);
  checkFunctionStarts(In, R, Out);
  checkFixups(In, Out);
  checkUUID(In, R, Out);
  checkSignature(In, R, Out);
  return Made;
}

/// Run the writer and verify() the result. Returns nothing, after reporting
/// a test failure, if the writer fails.
static std::optional<Output> writeAndVerify(const TestImage &In,
                                            const Request &R = Request()) {
  Expected<Output> Out = write(In, R);
  if (!Out) {
    ADD_FAILURE() << "writer failed: " << toString(Out.takeError());
    return std::nullopt;
  }
  Out->Made = verify(In, R, *Out->Image);
  return std::move(*Out);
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

} // namespace

//===----------------------------------------------------------------------===//
// Layout
//===----------------------------------------------------------------------===//

static MachOWriter::LayoutPlan plan(const MachOWriter &W,
                                    MachOWriter::LayoutRequest R = {}) {
  auto P = W.planLayout(R);
  if (!P) {
    ADD_FAILURE() << toString(P.takeError());
    return {};
  }
  return *P;
}

static uint64_t loadCommandSpace(const TestImage &In) {
  Expected<std::unique_ptr<MachOWriter>> Writer =
      MachOWriter::create(In.object());
  if (!Writer) {
    ADD_FAILURE() << toString(Writer.takeError());
    return 0;
  }
  return plan(**Writer).LoadCommandSpace;
}

/// N of "-Wl,-headerpad,0x<N>" in \p Message.
static std::optional<uint64_t> headerPadIn(StringRef Message) {
  const StringRef Option = "-Wl,-headerpad,0x";
  size_t Position = Message.find(Option);
  if (Position == StringRef::npos)
    return std::nullopt;
  uint64_t Value;
  if (Message.substr(Position + Option.size())
          .take_while([](char C) { return isHexDigit(C); })
          .getAsInteger(16, Value))
    return std::nullopt;
  return Value;
}

/// True if \p Message has the number \p Value, decimal or hexadecimal with
/// 0x, as a word of its own.
static bool mentionsNumber(StringRef Message, uint64_t Value) {
  for (size_t I = 0, E = Message.size(); I < E; ++I) {
    if (!isDigit(Message[I]) || (I && isAlnum(Message[I - 1])))
      continue;
    const bool IsHex = Message.substr(I).starts_with("0x");
    StringRef Digits =
        Message.substr(IsHex ? I + 2 : I).take_while([&](char C) {
          return IsHex ? isHexDigit(C) : isDigit(C);
        });
    uint64_t Number;
    if (!Digits.getAsInteger(IsHex ? 16 : 10, Number) && Number == Value)
      return true;
    I += Digits.size();
  }
  return false;
}

namespace {

TEST(MachOWriter, Queries) {
  // Unused bytes after the load commands plus what the writer may remove:
  // LC_SOURCE_VERSION, an empty LC_DATA_IN_CODE, the tool of
  // LC_BUILD_VERSION.
  const std::pair<const char *, uint64_t> Spaces[] = {
      {"apple-ld-arm64-exe.yaml", 40 + 16 + 16 + 8},
      {"apple-ld-arm64-exe-dyld-info.yaml", 16408 + 16 + 16 + 8},
      {"lld-arm64-exe.yaml", 512 + 16 + 8},
      {"lld-arm64-dylib.yaml", 512 + 16 + 8}};
  for (auto [Name, Space] : Spaces) {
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
    EXPECT_EQ(plan(**Writer).LoadCommandSpace, Space);
  }
  EXPECT_EQ(MachOWriter::getSegmentCommandSize(0), 72u);
  EXPECT_EQ(MachOWriter::getSegmentCommandSize(3), 72u + 3 * 80);
}

/// A round trip with nothing added. With the UUID kept, the bytes before
/// the signature differ from the input only where the load commands
/// describe __LINKEDIT, the signature and where an empty table would be:
/// Apple's ld and ld64.lld lay a signature out differently, and ld64.lld
/// does not round the size of __LINKEDIT in memory.
TEST(MachOWriter, RoundTrip) {
  for (const char *Name : Fixtures) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> In = loadFixture(Name);
    ASSERT_TRUE(In);
    Request R;
    R.KeepUUID = true;
    std::optional<Output> Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    EXPECT_THAT(Out->Made.Removed, IsEmpty());
    EXPECT_FALSE(Out->Made.BuildToolsRemoved);
    EXPECT_FALSE(hasNote(*Out, "codesign"));

    const uint64_t Signed =
        In->findCommand(MachO::LC_CODE_SIGNATURE)
            ? In->linkEditData(MachO::LC_CODE_SIGNATURE)->dataoff
            : In->size();
    std::vector<bool> MayChange(Signed, false);
    for (const LoadCommand &C : In->commands()) {
      if (isLinkEdit(C) || C.Cmd == MachO::LC_CODE_SIGNATURE)
        std::fill_n(MayChange.begin() + C.Offset, C.Data.size(), true);
      // Canonicalizing the trie can remove trailing allocation padding from
      // the reported size without changing any reachable bytes.
      if (C.Cmd == MachO::LC_DYLD_EXPORTS_TRIE)
        std::fill_n(MayChange.begin() + C.Offset +
                        offsetof(MachO::linkedit_data_command, datasize),
                    4, true);
      if (C.Cmd == MachO::LC_DYLD_INFO || C.Cmd == MachO::LC_DYLD_INFO_ONLY)
        std::fill_n(MayChange.begin() + C.Offset +
                        offsetof(MachO::dyld_info_command, export_size),
                    4, true);
      if (C.Cmd == MachO::LC_DATA_IN_CODE && isRemovable(C))
        std::fill_n(MayChange.begin() + C.Offset + 8, 4, true);
    }
    ASSERT_GE(Out->Image->size(), Signed);
    for (uint64_t I = 0; I != Signed; ++I)
      if (!MayChange[I] && In->data()[I] != Out->Image->data()[I]) {
        ADD_FAILURE() << "byte " << I << " changed";
        break;
      }

    // By default the output gets a UUID of its own, and the same one each
    // time.
    std::optional<Output> First = writeAndVerify(*In);
    std::optional<Output> Second = writeAndVerify(*In);
    ASSERT_TRUE(First && Second);
    const StringRef A = First->Image->data(), B = Second->Image->data();
    ASSERT_EQ(A.size(), B.size());
    // The offset of the first byte that differs.
    const size_t Offset =
        std::mismatch(A.begin(), A.end(), B.begin()).first - A.begin();
    EXPECT_EQ(Offset, A.size()) << "the two outputs differ";
  }
}

TEST(MachOWriter, AddSegments) {
  for (const char *Name : {"apple-ld-arm64-exe-dyld-info.yaml",
                           "lld-arm64-exe.yaml", "lld-arm64-dylib.yaml"}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> In = loadFixture(Name);
    ASSERT_TRUE(In);
    const uint64_t Base = In->segments().back().Cmd.vmaddr;

    // Code that is not a multiple of the page size, in two sections, and
    // memory without contents after it.
    Request R;
    R.Segments.push_back(codeSegment(Base, 2 * Page + 0x120, 2));
    MachOWriter::Segment Data;
    Data.Name = "__BOLT_DATA";
    Data.Address = addressAfter(R.Segments[0], Page);
    Data.VMSize = 3 * Page;
    Data.Prot = ReadWrite;
    Data.Sections.push_back(
        {"__bss", Data.Address, 3 * Page, 3, MachO::S_ZEROFILL});
    R.Segments.push_back(Data);
    R.Symbols = {{"_hot.bolt", Base + 0x40},
                 {"_cold.bolt", R.Segments[0].Sections[1].Address},
                 {"_counters", Data.Address + 8}};
    R.FunctionStarts = {Base + 0x40, Base, Base + 0x40,
                        R.Segments[0].Sections[1].Address};
    std::optional<uint64_t> Entry =
        In->fileOffsetOf(In->findSection("__TEXT", "__text")->addr);
    ASSERT_TRUE(Entry);
    R.Patches.push_back(
        {In->findSection("__TEXT", "__text")->addr, {0x11, 0x22, 0x33, 0x44}});
    std::optional<Output> Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    EXPECT_THAT(Out->Made.Removed, IsEmpty());
  }
}

/// Add a VM-only gap ahead of __LINKEDIT without creating a large test file.
static std::unique_ptr<TestImage> inputWithVMGap(uint64_t Gap) {
  ImageSpec Spec;
  Spec.HeaderPad = 0x1000;
  Spec.Signed = false; // The inputs below vary the VM layout; the writer signs
                       // the output.
  auto Input = build(Spec);
  if (!Input)
    return nullptr;
  std::string Bytes = Input->data().str();
  for (StringRef Name : {"__DATA", "__LINKEDIT"}) {
    const Segment &S = *Input->findSegment(Name);
    uint64_t Off = Input->commands()[S.CommandIndex].Offset;
    if (Name == "__DATA")
      write64le(&Bytes[Off + offsetof(MachO::segment_command_64, vmsize)],
                S.Cmd.vmsize + Gap);
    else
      write64le(&Bytes[Off + offsetof(MachO::segment_command_64, vmaddr)],
                S.Cmd.vmaddr + Gap);
  }
  auto Changed = TestImage::create(Bytes);
  if (!Changed) {
    ADD_FAILURE() << toString(Changed.takeError());
    return nullptr;
  }
  return std::move(*Changed);
}

static MachOWriter::Segment codeWithExceptionTable(uint64_t VA) {
  auto RX = codeSegment(VA, 256, 2);
  RX.Sections.back().Name = "__gcc_except_tab";
  RX.Sections.back().Flags = MachO::S_REGULAR;
  return RX;
}

TEST(MachOWriter, BoundedExceptionTableFilePadding) {
  for (uint64_t Gap : {uint64_t(0), Page, 2 * Page, uint64_t(200) << 20}) {
    SCOPED_TRACE(Gap);
    auto In = inputWithVMGap(Gap);
    ASSERT_TRUE(In);
    uint64_t VA = In->segments().back().Cmd.vmaddr;
    Request R;
    R.MatchImageOffset = true;
    R.Segments.push_back(codeWithExceptionTable(VA));
    R.Segments.push_back({"__BOLT_DATA",
                          VA + Page,
                          "runtime",
                          Page,
                          ReadWrite,
                          {{"__data", VA + Page, 7, 2, 0}}});
    R.FunctionStarts = {VA};
    R.Symbols = {{"_copied", VA}, {"_rw", VA + Page}};
    R.ExpectedFilePadding = Gap == Page ? Page : 0;
    auto Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    EXPECT_LT(Out->Image->size(), 10 * Page);
    const auto *LSDA = Out->Image->findSection("__BOLT", "__gcc_except_tab");
    ASSERT_TRUE(LSDA);
    EXPECT_EQ(LSDA->offset == LSDA->addr - In->imageBase(), Gap <= Page);

    if (Gap != Page)
      continue;
    // Without the request the file gets no padding, whatever the sections
    // of the segment are.
    Request Plain;
    Plain.Segments.push_back(codeWithExceptionTable(VA));
    ASSERT_TRUE(writeAndVerify(*In, Plain));
    // With it, it does not matter what they are.
    for (unsigned Count : {1u, 0u}) {
      Request Asked;
      Asked.MatchImageOffset = true;
      Asked.Segments.push_back(codeSegment(VA, 256, Count));
      Asked.ExpectedFilePadding = Page;
      ASSERT_TRUE(writeAndVerify(*In, Asked));
    }
  }
}

TEST(MachOWriter, ExceptionTablePaddingRespectsSectionAlignment) {
  auto In = inputWithVMGap(Page);
  ASSERT_TRUE(In);
  const uint64_t VA = In->segments().back().Cmd.vmaddr;
  Request R;
  R.MatchImageOffset = true;
  R.Segments.push_back(codeWithExceptionTable(VA));
  R.Segments.back().VMSize = 2 * Page;
  // __data is 32 KiB aligned in memory and in the compact file. An extra
  // 16 KiB before __BOLT would misalign its file offset.
  const uint64_t DataVA = VA + 2 * Page;
  R.Segments.push_back({"__BOLT_DATA",
                        DataVA,
                        std::string(Page + 4, 'd'),
                        2 * Page,
                        ReadWrite,
                        {{"__data", DataVA + Page, 4, 15, MachO::S_REGULAR}}});
  auto Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  const auto *Data = Out->Image->findSection("__BOLT_DATA", "__data");
  ASSERT_TRUE(Data);
  EXPECT_EQ(Data->offset % (2 * Page), 0u);
}

TEST(MachOWriter, ExceptionTablePaddingCannotOverflowLinkEdit) {
  auto In = inputWithVMGap(Page);
  ASSERT_TRUE(In);
  const uint64_t VA = In->segments().back().Cmd.vmaddr;
  Request R;
  R.Segments.push_back(codeWithExceptionTable(VA));
  // At first without the request for the offset of the image. Measure the
  // complete compact LINKEDIT, including any new commands and the exact
  // signature.
  MachOWriter::Segment Data;
  Data.Name = "__BOLT_DATA";
  Data.Address = VA + Page;
  Data.VMSize = Page;
  Data.Prot = ReadWrite;
  R.Segments.push_back(Data);
  R.Symbols = {{"_probe", VA}};
  auto Probe = writeAndVerify(*In, R);
  ASSERT_TRUE(Probe);
  uint64_t LEBytes = Probe->Image->segments().back().Cmd.filesize;
  ASSERT_LT(LEBytes, Page);
  R.Symbols[0].Name.append(Page - LEBytes, 'x');
  auto ProbeWithLongName = write(*In, R);
  ASSERT_THAT_EXPECTED(ProbeWithLongName, Succeeded());
  LEBytes = ProbeWithLongName->Image->segments().back().Cmd.filesize;
  ASSERT_GE(LEBytes, Page);
  // Account for the code hashes that the larger string table itself added.
  R.Symbols[0].Name.resize(R.Symbols[0].Name.size() - (LEBytes - Page + 32));
  auto Compact = writeAndVerify(*In, R);
  ASSERT_TRUE(Compact);
  LEBytes = Compact->Image->segments().back().Cmd.filesize;
  ASSERT_LE(LEBytes, Page);
  ASSERT_GT(LEBytes + 128, Page);

  // Leave just one VM page for __LINKEDIT. Four extra 4K code-slot hashes
  // would require a second page and overflow the end of the address space.
  // This only needs a large *virtual* data tail, not a 4 GiB test file.
  const uint64_t LastPageEnd = alignDown(UINT64_MAX, Page);
  R.Segments.back().VMSize = LastPageEnd - Page - Data.Address;
  R.MatchImageOffset = true;
  auto Fallback = writeAndVerify(*In, R);
  ASSERT_TRUE(Fallback);
  EXPECT_EQ(Fallback->Image->segments().back().Cmd.filesize, LEBytes);
  EXPECT_EQ(Fallback->Image->segments().back().addressEnd(), LastPageEnd);
  const auto *Tail = Fallback->Image->findSection("__BOLT", "__gcc_except_tab");
  ASSERT_TRUE(Tail);
  EXPECT_EQ(Tail->offset + Page, Tail->addr - In->imageBase());
}

// What a caller must not request.
TEST(MachOWriter, BadRequests) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  const uint64_t Base = In->segments().back().Cmd.vmaddr;
  const uint64_t Text = In->findSection("__TEXT", "__text")->addr;
  auto With = [&](function_ref<void(Request &)> Change) {
    Request R;
    R.Segments.push_back(codeSegment(Base));
    Change(R);
    return writeFailure(*In, R);
  };
  // A symbol that is in no new section.
  EXPECT_THAT(With([&](Request &R) { R.Symbols = {{"_old", Text}}; }),
              HasSubstr("symbol _old is not in a new section"));
  EXPECT_THAT(With([&](Request &R) { R.Symbols = {{"_gap", Base + 0x1000}}; }),
              HasSubstr("symbol _gap is not in a new section"));
  // A patch that is not in the contents of an original segment.
  const char *NotInContents = "patch outside original file-backed segments";
  EXPECT_THAT(
      With([&](Request &R) { R.Patches.push_back({Base, {1, 2, 3, 4}}); }),
      HasSubstr(NotInContents));
  EXPECT_THAT(
      With([&](Request &R) {
        R.Patches.push_back(
            {In->findSegment("__TEXT")->addressEnd() - 2, {1, 2, 3, 4}});
      }),
      HasSubstr(NotInContents));
  // A segment that is not where the layout puts it, is smaller than its
  // contents, has a name that does not fit or is writable and executable.
  // The first three requests get the same message.
  const char *BadExtent =
      "invalid address, size or protections for new segment __BOLT";
  EXPECT_THAT(With([&](Request &R) { R.Segments[0].Address += 0x4000; }),
              HasSubstr(BadExtent));
  EXPECT_THAT(With([&](Request &R) { R.Segments[0].Address += 8; }),
              HasSubstr(BadExtent));
  EXPECT_THAT(With([&](Request &R) { R.Segments[0].VMSize = 16; }),
              HasSubstr(BadExtent));
  EXPECT_THAT(
      With([&](Request &R) { R.Segments[0].Name = "__SEVENTEEN_CHARS"; }),
      HasSubstr("invalid new segment name"));
  EXPECT_THAT(
      With([&](Request &R) {
        R.Segments[0].Sections[0].Name = "__seventeen_chars";
      }),
      HasSubstr("invalid new section name, bounds or alignment in __BOLT"));
  EXPECT_THAT(With([&](Request &R) {
                R.Segments[0].Prot = ReadExecute | MachO::VM_PROT_WRITE;
              }),
              HasSubstr("unsupported new segment protections (expected R, RW, "
                        "or RX): __BOLT"));
}

// A patch may not change what dyld writes when it loads the image, nor the
// bytes that LC_DATA_IN_CODE names as data.
TEST(MachOWriter, PatchOverFixupOrDataInCode) {
  ImageSpec Spec;
  Spec.DataInCode = ImageSpec::OneDataInCodeEntry;
  ImageLayout Layout;
  std::unique_ptr<TestImage> In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  const char *Rejected = "patch overlaps fixup or reserved data";
  auto Patch = [](uint64_t Address, size_t Size) {
    Request R;
    R.Patches.push_back({Address, std::vector<uint8_t>(Size, 0xee)});
    return R;
  };
  // __DATA has eight pointers. dyld binds or rebases six of them; the
  // fourth and the seventh hold numbers, which it leaves as they are.
  const uint64_t Data = Layout.DataAddress;
  EXPECT_THAT(writeFailure(*In, Patch(Data, 8)), HasSubstr(Rejected));
  // The last byte of the sixth pointer.
  EXPECT_THAT(writeFailure(*In, Patch(Data + 47, 1)), HasSubstr(Rejected));
  // The fourth pointer can be replaced, but not together with a byte of
  // the pointer before it or after it.
  EXPECT_TRUE(writeAndVerify(*In, Patch(Data + 24, 8)));
  EXPECT_THAT(writeFailure(*In, Patch(Data + 23, 9)), HasSubstr(Rejected));
  EXPECT_THAT(writeFailure(*In, Patch(Data + 24, 9)), HasSubstr(Rejected));

  // Four bytes of the third function are data: their last byte, and the
  // first one together with the instruction before them.
  const uint64_t DataInCode = Layout.Functions[2] + 8;
  EXPECT_THAT(writeFailure(*In, Patch(DataInCode + 3, 1)), HasSubstr(Rejected));
  EXPECT_THAT(writeFailure(*In, Patch(DataInCode - 4, 5)), HasSubstr(Rejected));
  // The instructions before them and after them can be replaced.
  Request Around = Patch(DataInCode - 4, 4);
  Around.Patches.push_back({DataInCode + 4, {1, 2, 3, 4}});
  EXPECT_TRUE(writeAndVerify(*In, Around));
}

// A byte can be replaced once.
TEST(MachOWriter, OverlappingPatches) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  const uint64_t Text = In->findSection("__TEXT", "__text")->addr;
  const char *Rejected = "overlapping byte patches";
  Request R;
  R.Patches = {{Text, {1, 2, 3, 4}}, {Text + 2, {5, 6, 7, 8}}};
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  // The patch at the higher address first, and the same bytes twice.
  R.Patches = {{Text + 2, {5, 6, 7, 8}}, {Text, {1, 2, 3, 4}}};
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  R.Patches = {{Text, {5, 6, 7, 8}}, {Text, {1, 2, 3, 4}}};
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  // Patches that touch are written, in whatever order they are added.
  R.Patches = {{Text + 4, {5, 6, 7, 8}}, {Text, {1, 2, 3, 4}}};
  EXPECT_TRUE(writeAndVerify(*In, R));
}

// The Mach header and the load commands are written by the writer, and so
// are the bytes after them that the load commands of the output take.
TEST(MachOWriter, PatchInHeaderOrLoadCommands) {
  ImageSpec Spec;
  ImageLayout Layout;
  std::unique_ptr<TestImage> In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  const char *Rejected = "patch overlaps Mach-O headers or signing reserve";
  // The first unused byte after the load commands.
  uint64_t Unused = Layout.ImageBase + Layout.EndOfCommands;
  Request R;
  R.Patches.push_back({Layout.ImageBase, {1, 2, 3, 4}});
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  // The last four bytes of the last load command.
  R.Patches[0].Address = Unused - 4;
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  // The command of a new segment with one section takes 152 bytes.
  R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
  R.Patches[0].Address = Unused + 152 - 4;
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  R.Patches[0].Address = Unused + 152;
  EXPECT_TRUE(writeAndVerify(*In, R));

  // An image without a signature gets one: its command takes 16 bytes.
  Spec.Signed = false;
  In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  Unused = Layout.ImageBase + Layout.EndOfCommands;
  R = Request();
  R.Patches.push_back({Unused + 16 - 4, {1, 2, 3, 4}});
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  R.Patches[0].Address = Unused + 16;
  EXPECT_TRUE(writeAndVerify(*In, R));
}

// New segments and sections that the writer cannot describe in the load
// commands of the output.
TEST(MachOWriter, BadNewSegments) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  const Segment &LinkEdit = In->segments().back();
  const uint64_t Base = LinkEdit.Cmd.vmaddr;
  auto With = [&](function_ref<void(Request &)> Change) {
    Request R;
    R.Segments.push_back(codeSegment(Base));
    Change(R);
    return writeFailure(*In, R);
  };
  // The name of a segment of the input, and of another new segment.
  EXPECT_THAT(With([&](Request &R) { R.Segments[0].Name = "__DATA"; }),
              HasSubstr("duplicate new segment name: __DATA"));
  EXPECT_THAT(
      With([&](Request &R) { R.Segments.push_back(codeSegment(Base + Page)); }),
      HasSubstr("duplicate new segment name: __BOLT"));
  // A segment that ends where the addresses end, and one that leaves no
  // page for __LINKEDIT there.
  EXPECT_THAT(With([&](Request &R) { R.Segments[0].VMSize = 0 - Base; }),
              HasSubstr("new segment VM address overflow"));
  EXPECT_THAT(With([&](Request &R) { R.Segments[0].VMSize = 0 - Base - Page; }),
              HasSubstr("__LINKEDIT VM address overflow"));

  // A section of stubs, which needs entries in the indirect symbol table,
  // and one whose flags say that it has relocations.
  EXPECT_THAT(With([&](Request &R) {
                R.Segments[0].Sections[0].Flags = MachO::S_SYMBOL_STUBS;
              }),
              HasSubstr("unsupported new section type in __text"));
  EXPECT_THAT(With([&](Request &R) {
                R.Segments[0].Sections[0].Flags |= MachO::S_ATTR_LOC_RELOC;
              }),
              HasSubstr("unsupported relocations on new section __text"));
  // A section with 8 bytes more than the segment has contents.
  EXPECT_THAT(With([&](Request &R) {
                R.Segments[0].VMSize = Page;
                R.Segments[0].Sections[0].Size += 8;
              }),
              HasSubstr("new section exceeds segment contents: __text"));
  // Zero-fill at an address that has contents.
  EXPECT_THAT(With([&](Request &R) {
                R.Segments[0].Sections[0].Flags = MachO::S_ZEROFILL;
              }),
              HasSubstr("zerofill section overlaps new segment contents"));
  // A section that is aligned to two pages in memory cannot be aligned in
  // the file as well: the first new segment has a page of memory without
  // contents, so the second one is a page further from __LINKEDIT of the
  // input in memory than in the file. In the input, __LINKEDIT is as far
  // from a multiple of two pages in the file as in memory.
  ASSERT_EQ((Base - LinkEdit.Cmd.fileoff) % (2 * Page), 0u);
  EXPECT_THAT(With([&](Request &R) {
                R.Segments[0].VMSize = 2 * Page;
                MachOWriter::Segment Second =
                    codeSegment(Base + 2 * Page, 2 * Page, 1, "__BOLT2");
                MachOWriter::Section &Aligned = Second.Sections[0];
                Aligned.Align = Log2_64(2 * Page);
                Aligned.Address = alignTo(Second.Address, 2 * Page);
                Aligned.Size = Page;
                R.Segments.push_back(Second);
              }),
              HasSubstr("misaligned new section file offset"));
}

// The name of a symbol is a string of the string table.
TEST(MachOWriter, SymbolWithBadName) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  const uint64_t Base = In->segments().back().Cmd.vmaddr;
  const char *Rejected = "invalid symbol name or string table overflow";
  Request R;
  R.Segments.push_back(codeSegment(Base));
  // No name, and a name with a terminator in it.
  R.Symbols = {{"", Base}};
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
  R.Symbols = {{std::string("_a\0b", 4), Base}};
  EXPECT_THAT(writeFailure(*In, R), HasSubstr(Rejected));
}

// A function starts in code that the file has, after the Mach header.
TEST(MachOWriter, FunctionStartOutsideOfCode) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  const uint64_t Base = In->segments().back().Cmd.vmaddr;
  const char *Rejected =
      "new LC_FUNCTION_STARTS address is not in executable file contents";
  // A new segment of code: 256 bytes and memory without contents up to the
  // end of its page.
  auto With = [&](uint64_t Address) {
    Request R;
    R.Segments.push_back(codeSegment(Base));
    R.Segments[0].VMSize = Page;
    R.FunctionStarts = {Address};
    return writeFailure(*In, R);
  };
  // In the data of the input, and in the memory of the new segment that
  // has no contents.
  EXPECT_THAT(With(In->findSection("__DATA", "__data")->addr),
              HasSubstr(Rejected));
  EXPECT_THAT(With(Base + 256), HasSubstr(Rejected));
  // The address of the Mach header: the table counts from it, and a
  // distance of 0 ends the table.
  EXPECT_THAT(With(In->imageBase()), HasSubstr(Rejected));
}

// write() writes the whole file: nothing may be in the stream already.
TEST(MachOWriter, StreamNotAtItsStart) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  Expected<std::unique_ptr<MachOWriter>> Writer =
      MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  SmallString<0> Bytes;
  raw_svector_ostream OS(Bytes);
  OS << 'x';
  EXPECT_THAT_ERROR((*Writer)->write(OS),
                    FailedWithMessage(HasSubstr(
                        "output stream is not positioned at the beginning")));
  EXPECT_EQ(Bytes.str(), "x");
}

// The offsets of a Mach-O file have 32 bits: no plan for a table of 4 GiB.
TEST(MachOWriter, PlanOfMoreThan4GiB) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  Expected<std::unique_ptr<MachOWriter>> Writer =
      MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  MachOWriter::LayoutRequest Wanted;
  Wanted.UnwindSize = uint64_t(1) << 32;
  EXPECT_THAT_EXPECTED(
      (*Writer)->planLayout(Wanted),
      FailedWithMessage(HasSubstr("requested layout exceeds the Mach-O "
                                  "writer's 32-bit file limit")));
}

// The signature that the writer adds to an image without one needs an
// identifier: the name of the output, the install name of a dylib or the
// name of the input. An executable in a buffer without a name has none.
TEST(MachOWriter, SignatureWithoutIdentifier) {
  ImageSpec Spec;
  Spec.Signed = false;
  Expected<std::unique_ptr<TestImage>> In =
      TestImage::create(buildImage(Spec), "");
  ASSERT_THAT_EXPECTED(In, Succeeded());
  Request R;
  EXPECT_THAT(writeFailure(**In, R),
              HasSubstr("missing signing identifier; set an output name"));
  R.OutputName = "named";
  EXPECT_TRUE(writeAndVerify(**In, R));
}

//===----------------------------------------------------------------------===//
// Load command space
//===----------------------------------------------------------------------===//

// The real case: Apple's ld leaves 40 bytes. A segment without sections fits
// once LC_SOURCE_VERSION and the empty LC_DATA_IN_CODE are gone; the tool of
// LC_BUILD_VERSION is not needed and stays. A section does not fit.
TEST(MachOWriter, AppleLdHeaderSpace) {
  std::unique_ptr<TestImage> In = loadFixture("apple-ld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  const uint64_t Base = In->segments().back().Cmd.vmaddr;
  Request R;
  R.Segments.push_back(codeSegment(Base, 256, 0));
  std::optional<Output> Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_THAT(Out->Made.Removed,
              ElementsAre(MachO::LC_SOURCE_VERSION, MachO::LC_DATA_IN_CODE));
  EXPECT_FALSE(Out->Made.BuildToolsRemoved);
  EXPECT_TRUE(hasNote(*Out, "LC_SOURCE_VERSION"));
  EXPECT_TRUE(hasNote(*Out, "LC_DATA_IN_CODE"));
  EXPECT_FALSE(hasNote(*Out, "LC_BUILD_VERSION"));
  EXPECT_EQ(Out->Image->endOfCommands(), Out->Image->firstSectionOffset());

  R.Segments[0] = codeSegment(Base, 256, 1);
  const std::string Message = writeFailure(*In, R);
  EXPECT_THAT(Message, HasSubstr("-Wl,-headerpad,0x"));
  EXPECT_TRUE(mentionsNumber(Message, 152 - 80)) << Message;
  // A relink with this pad has to make the same request succeed.
  EXPECT_GE(headerPadIn(Message).value_or(0), 152u - 40) << Message;
}

// Commands go in a fixed order and only as far as the request needs:
// LC_SOURCE_VERSION, an empty LC_DATA_IN_CODE, LC_DYLIB_CODE_SIGN_DRS and,
// last, the tool entries of LC_BUILD_VERSION.
TEST(MachOWriter, RemovalOrder) {
  ImageSpec Spec;
  Spec.HasSourceVersion = true;
  Spec.DataInCode = ImageSpec::EmptyDataInCode;
  Spec.HasCodeSignDRs = true;
  const char *const Names[] = {"LC_SOURCE_VERSION", "LC_DATA_IN_CODE",
                               "LC_DYLIB_CODE_SIGN_DRS"};
  const uint32_t Commands[] = {MachO::LC_SOURCE_VERSION, MachO::LC_DATA_IN_CODE,
                               MachO::LC_DYLIB_CODE_SIGN_DRS};
  // The request needs 152 bytes: a segment with one section.
  for (unsigned NumRemoved = 0; NumRemoved <= 4; ++NumRemoved) {
    Spec.HeaderPad = 152 - (NumRemoved == 4 ? 56 : 16 * NumRemoved);
    SCOPED_TRACE("pad " + Twine(Spec.HeaderPad));
    ImageLayout Layout;
    std::unique_ptr<TestImage> In = build(Spec, &Layout);
    ASSERT_TRUE(In);
    EXPECT_EQ(loadCommandSpace(*In), Spec.HeaderPad + 56);
    Request R;
    R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
    std::optional<Output> Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    EXPECT_EQ(
        Out->Made.Removed,
        std::vector<uint32_t>(Commands, Commands + std::min(NumRemoved, 3u)));
    for (unsigned I = 0; I != 3; ++I)
      EXPECT_EQ(hasNote(*Out, Names[I]), I < NumRemoved) << Names[I];
    EXPECT_EQ(Out->Made.BuildToolsRemoved, NumRemoved == 4);
    EXPECT_EQ(hasNote(*Out, "LC_BUILD_VERSION"), NumRemoved == 4);
  }

  // 8 bytes short of everything.
  Spec.HeaderPad = 88;
  ImageLayout Layout;
  std::unique_ptr<TestImage> In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  Request R;
  R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
  const std::string Message = writeFailure(*In, R);
  EXPECT_TRUE(mentionsNumber(Message, 8)) << Message;
  EXPECT_GE(headerPadIn(Message).value_or(0), 152u - 56) << Message;
}

// Keep split info if other optional commands suffice. LC_DATA_IN_CODE with
// entries is never a candidate.
TEST(MachOWriter, SplitInfoAndDataInCode) {
  ImageSpec Spec;
  Spec.FileType = MachO::MH_DYLIB;
  Spec.HasSourceVersion = true;
  Spec.HasSplitInfo = true;
  Spec.DataInCode = ImageSpec::OneDataInCodeEntry;
  Spec.HeaderPad = 136;
  ImageLayout Layout;
  std::unique_ptr<TestImage> In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  EXPECT_EQ(loadCommandSpace(*In), 136u + 16 + 16 + 8);

  std::optional<Output> Out = writeAndVerify(*In);
  ASSERT_TRUE(Out);
  EXPECT_THAT(Out->Made.Removed, IsEmpty());
  EXPECT_TRUE(Out->Image->findCommand(MachO::LC_SEGMENT_SPLIT_INFO));

  Request R;
  R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
  Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_THAT(Out->Made.Removed, ElementsAre(MachO::LC_SOURCE_VERSION));

  // When the split info is the only command large enough to reclaim,
  // removing it is safe with SG_READ_ONLY (or without __DATA_CONST).
  Spec.HasSourceVersion = false;
  for (auto Flags : {std::optional<uint32_t>(),
                     std::optional<uint32_t>(MachO::SG_READ_ONLY)}) {
    Spec.DataConstFlags = Flags;
    In = build(Spec, &Layout);
    ASSERT_TRUE(In);
    Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    EXPECT_THAT(Out->Made.Removed, ElementsAre(MachO::LC_SEGMENT_SPLIT_INFO));
    EXPECT_FALSE(Out->Made.BuildToolsRemoved);
    EXPECT_TRUE(hasNote(*Out, "removed LC_SEGMENT_SPLIT_INFO"));
  }

  // Removing the data in code entries would make room; it is not an option.
  Spec.HeaderPad = 120;
  In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  R.Segments[0] = codeSegment(Layout.LinkEditAddress);
  EXPECT_TRUE(mentionsNumber(writeFailure(*In, R), 8));
}

TEST(MachOWriter, SplitInfoSharesHeaderWithUnwind) {
  ImageSpec Spec;
  Spec.HasSplitInfo = true;
  Spec.NumBuildTools = 0;
  Spec.TextSlack = 0;
  const uint64_t Cmd = MachOWriter::getSegmentCommandSize(1);
  const uint64_t Size = Spec.UnwindInfoSize + 16;
  Spec.HeaderPad = Cmd + Size - sizeof(MachO::linkedit_data_command);
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  auto W = MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(W, Succeeded());
  EXPECT_EQ(plan(**W, {Cmd}).UnwindCapacity, Size);
  Request R;
  R.Segments.push_back(codeSegment(L.LinkEditAddress));
  R.UnwindInfo = pattern(Size, 0x90);
  auto Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_THAT(Out->Made.Removed, ElementsAre(MachO::LC_SEGMENT_SPLIT_INFO));

  // With a smaller table the same commands and split info all fit.
  R.UnwindInfo->resize(Size - sizeof(MachO::linkedit_data_command));
  Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_TRUE(Out->Image->findCommand(MachO::LC_SEGMENT_SPLIT_INFO));

  // The same space can be needed by a patch rather than the table.
  R.UnwindInfo.reset();
  R.Patches.push_back({L.ImageBase + L.EndOfCommands + Cmd - 8, {1}});
  Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_THAT(Out->Made.Removed, ElementsAre(MachO::LC_SEGMENT_SPLIT_INFO));

  // The commands themselves fit after dropping split info OR the tool list,
  // but neither leaves enough space for the patch. The plan that drops both
  // must remain available to the writer.
  Spec.NumBuildTools = 3;
  Spec.HeaderPad = Cmd - 16;
  In = build(Spec, &L);
  ASSERT_TRUE(In);
  R.Segments[0] = codeSegment(L.LinkEditAddress);
  R.Patches[0].Address = L.ImageBase + L.EndOfCommands + Cmd - 32;
  auto Both = createWriter(*In, R);
  ASSERT_THAT_EXPECTED(Both, Succeeded());
  EXPECT_TRUE(plan(**Both, {Cmd}).Fits);
  Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_THAT(Out->Made.Removed, ElementsAre(MachO::LC_SEGMENT_SPLIT_INFO));
  EXPECT_TRUE(Out->Made.BuildToolsRemoved);
}

TEST(MachOWriter, SplitInfoRequiredForDataConst) {
  ImageSpec Spec;
  Spec.FileType = MachO::MH_DYLIB;
  Spec.HasSplitInfo = true;
  Spec.DataConstFlags = 0;
  Spec.HasSourceVersion = true;
  Spec.NumBuildTools = 0;
  const uint64_t Cmd = MachOWriter::getSegmentCommandSize(1);
  const uint64_t Optional = sizeof(MachO::source_version_command);
  Spec.HeaderPad = Cmd - Optional - 8;
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  auto W = MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(W, Succeeded());
  auto P = plan(**W, {Cmd});
  EXPECT_FALSE(P.Fits);
  EXPECT_EQ(P.LoadCommandSpace, Cmd - 8);
  Request R;
  R.Segments.push_back(codeSegment(L.LinkEditAddress));
  std::string Message = writeFailure(*In, R);
  ASSERT_EQ(headerPadIn(Message), P.RequiredHeaderPad);
  EXPECT_GE(P.RequiredHeaderPad, Cmd);

  // Drop the optional LC_SOURCE_VERSION at the exact fit. On a fresh link
  // with the advised total padding, neither command needs to be dropped.
  for (uint64_t Pad : {Cmd - Optional, P.RequiredHeaderPad}) {
    SCOPED_TRACE(Pad);
    Spec.HeaderPad = Pad;
    In = build(Spec, &L);
    ASSERT_TRUE(In);
    R.Segments[0] = codeSegment(L.LinkEditAddress);
    auto Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    EXPECT_EQ(bool(Out->Image->findCommand(MachO::LC_SOURCE_VERSION)),
              Pad == P.RequiredHeaderPad);
    auto Old = In->linkEditData(MachO::LC_SEGMENT_SPLIT_INFO);
    auto New = Out->Image->linkEditData(MachO::LC_SEGMENT_SPLIT_INFO);
    ASSERT_TRUE(Old && New);
    EXPECT_GT(New->dataoff, Old->dataoff);
    EXPECT_GT(Old->datasize, 0u);
    EXPECT_EQ(Out->Image->linkEditBytes(MachO::LC_SEGMENT_SPLIT_INFO),
              In->linkEditBytes(MachO::LC_SEGMENT_SPLIT_INFO));
    EXPECT_TRUE(hasNote(*Out, "not for the dyld shared cache"));
  }
}

// An arm64 macOS image has to be signed: the writer adds the signature and
// its load command. Other unsigned images stay unsigned and keep 16 bytes
// for the load command that codesign adds.
TEST(MachOWriter, UnsignedInput) {
  for (bool IsMacOS : {true, false}) {
    SCOPED_TRACE(IsMacOS ? "macOS" : "iOS");
    ImageSpec Spec;
    Spec.Platform = IsMacOS ? MachO::PLATFORM_MACOS : MachO::PLATFORM_IOS;
    Spec.Signed = false;
    Spec.NumBuildTools = 0;
    Spec.HeaderPad = 152 + 16;
    ImageLayout Layout;
    std::unique_ptr<TestImage> In = build(Spec, &Layout);
    ASSERT_TRUE(In);
    EXPECT_EQ(loadCommandSpace(*In), 152u);
    Request R;
    R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
    R.OutputName = "/some/where/renamed";
    std::optional<Output> Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    EXPECT_EQ(Out->Made.SignatureAdded, IsMacOS);

    Spec.HeaderPad = 152 + 8;
    In = build(Spec, &Layout);
    ASSERT_TRUE(In);
    R.Segments[0] = codeSegment(Layout.LinkEditAddress);
    EXPECT_TRUE(mentionsNumber(writeFailure(*In, R), 8));
  }

  // Without a name from the caller a dylib is identified by its install
  // name.
  std::unique_ptr<TestImage> Signed = loadFixture("lld-arm64-dylib.yaml");
  ASSERT_TRUE(Signed);
  Expected<std::string> Stripped = stripSignature(*Signed);
  ASSERT_THAT_EXPECTED(Stripped, Succeeded());
  Expected<std::unique_ptr<TestImage>> In = TestImage::create(*Stripped);
  ASSERT_THAT_EXPECTED(In, Succeeded());
  std::optional<Output> Out = writeAndVerify(**In);
  ASSERT_TRUE(Out);
  EXPECT_TRUE(Out->Made.SignatureAdded);
  Expected<CodeSignature> Signature = readCodeSignature(*Out->Image);
  ASSERT_THAT_EXPECTED(Signature, Succeeded());
  EXPECT_EQ(Signature->Identifier, "libfixture.dylib");
}

} // namespace

//===----------------------------------------------------------------------===//
// __TEXT,__unwind_info
//===----------------------------------------------------------------------===//

/// A table of \p Size bytes; only its first word looks like one.
static std::string unwindTable(size_t Size) {
  std::string Table = pattern(Size, 0x90);
  write32le(&Table[0], 1);
  return Table;
}

namespace {

/// The location at which the writer put the table.
enum UnwindTableLocation { InPlace, AfterSections, AfterCommands };

struct UnwindCase {
  const char *Name;
  /// Layout of __TEXT: unused bytes after __unwind_info (0x80 bytes), after
  /// the last section (__eh_frame) and after the load commands.
  uint64_t Gap, Slack, Pad;
  /// Size of the new table and where it has to go.
  uint64_t Size;
  UnwindTableLocation Where;
  /// Add a segment with a section: 152 bytes of load commands.
  bool AddSegment = false;
};

// The three locations, in the order the writer has to try them, each with the
// largest table that fits and, for the first two, one that is 4 bytes larger
// and has to go to the next place.
const UnwindCase UnwindCases[] = {
    {"smaller, in place", 0, 0x400, 0x200, 0x40, InPlace},
    {"same size", 0, 0x400, 0x200, 0x80, InPlace},
    {"extended over the gap", 0x100, 0x400, 0x200, 0x180, InPlace},
    {"gap too small", 0x100, 0x400, 0x200, 0x184, AfterSections},
    {"all of the slack", 0, 0x400, 0x200, 0x400, AfterSections},
    {"slack too small", 0, 0x10, 0x400, 0x84, AfterCommands},
    {"all of the pad", 0, 0x10, 0x400, 0x400, AfterCommands},
    {"pad shared with a segment", 0, 0x10, 0x400, 0x400 - 152, AfterCommands,
     true},
};

// Moving the table changes the order of the sections of __TEXT, so that
// their headers stay sorted by address. verify() checks that every symbol,
// including the ones for the debugger, still names its section, and that
// the CPU subtype in N_OSO is not treated as a section.
TEST(MachOWriter, UnwindInfoPlacement) {
  for (const UnwindCase &Case : UnwindCases) {
    SCOPED_TRACE(Case.Name);
    ImageSpec Spec;
    Spec.HasStabs = true;
    Spec.NumBuildTools = 0;
    Spec.UnwindInfoGap = Case.Gap;
    Spec.TextSlack = Case.Slack;
    Spec.HeaderPad = Case.Pad;
    ImageLayout Layout;
    std::unique_ptr<TestImage> In = build(Spec, &Layout);
    ASSERT_TRUE(In);

    Expected<std::unique_ptr<MachOWriter>> Writer =
        MachOWriter::create(In->object());
    ASSERT_THAT_EXPECTED(Writer, Succeeded());
    const uint64_t Capacities[] = {0x80 + Case.Gap, Case.Slack, Case.Pad};
    EXPECT_EQ(plan(**Writer).UnwindCapacity,
              *std::max_element(std::begin(Capacities), std::end(Capacities)));
    EXPECT_EQ(plan(**Writer, {152}).UnwindCapacity,
              std::max({Capacities[0], Capacities[1], Capacities[2] - 152}));
    EXPECT_EQ(plan(**Writer, {Case.Pad}).UnwindCapacity,
              std::max(Capacities[0], Capacities[1]));

    Request R;
    R.UnwindInfo = unwindTable(Case.Size);
    if (Case.AddSegment)
      R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
    std::optional<Output> Out = writeAndVerify(*In, R);
    ASSERT_TRUE(Out);
    const MachO::section_64 *Table =
        Out->Image->findSection("__TEXT", "__unwind_info");
    ASSERT_TRUE(Table);
    const unsigned Ordinal = Out->Image->sectionOrdinalOf(Table->addr);
    switch (Case.Where) {
    case InPlace:
      EXPECT_EQ(Table->offset, Layout.UnwindInfoOffset);
      EXPECT_EQ(Ordinal, 2u);
      break;
    case AfterSections:
      EXPECT_GE(Table->offset, Layout.TextSectionsEnd);
      EXPECT_EQ(Ordinal, 3u);
      break;
    case AfterCommands:
      EXPECT_LE(Table->offset + Table->size, Layout.TextOffset);
      EXPECT_EQ(Ordinal, 1u);
      break;
    }
  }
}

TEST(MachOWriter, UnwindReferenceAtCodeEnd) {
  ImageSpec Spec;
  Spec.ChainedFixups = false;
  Spec.Signed = false;
  ImageLayout L;
  auto Original = build(Spec, &L);
  ASSERT_TRUE(Original);
  uint64_t VA = L.ImageBase + L.UnwindInfoOffset;
  ASSERT_EQ(VA, L.ImageBase + L.TextOffset + L.TextSize);
  const auto Starts = Original->linkEditData(MachO::LC_FUNCTION_STARTS);
  ASSERT_TRUE(Starts);
  for (StringRef Case : {"end label", "inside", "rebase", "symbol", "patch"}) {
    SCOPED_TRACE(Case.str());
    std::string Bytes = Original->data().str();
    // All cases except 'inside' carry the same end label. A separate reference
    // to the same byte must not disappear merely because the label is present.
    std::string Encoded =
        encodeFunctionStarts({VA + (Case == "inside" ? 4 : 0)}, L.ImageBase);
    ASSERT_LE(Encoded.size(), Starts->datasize);
    Encoded.resize(Starts->datasize, 0);
    Bytes.replace(Starts->dataoff, Starts->datasize, Encoded);
    if (Case == "rebase")
      write64le(Bytes.data() + L.DataOffset + 8, VA);
    if (Case == "symbol") {
      auto Table = Original->object().getSymtabLoadCommand();
      char *N = Bytes.data() + Table.symoff; // First local symbol.
      N[offsetof(MachO::nlist_64, n_sect)] = Original->sectionOrdinalOf(VA);
      write64le(N + offsetof(MachO::nlist_64, n_value), VA);
    }
    auto In = TestImage::create(Bytes);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    Request R;
    R.UnwindInfo = unwindTable(Spec.UnwindInfoSize);
    if (Case == "patch")
      R.Patches.push_back({VA, {0}});
    if (Case == "end label")
      EXPECT_TRUE(writeAndVerify(**In, R));
    else
      EXPECT_THAT(writeFailure(**In, R),
                  HasSubstr("referenced or patched original __unwind_info"));
  }
}

TEST(MachOWriter, UnwindReferenceAtDataEnd) {
  ImageSpec Spec;
  Spec.ChainedFixups = Spec.Signed = false;
  ImageLayout L;
  auto Original = build(Spec, &L);
  ASSERT_TRUE(Original);
  const uint64_t VA = L.ImageBase + L.UnwindInfoOffset;
  const auto &Text = *Original->findSegment("__TEXT");
  const size_t First = Original->commands()[Text.CommandIndex].Offset +
                       sizeof(MachO::segment_command_64);
  const auto Symtab = Original->object().getSymtabLoadCommand();

  // Use the __eh_frame record for 16 bytes of __const directly before the
  // table. The fixture has both header and tail space for a relocated table.
  std::string Base = Original->data().str();
  const size_t Const = First + 2 * sizeof(MachO::section_64);
  char ConstName[16] = "__const";
  Base.replace(Const, sizeof(ConstName), ConstName, sizeof(ConstName));
  write64le(&Base[First + offsetof(MachO::section_64, size)], L.TextSize - 16);
  write64le(&Base[Const + offsetof(MachO::section_64, addr)], VA - 16);
  write32le(&Base[Const + offsetof(MachO::section_64, offset)],
            L.UnwindInfoOffset - 16);
  write64le(&Base[Const + offsetof(MachO::section_64, size)], 16);
  for (StringRef Case :
       {"end label", "raw pointer", "no predecessor", "empty predecessor",
        "empty end label", "interior pointer", "table symbol",
        "other section symbol", "patch", "bind site"}) {
    SCOPED_TRACE(Case.str());
    std::string Bytes = Base;
    if (Case == "empty predecessor" || Case == "empty end label") {
      write64le(&Bytes[Const + offsetof(MachO::section_64, addr)], VA);
      write32le(&Bytes[Const + offsetof(MachO::section_64, offset)],
                L.UnwindInfoOffset);
      write64le(&Bytes[Const + offsetof(MachO::section_64, size)], 0);
    } else if (Case == "no predecessor") {
      write64le(&Bytes[Const + offsetof(MachO::section_64, size)], 8);
    }
    const bool EndLabel = Case == "end label" || Case == "empty end label";
    if (!EndLabel)
      write64le(&Bytes[L.DataOffset + 8], VA + (Case == "interior pointer"));
    if (EndLabel || Case == "table symbol" || Case == "other section symbol") {
      unsigned Owner = Text.FirstOrdinal;
      if (EndLabel)
        Owner += 2; // __const
      else if (Case == "table symbol")
        ++Owner; // __unwind_info
      Bytes[Symtab.symoff + offsetof(MachO::nlist_64, n_sect)] = Owner;
      write64le(&Bytes[Symtab.symoff + offsetof(MachO::nlist_64, n_value)], VA);
    }
    if (Case == "bind site") {
      // Bind one pointer straddling the table's first byte.
      StringRef Bind = toStringRef(Original->object().getDyldInfoBindOpcodes());
      std::string Program("\x11\x40x\0\x51\x71", 6);
      raw_string_ostream OS(Program);
      encodeULEB128(L.UnwindInfoOffset - 4, OS);
      OS << char(MachO::BIND_OPCODE_DO_BIND);
      ASSERT_LT(Program.size(), Bind.size());
      Program.resize(Bind.size(), '\0');
      Bytes.replace(Bind.data() - Original->data().data(), Bind.size(),
                    Program);
    }
    auto In = TestImage::create(Bytes);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    Request R;
    R.UnwindInfo = unwindTable(Spec.UnwindInfoSize);
    if (Case == "patch")
      R.Patches.push_back({VA, {0}});
    if (Case != "raw pointer" && Case != "end label") {
      EXPECT_THAT(writeFailure(**In, R),
                  HasSubstr("referenced or patched original __unwind_info"));
      continue;
    }
    auto W = MachOWriter::create((*In)->object());
    ASSERT_THAT_EXPECTED(W, Succeeded());
    // The plan says that room after the load commands cannot hold a larger
    // table.
    EXPECT_EQ(plan(**W).KeepsUnwindAddress, Case == "raw pointer");
    if (Case == "raw pointer") {
      // The same address must still denote a live table. A bigger table may
      // not use the header, even when paired with a branch island request.
      EXPECT_EQ(plan(**W).UnwindCapacity, Spec.UnwindInfoSize);
      EXPECT_FALSE(plan(**W, {0, Spec.UnwindInfoSize + 4}).Fits);
      EXPECT_FALSE(plan(**W, {0, Spec.UnwindInfoSize + 4, 16}).Fits);
      Request TooBig;
      TooBig.UnwindInfo = unwindTable(Spec.UnwindInfoSize + 4);
      EXPECT_THAT(writeFailure(**In, TooBig),
                  HasSubstr("must fit at its original address"));
    } else {
      // A typed one-past label alone allows the table to move.
      R.UnwindInfo = unwindTable(Spec.UnwindInfoSize + 4);
    }
    auto Out = writeAndVerify(**In, R);
    ASSERT_TRUE(Out);
    EXPECT_EQ(Out->Image->findSection("__TEXT", "__unwind_info")->addr == VA,
              Case == "raw pointer");
  }
}

TEST(MachOWriter, UnwindInfoDoesNotFit) {
  ImageSpec Spec;
  Spec.NumBuildTools = 0;
  ImageLayout Layout;
  std::unique_ptr<TestImage> In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  Request R;
  R.UnwindInfo = unwindTable(0x404);
  // The message names the pad that a relink needs: the size of the table
  // and up to 3 bytes to align it, rounded up to a multiple of 16.
  const char *DoesNotFit =
      "__TEXT,__unwind_info does not fit in unreferenced __TEXT padding";
  std::string Message = writeFailure(*In, R);
  EXPECT_THAT(Message, HasSubstr(DoesNotFit));
  EXPECT_EQ(headerPadIn(Message).value_or(0), 0x410u) << Message;
  // Load commands come first: with a segment the pad is not free anymore.
  Spec.TextSlack = 0x10;
  Spec.HeaderPad = 0x400;
  In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  R.UnwindInfo = unwindTable(0x400 - 152 + 4);
  R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
  // The pad includes the 152 bytes of the new load command.
  Message = writeFailure(*In, R);
  EXPECT_THAT(Message, HasSubstr(DoesNotFit));
  EXPECT_EQ(headerPadIn(Message).value_or(0), 0x410u) << Message;

  // There is no section header to give to a new table.
  Spec.UnwindInfoSize = 0;
  In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  R = Request();
  R.UnwindInfo = unwindTable(0x40);
  EXPECT_THAT(writeFailure(*In, R),
              HasSubstr("missing __TEXT,__unwind_info section"));
}

// The same with what the linkers produce: Apple's ld puts __unwind_info
// last, so the table can grow in place to the end of __TEXT; ld64.lld puts
// __eh_frame after it.
TEST(MachOWriter, UnwindInfoOfLinkedImages) {
  std::unique_ptr<TestImage> In = loadFixture("apple-ld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  const MachO::section_64 *Old = In->findSection("__TEXT", "__unwind_info");
  const uint64_t Room = In->findSegment("__TEXT")->fileEnd() - Old->offset;
  Expected<std::unique_ptr<MachOWriter>> Writer =
      MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  EXPECT_EQ(plan(**Writer).UnwindCapacity, Room);
  Request R;
  R.UnwindInfo = unwindTable(Room);
  std::optional<Output> Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_EQ(Out->Image->findSection("__TEXT", "__unwind_info")->addr,
            Old->addr);
  R.UnwindInfo = unwindTable(Room + 4);
  // The pad of the message: the table and the 3 bytes that can align it.
  const std::string Message = writeFailure(*In, R);
  EXPECT_THAT(Message, HasSubstr("__TEXT,__unwind_info does not fit in "
                                 "unreferenced __TEXT padding"));
  EXPECT_EQ(headerPadIn(Message).value_or(0), alignTo(Room + 4 + 3, 16))
      << Message;

  In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  Old = In->findSection("__TEXT", "__unwind_info");
  const MachO::section_64 *Frames = In->findSection("__TEXT", "__eh_frame");
  R.UnwindInfo = unwindTable(Frames->offset - Old->offset);
  Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_EQ(Out->Image->findSection("__TEXT", "__unwind_info")->addr,
            Old->addr);
  R.UnwindInfo = unwindTable(Frames->offset - Old->offset + 4);
  Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_GE(Out->Image->findSection("__TEXT", "__unwind_info")->offset,
            Frames->offset + Frames->size);
}

//===----------------------------------------------------------------------===//
// Executable header padding
//===----------------------------------------------------------------------===//

TEST(MachOWriter, HeaderPaddingLoadCommandsAndSigning) {
  for (bool IsMacOS : {true, false}) {
    ImageSpec Spec;
    Spec.Platform = IsMacOS ? MachO::PLATFORM_MACOS : MachO::PLATFORM_IOS;
    Spec.HasStabs = true;
    Spec.Signed = false;
    Spec.HasFunctionStarts = false;
    Spec.NumBuildTools = 0;
    ImageLayout L;
    auto In = build(Spec, &L);
    ASSERT_TRUE(In);
    auto Writer = MachOWriter::create(In->object());
    ASSERT_THAT_EXPECTED(Writer, Succeeded());
    MachOWriter &W = **Writer;
    const uint64_t Cmd = MachOWriter::getSegmentCommandSize(1);
    const uint64_t Size = 64, BankSize = 16;
    MachOWriter::LayoutRequest R;
    R.SegmentCommandBytes = Cmd;
    R.UnwindSize = Size;
    R.IslandBytes = BankSize;
    R.AddSymbols = true;
    auto P = plan(W, R);
    ASSERT_TRUE(P.Fits);
    W.addSymbol("_new", L.LinkEditAddress);
    W.addFunctionStart(L.LinkEditAddress);
    W.addSegment(codeSegment(L.LinkEditAddress));
    EXPECT_EQ(plan(W, R).Islands.Size, P.Islands.Size);
    const uint64_t Reserved = L.EndOfCommands + Cmd +
                              sizeof(MachO::section_64) +
                              sizeof(MachO::linkedit_data_command);
    EXPECT_EQ(P.Islands.Address, L.ImageBase + Reserved);
    EXPECT_EQ(P.Islands.Address + P.Islands.Size, L.ImageBase + L.TextOffset);
    uint64_t Bank = L.TextOffset - BankSize;
    W.setHeaderPaddingBytes(L.ImageBase + Bank, pattern(BankSize, 0x52));
    W.setUnwindInfo(unwindTable(Size));
    auto Out = writeImage(W);
    ASSERT_THAT_EXPECTED(Out, Succeeded());
    EXPECT_FALSE((*Out)->findCommand(MachO::LC_FUNCTION_STARTS));
    EXPECT_EQ((*Out)->endOfCommands(),
              Reserved - (IsMacOS ? 0 : sizeof(MachO::linkedit_data_command)));
    const auto *Section = (*Out)->findSection("__TEXT", "__bolt_islands");
    ASSERT_TRUE(Section);
    EXPECT_EQ(Section->addr, L.ImageBase + Bank);
    EXPECT_EQ(Section->offset, Bank);
    EXPECT_EQ(Section->size, BankSize);
    EXPECT_EQ(Section->flags, CodeFlags | MachO::S_REGULAR);
    EXPECT_EQ((*Out)->firstSectionOffset(), Bank);
    EXPECT_TRUE(isZero((*Out)->data().slice((*Out)->endOfCommands(), Bank)));
    EXPECT_EQ((*Out)->data().substr(L.UnwindInfoOffset, Size),
              unwindTable(Size));
    EXPECT_EQ((*Out)->data().substr(Bank, BankSize), pattern(BankSize, 0x52));
    // An island inserted as section 1 shifts __TEXT, __DATA, STABS, and
    // the ordinal of the symbol in the newly appended code segment.
    std::vector<unsigned> Map(In->numSections() + 1);
    for (unsigned I = 1; I <= In->numSections(); ++I)
      Map[I] = I + 1;
    Request Symbols;
    Symbols.Symbols = {{"_new", L.LinkEditAddress}};
    checkSymbols(*In, Symbols, **Out, Map);
    checkSignature(*In, Request(), **Out);
    auto Second = writeImage(W);
    ASSERT_THAT_EXPECTED(Second, Succeeded());
    EXPECT_EQ((*Second)->data(), (*Out)->data());

    // Model a late install_name_tool append using only the section offsets
    // visible to an editor, not the writer's private layout plan.
    const std::string RPath = makeRPathCommand("@loader_path/after-bolt");
    size_t End = (*Out)->endOfCommands();
    ASSERT_LE(End + RPath.size(), (*Out)->firstSectionOffset());
    std::string Edited = (*Out)->data().str();
    Edited.replace(End, RPath.size(), RPath);
    write32le(Edited.data() + offsetof(MachO::mach_header_64, ncmds),
              (*Out)->header().ncmds + 1);
    write32le(Edited.data() + offsetof(MachO::mach_header_64, sizeofcmds),
              (*Out)->header().sizeofcmds + RPath.size());
    auto After = TestImage::create(Edited);
    ASSERT_THAT_EXPECTED(After, Succeeded());
    EXPECT_TRUE((*After)->findCommand(MachO::LC_RPATH));
    EXPECT_EQ((*After)->data().slice(Bank - Size, L.TextOffset),
              (*Out)->data().slice(Bank - Size, L.TextOffset));

    for (uint64_t Bad :
         {P.Islands.Address - 1, L.ImageBase + Bank + 1, UINT64_MAX}) {
      W.setHeaderPaddingBytes(Bad, pattern(BankSize, 0x52));
      EXPECT_THAT_EXPECTED(serialize(W),
                           FailedWithMessage(HasSubstr("header padding bank")));
    }
    W.setHeaderPaddingBytes(0, {});
    auto Cleared = writeImage(W);
    ASSERT_THAT_EXPECTED(Cleared, Succeeded());
    EXPECT_TRUE(isZero((*Cleared)->data().slice(Reserved, L.TextOffset)));
  }
}

TEST(MachOWriter, HeaderPaddingNoFit) {
  ImageSpec Spec;
  Spec.NumBuildTools = 0;
  Spec.HasSplitInfo = true;
  const uint64_t Cmd = MachOWriter::getSegmentCommandSize(1);
  Spec.HeaderPad = Cmd - sizeof(MachO::linkedit_data_command);
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  auto Writer = MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  MachOWriter &W = **Writer;
  auto P = plan(W, {Cmd});
  EXPECT_TRUE(P.Fits);
  EXPECT_EQ(P.Islands.Size, 0u);
  EXPECT_FALSE(plan(W, {Cmd + 1}).Fits);
  EXPECT_THAT_EXPECTED(W.planLayout({UINT64_MAX}), Failed());
  W.addSegment(codeSegment(L.LinkEditAddress));
  EXPECT_THAT_EXPECTED(writeImage(W), Succeeded());
  W.setHeaderPaddingBytes(L.ImageBase + L.TextOffset - 4, "BANK");
  EXPECT_THAT_EXPECTED(serialize(W),
                       FailedWithMessage(HasSubstr("load commands")));
  W.setUnwindInfo(unwindTable(64));
  auto Both = plan(W, {Cmd, 64, 4});
  EXPECT_FALSE(Both.Fits);
  auto FailedWrite = serialize(W);
  ASSERT_FALSE(FailedWrite);
  EXPECT_EQ(headerPadIn(toString(FailedWrite.takeError())),
            Both.RequiredHeaderPad);
  // Use the actual suggested total for a fresh link and replan the addresses.
  Spec.HeaderPad = Both.RequiredHeaderPad;
  auto Relink = build(Spec, &L);
  ASSERT_TRUE(Relink);
  auto W2 = MachOWriter::create(Relink->object());
  ASSERT_THAT_EXPECTED(W2, Succeeded());
  auto Final = plan(**W2, {Cmd, 64, 4});
  ASSERT_TRUE(Final.Fits);
  (*W2)->addSegment(codeSegment(L.LinkEditAddress));
  (*W2)->setUnwindInfo(unwindTable(64));
  (*W2)->setHeaderPaddingBytes(Final.Islands.Address + Final.Islands.Size - 4,
                               "BANK");
  EXPECT_THAT_EXPECTED(writeImage(**W2), Succeeded());
}

TEST(MachOWriter, HeaderPaddingSharesUnwindPlacement) {
  for (UnwindTableLocation Where : {InPlace, AfterSections, AfterCommands}) {
    SCOPED_TRACE(Where);
    ImageSpec Spec;
    Spec.UnwindInfoGap = 0x80;
    Spec.TextSlack = 0x200;
    ImageLayout L;
    auto In = build(Spec, &L);
    ASSERT_TRUE(In);
    auto Writer = MachOWriter::create(In->object());
    ASSERT_THAT_EXPECTED(Writer, Succeeded());
    MachOWriter &W = **Writer;
    const uint64_t Cmd = MachOWriter::getSegmentCommandSize(1);
    const uint64_t CmdEnd = L.EndOfCommands + Cmd;
    const uint64_t Size = 0x90;
    // A patch in the in-place extension forces relocation. A second one at
    // the tail forces the very same table into the header gap instead.
    if (Where != InPlace)
      W.addPatch(L.ImageBase + L.UnwindInfoOffset + Spec.UnwindInfoSize, {1});
    if (Where == AfterCommands)
      W.addPatch(L.ImageBase + L.TextSectionsEnd, {2});
    auto P = plan(W, {Cmd, Size});
    ASSERT_TRUE(P.Fits);
    EXPECT_EQ(P.Islands.Address, L.ImageBase + CmdEnd +
                                     sizeof(MachO::section_64) +
                                     (Where == AfterCommands ? Size : 0));
    EXPECT_EQ(P.Islands.Address + P.Islands.Size, L.ImageBase + L.TextOffset);
    ASSERT_GE(P.Islands.Size, 8u);
    W.addSegment(codeSegment(L.LinkEditAddress));
    W.setUnwindInfo(unwindTable(Size));
    auto Alone = writeImage(W);
    ASSERT_THAT_EXPECTED(Alone, Succeeded());
    const auto *U = (*Alone)->findSection("__TEXT", "__unwind_info");
    ASSERT_TRUE(U);
    EXPECT_EQ(U->offset, Where == InPlace         ? L.UnwindInfoOffset
                         : Where == AfterSections ? L.TextSectionsEnd
                                                  : L.TextOffset - Size);
    std::string Bytes("BANK\0END", 8);
    W.setHeaderPaddingBytes(P.Islands.Address + P.Islands.Size - Bytes.size(),
                            Bytes);
    auto Out = writeImage(W);
    ASSERT_THAT_EXPECTED(Out, Succeeded());
    U = (*Out)->findSection("__TEXT", "__unwind_info");
    ASSERT_TRUE(U);
    const uint64_t Bank = L.TextOffset - Bytes.size();
    const uint64_t Table = Where == InPlace         ? L.UnwindInfoOffset
                           : Where == AfterSections ? L.TextSectionsEnd
                                                    : Bank - Size;
    EXPECT_EQ(U->offset, Table);
    EXPECT_EQ(U->size, Size);
    // Resolve each original section's ordinal by name in the new image, not
    // by assuming the old order. This also checks the table+bank permutation
    // and the shift of symbols in segments after __TEXT in the same write.
    std::vector<unsigned> Ordinals(In->numSections() + 1);
    for (const auto &S : In->segments())
      for (auto [I, H] : enumerate(S.Sections)) {
        const auto *New = (*Out)->findSection(S.name(), sectionName(H));
        ASSERT_TRUE(New);
        Ordinals[S.FirstOrdinal + I] = (*Out)->sectionOrdinalOf(New->addr);
      }
    checkSymbols(*In, Request(), **Out, Ordinals);
    EXPECT_EQ((*Out)->firstSectionOffset(), std::min(Table, Bank));
    const auto *Islands = (*Out)->findSection("__TEXT", "__bolt_islands");
    ASSERT_TRUE(Islands);
    EXPECT_EQ(Islands->offset, Bank);
    EXPECT_EQ(Islands->size, Bytes.size());
    EXPECT_EQ((*Out)->data().substr(U->offset, U->size), unwindTable(Size));
    EXPECT_EQ((*Out)->data().substr(L.TextOffset - Bytes.size(), Bytes.size()),
              Bytes);
    auto Larger = plan(W, {Cmd, Size + 4, Bytes.size()});
    ASSERT_TRUE(Larger.Fits);
    EXPECT_EQ(Larger.Islands.Address,
              P.Islands.Address + (Where == AfterCommands ? 4 : 0));
    EXPECT_EQ(Larger.Islands.Address + Larger.Islands.Size,
              P.Islands.Address + P.Islands.Size);
    W.setUnwindInfo(unwindTable(Size + 4));
    EXPECT_THAT_EXPECTED(writeImage(W), Succeeded());
    // Fill the header table space exactly, leaving no bytes for the bank.
    // Other placements can still keep this table outside the header.
    const uint64_t Full = L.TextOffset - CmdEnd - sizeof(MachO::section_64);
    W.setUnwindInfo(unwindTable(Full));
    EXPECT_EQ(plan(W, {Cmd, Full, Bytes.size()}).Fits, Where != AfterCommands);
    if (Where == AfterCommands)
      EXPECT_THAT_EXPECTED(serialize(W),
                           FailedWithMessage(HasSubstr("header padding bank")));
    else
      EXPECT_THAT_EXPECTED(writeImage(W), Succeeded());
    W.setHeaderPaddingBytes(0, {});
    EXPECT_THAT_EXPECTED(writeImage(W), Succeeded());
    if (Where == AfterCommands)
      EXPECT_FALSE(plan(W, {Cmd, L.TextOffset - CmdEnd + 1}).Fits);
    W.addPatch(L.ImageBase + L.UnwindInfoOffset, {1});
    EXPECT_THAT_EXPECTED(
        W.planLayout({Cmd, Size}),
        FailedWithMessage(HasSubstr("patched original __unwind_info")));
  }
}

TEST(MachOWriter, HeaderPaddingStopsAtReferencedOrOpaqueBytes) {
  for (bool HasReference : {false, true}) {
    ImageSpec Spec;
    Spec.ChainedFixups = false;
    ImageLayout L;
    std::string Input = buildImage(Spec, &L);
    const uint64_t Limit = L.EndOfCommands + sizeof(MachO::section_64) + 64;
    if (HasReference)
      write64le(Input.data() + L.DataOffset + 8, L.ImageBase + Limit);
    else
      Input[Limit] = 1;
    auto In = TestImage::create(Input);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    auto Writer = MachOWriter::create((*In)->object());
    ASSERT_THAT_EXPECTED(Writer, Succeeded());
    MachOWriter &W = **Writer;
    auto Pad = plan(W, {0, 16}).Islands;
    W.setUnwindInfo(unwindTable(16));
    EXPECT_EQ(Pad.Address,
              L.ImageBase + L.EndOfCommands + sizeof(MachO::section_64));
    EXPECT_EQ(Pad.Size, 64u);
    W.setHeaderPaddingBytes(Pad.Address, pattern(Pad.Size, 0x53));
    auto Out = writeImage(W);
    ASSERT_THAT_EXPECTED(Out, Succeeded());
    EXPECT_EQ((*Out)->data().slice(Limit, L.TextOffset),
              (*In)->data().slice(Limit, L.TextOffset));
    W.setHeaderPaddingBytes(L.ImageBase + Limit + 4, "BANK");
    EXPECT_THAT_EXPECTED(serialize(W),
                         FailedWithMessage(HasSubstr("header padding bank")));
  }
}

TEST(MachOWriter, HeaderPaddingRequiresRX) {
  ImageSpec Spec;
  Spec.FileType = MachO::MH_DYLIB;
  auto Image = build(Spec);
  ASSERT_TRUE(Image);
  const auto *Text = Image->findSegment("__TEXT");
  ASSERT_TRUE(Text);
  uint64_t Command = Image->commands()[Text->CommandIndex].Offset;
  for (auto [Initial, Maximum] :
       {std::pair(ReadWrite, ReadWrite), std::pair(7u, 7u),
        std::pair(ReadExecute, 7u), std::pair(1u, ReadExecute)}) {
    std::string Input = Image->data().str();
    write32le(Input.data() + Command +
                  offsetof(MachO::segment_command_64, initprot),
              Initial);
    write32le(Input.data() + Command +
                  offsetof(MachO::segment_command_64, maxprot),
              Maximum);
    auto In = TestImage::create(Input);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    auto Writer = MachOWriter::create((*In)->object());
    ASSERT_THAT_EXPECTED(Writer, Succeeded());
    auto P = plan(**Writer, {0, 4, 4});
    EXPECT_FALSE(P.Fits);
    EXPECT_EQ(P.Islands.Size, 0u);
    (*Writer)->setUnwindInfo(unwindTable(4));
    (*Writer)->setHeaderPaddingBytes(
        Image->imageBase() + Image->endOfCommands(), "BANK");
    EXPECT_THAT_EXPECTED(serialize(**Writer),
                         FailedWithMessage(HasSubstr("header padding bank")));
  }
}

TEST(MachOWriter, BranchIslandSectionAlignment) {
  ImageSpec Spec;
  Spec.HeaderPad = 0x400;
  Spec.TextSlack = 0;
  Spec.EHFrameSize = 0x80;
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  auto *Text = In->findSegment("__TEXT");
  ASSERT_TRUE(Text);
  ASSERT_EQ(L.UnwindInfoOffset % 64, 0u);
  std::string Bytes = In->data().str();
  // Section 2 is the unwind table. Raise its declared alignment to match
  // its input location; its relocated address must keep that alignment.
  size_t SH = In->commands()[Text->CommandIndex].Offset +
              sizeof(MachO::segment_command_64) + sizeof(MachO::section_64);
  write32le(Bytes.data() + SH + offsetof(MachO::section_64, align), 6);
  // The first unknown byte leaves an odd upper limit for an arm64 bank.
  Bytes[L.TextOffset - 1] = 1;
  auto Aligned = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(Aligned, Succeeded());
  auto Writer = MachOWriter::create((*Aligned)->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  MachOWriter &W = **Writer;
  constexpr uint64_t Size = 137, BankSize = 16;
  auto P = plan(W, {0, Size, BankSize});
  ASSERT_TRUE(P.Fits);
  EXPECT_EQ(P.Islands.Address % 4, 0u);
  uint64_t Top = P.Islands.Address + P.Islands.Size;
  EXPECT_EQ(Top, L.ImageBase + L.TextOffset - 4);
  uint64_t Bank = Top - BankSize;
  EXPECT_THAT_EXPECTED(W.planLayout({0, Size, 3}),
                       FailedWithMessage(HasSubstr("instruction aligned")));
  W.setHeaderPaddingBytes(Bank - 1, pattern(BankSize, 0x50));
  EXPECT_THAT_EXPECTED(serialize(W),
                       FailedWithMessage(HasSubstr("instruction aligned")));
  W.setHeaderPaddingBytes(Bank, pattern(BankSize, 0x50));
  W.setUnwindInfo(unwindTable(Size));
  auto Out = writeImage(W);
  ASSERT_THAT_EXPECTED(Out, Succeeded());
  const auto *U = (*Out)->findSection("__TEXT", "__unwind_info");
  const auto *I = (*Out)->findSection("__TEXT", "__bolt_islands");
  ASSERT_TRUE(U && I);
  EXPECT_EQ(U->addr, alignDown(Bank - Size, 64));
  EXPECT_EQ(U->size, Size);
  EXPECT_EQ(I->addr, Bank);
  EXPECT_EQ(I->align, 2u);
  EXPECT_EQ(I->size, BankSize);
  EXPECT_TRUE(isZero((*Out)->data().slice(U->offset + U->size, I->offset)));
  EXPECT_EQ((*Out)->firstSectionOffset(), U->offset);
}

TEST(MachOWriter, BranchIslandSectionOrdinalBudget) {
  ImageSpec Spec;
  Spec.TextSegmentSize = 0xc000;
  Spec.HeaderPad = 0x5000;
  Spec.UnwindInfoSize = 0;
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  const unsigned Room = UINT8_MAX - In->numSections();
  for (unsigned Count : {Room - 1, Room}) {
    auto Writer = MachOWriter::create(In->object());
    ASSERT_THAT_EXPECTED(Writer, Succeeded());
    MachOWriter &W = **Writer;
    MachOWriter::LayoutRequest R;
    R.SegmentCommandBytes = MachOWriter::getSegmentCommandSize(Count);
    R.AddSymbols = true;
    R.NewSectionCount = Count;
    auto Zero = plan(W, R);
    EXPECT_TRUE(Zero.Fits);
    EXPECT_EQ(Zero.Islands.Size != 0, Count < Room);
    R.IslandBytes = 4;
    auto S = codeSegment(L.LinkEditAddress, Count * 16, Count);
    const uint64_t Last = S.Sections.back().Address;
    W.addSymbol("_last", Last);
    W.addSegment(std::move(S));
    W.setHeaderPaddingBytes(L.ImageBase + L.TextOffset - 4, "BANK");
    if (Count == Room) {
      auto Full = plan(W, R);
      EXPECT_FALSE(Full.Fits);
      EXPECT_FALSE(Full.SectionOrdinalsFit);
      EXPECT_EQ(Full.Islands.Size, 0u);
      EXPECT_THAT_EXPECTED(serialize(W),
                           FailedWithMessage(HasSubstr("ordinal")));
    } else {
      EXPECT_TRUE(plan(W, R).Fits);
      auto Out = writeImage(W);
      ASSERT_THAT_EXPECTED(Out, Succeeded());
      EXPECT_EQ((*Out)->numSections(), 255u);
      EXPECT_EQ((*Out)->sectionOrdinalOf(Last), 255u);
      auto Syms = readSymbols(**Out);
      ASSERT_THAT_EXPECTED(Syms, Succeeded());
      EXPECT_TRUE(llvm::any_of(*Syms, [&](const Symbol &S) {
        return S.Name == "_last" && S.Value == Last && S.Section == 255;
      }));
    }
  }
}

TEST(MachOWriter, HeaderPaddingPatchGapsAndStaleRequests) {
  ImageSpec Spec;
  Spec.HasFunctionStarts = false;
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  auto Writer = MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  MachOWriter &W = **Writer;
  const uint64_t Begin = L.ImageBase + L.EndOfCommands;
  constexpr unsigned TableSize = 16;
  const uint64_t SH = sizeof(MachO::section_64);
  auto Probe = plan(W);
  EXPECT_TRUE(Probe.Fits);
  EXPECT_EQ(Probe.LoadCommandSpace,
            Spec.HeaderPad + sizeof(MachO::build_tool_version));
  EXPECT_EQ(Probe.Islands.Size, Spec.HeaderPad - SH);
  EXPECT_TRUE(plan(W, {0, 0, 4}).Fits);
  W.setHeaderPaddingBytes(Begin + SH, "BANK");
  EXPECT_THAT_EXPECTED(writeImage(W), Succeeded()); // No replacement table.
  W.setUnwindInfo(unwindTable(TableSize));
  auto Initial = plan(W, {0, TableSize}).Islands;
  EXPECT_EQ(Initial.Address, Begin + SH);
  EXPECT_EQ(Initial.Size, Probe.Islands.Size);
  W.addSegment(codeSegment(L.LinkEditAddress));
  EXPECT_THAT_EXPECTED(serialize(W),
                       FailedWithMessage(HasSubstr("header padding bank")));
  const uint64_t Cmd = MachOWriter::getSegmentCommandSize(1);
  const uint64_t Low = Begin + Cmd + SH;
  const uint64_t High = Begin + Spec.HeaderPad;
  const uint64_t Mid = Low + (High - Low) / 2;
  W.addPatch(Mid - 4, {1, 2, 3, 4, 5, 6, 7, 8});
  auto Gap = plan(W, {Cmd, TableSize}).Islands;
  EXPECT_EQ(Gap.Address, Mid + 4); // Equal gaps: prefer the high one.
  EXPECT_EQ(Gap.Address + Gap.Size, High);
  W.setHeaderPaddingBytes(Gap.Address, "SAFEBANK");
  W.addPatch(High - 1, {2}); // The largest gap changed, but the pair is safe.
  EXPECT_THAT_EXPECTED(writeImage(W), Succeeded());
  W.addPatch(Gap.Address + 4, {3});
  EXPECT_THAT_EXPECTED(serialize(W),
                       FailedWithMessage(HasSubstr("header padding bank")));
  W.setHeaderPaddingBytes(Gap.Address, "SAFE"); // Abuts the patch.
  EXPECT_THAT_EXPECTED(writeImage(W), Succeeded());
  W.addPatch(Mid - 1, {4});
  EXPECT_THAT_EXPECTED(
      W.planLayout({Cmd, TableSize}),
      FailedWithMessage(HasSubstr("overlapping byte patches")));
}

//===----------------------------------------------------------------------===//
// Symbols, function starts, fixups
//===----------------------------------------------------------------------===//

// n_sect has 8 bits: 255 sections are the limit.
TEST(MachOWriter, SectionLimit) {
  ImageSpec Spec;
  Spec.TextSegmentSize = 0xc000;
  Spec.HeaderPad = 0x5000;
  ImageLayout Layout;
  std::unique_ptr<TestImage> In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  const unsigned Room = 255 - In->numSections();
  Request R;
  R.Segments.push_back(codeSegment(Layout.LinkEditAddress, Room * 16, Room));
  R.Symbols = {{"_last", R.Segments[0].Sections.back().Address}};
  EXPECT_TRUE(writeAndVerify(*In, R));
  R.Segments[0] =
      codeSegment(Layout.LinkEditAddress, (Room + 1) * 16, Room + 1);
  EXPECT_THAT(writeFailure(*In, R), HasSubstr("more than 255 Mach-O sections"));
}

// Linkers can intentionally omit LC_FUNCTION_STARTS. Adding only the new
// functions would be misleading and would consume 16 bytes of header space.
TEST(MachOWriter, FunctionStartsCommandStaysAbsent) {
  ImageSpec Spec;
  Spec.HasFunctionStarts = false;
  Spec.NumBuildTools = 0;
  Spec.HeaderPad = MachOWriter::getSegmentCommandSize(1);
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  auto Writer = MachOWriter::create(In->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  MachOWriter::LayoutRequest Wanted;
  Wanted.SegmentCommandBytes = Spec.HeaderPad;
  Wanted.AddSymbols = true;
  auto P = plan(**Writer, Wanted);
  EXPECT_TRUE(P.Fits);
  EXPECT_EQ(P.LoadCommandSpace, Spec.HeaderPad);
  Request R;
  R.Segments.push_back(codeSegment(L.LinkEditAddress));
  R.FunctionStarts = {L.LinkEditAddress + 16, L.LinkEditAddress};
  R.Symbols = {{"_new", L.LinkEditAddress}};
  auto Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_FALSE(Out->Image->findCommand(MachO::LC_FUNCTION_STARTS));
  EXPECT_EQ(Out->Image->endOfCommands(), L.TextOffset);
}

// seg_count grows with every new segment. The array of offsets after it is
// padded to 8 bytes, so the tables that follow move with every second
// segment only; verify() decodes the fixups of each output.
TEST(MachOWriter, ChainedFixupsGrow) {
  std::vector<std::unique_ptr<TestImage>> Images;
  Images.push_back(loadFixture("apple-ld-arm64-exe.yaml"));
  Images.push_back(loadFixture("lld-arm64-exe.yaml"));
  Images.push_back(build(ImageSpec()));
  ImageSpec Dylib;
  Dylib.FileType = MachO::MH_DYLIB;
  Images.push_back(build(Dylib));
  for (const std::unique_ptr<TestImage> &In : Images) {
    ASSERT_TRUE(In);
    Expected<ChainedFixups> Old = readChainedFixups(*In);
    ASSERT_THAT_EXPECTED(Old, Succeeded());
    const unsigned Limit = loadCommandSpace(*In) / 72;
    ASSERT_GE(Limit, 1u);
    bool Moved = false;
    for (unsigned Count = 1; Count <= std::min(Limit, 4u); ++Count) {
      SCOPED_TRACE(In->object().getFileName().str() + ", " +
                   Twine(Count).str() + " segments");
      Request R;
      uint64_t Address = In->segments().back().Cmd.vmaddr;
      for (unsigned I = 0; I != Count; ++I) {
        R.Segments.push_back(
            codeSegment(Address, 64, 0, ("__BOLT" + Twine(I)).str()));
        Address = addressAfter(R.Segments.back(), Page);
      }
      std::optional<Output> Out = writeAndVerify(*In, R);
      ASSERT_TRUE(Out);
      Expected<ChainedFixups> New = readChainedFixups(*Out->Image);
      ASSERT_THAT_EXPECTED(New, Succeeded());
      const uint64_t Growth = alignTo(4 + 4 * New->SegInfoOffsets.size(), 8) -
                              alignTo(4 + 4 * Old->SegInfoOffsets.size(), 8);
      EXPECT_EQ(New->Header.imports_offset,
                Old->Header.imports_offset + Growth);
      EXPECT_EQ(New->Header.symbols_offset,
                Old->Header.symbols_offset + Growth);
      Moved |= Growth != 0;
    }
    EXPECT_TRUE(Moved || Limit < 2);
  }
}

// Rebase, bind and export information of LC_DYLD_INFO are copied. The bind
// opcodes of the synthetic image and of the one from Apple's ld go backwards
// in a segment with a negative delta.
TEST(MachOWriter, DyldInfo) {
  std::vector<std::unique_ptr<TestImage>> Images;
  Images.push_back(loadFixture("apple-ld-arm64-exe-dyld-info.yaml"));
  ImageSpec Spec;
  Spec.ChainedFixups = false;
  Spec.HasStabs = true;
  Images.push_back(build(Spec));
  for (const std::unique_ptr<TestImage> &In : Images) {
    ASSERT_TRUE(In);
    SCOPED_TRACE(In->object().getFileName().str());
    Expected<DyldTables> Tables = readDyldTables(*In);
    ASSERT_THAT_EXPECTED(Tables, Succeeded());
    // The addresses of the binds are not in ascending order.
    EXPECT_FALSE(llvm::is_sorted(Tables->Binds));
    const uint64_t Base = In->segments().back().Cmd.vmaddr;
    Request R;
    R.Segments.push_back(codeSegment(Base, 512, 2));
    R.Symbols = {{"_moved", Base + 256}};
    R.FunctionStarts = {Base + 256};
    EXPECT_TRUE(writeAndVerify(*In, R));
  }
}

TEST(MachOWriter, StrippedExportTrie) {
  // The root exports nothing; its only edge names 'x'. The leaf has regular
  // flags, address zero (the image base), and no children. Its final three
  // zero bytes are all live and must not be mistaken for padding.
  const StringRef Live("\0\1x\0\5\2\0\0\0", 9);
  for (bool Chained : {false, true}) {
    SCOPED_TRACE(Chained ? "LC_DYLD_EXPORTS_TRIE" : "LC_DYLD_INFO_ONLY");
    ImageSpec Spec;
    Spec.ChainedFixups = Chained;
    Spec.Signed = false;
    auto Original = build(Spec);
    ASSERT_TRUE(Original);
    auto trie = [Chained](const TestImage &Img) {
      return Chained ? Img.linkEditBytes(MachO::LC_DYLD_EXPORTS_TRIE)
                     : toStringRef(Img.object().getDyldInfoExportsTrie());
    };
    const StringRef Old = trie(*Original);
    const size_t Off = Old.data() - Original->data().data();
    ASSERT_GT(Old.size(), Live.size() + 2);
    std::string Bytes = Original->data().str();
    std::fill(std::copy(Live.begin(), Live.end(), Bytes.data() + Off),
              Bytes.data() + Off + Old.size(), '\xff');
    auto In = TestImage::create(Bytes);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    Request R;
    R.Segments.push_back(codeSegment(Original->segments().back().Cmd.vmaddr));
    auto Out = writeAndVerify(**In, R);
    ASSERT_TRUE(Out);
    const StringRef Serialized = trie(*Out->Image);
    const std::string Expected = Live.str() + std::string(7, '\0');
    ASSERT_EQ(Serialized, Expected);
    const uint64_t ExportOff = Serialized.data() - Out->Image->data().data();
    EXPECT_EQ(ExportOff % 8, 0u);
    EXPECT_EQ(Serialized.size() % 8, 0u);
    auto Starts = Out->Image->linkEditData(MachO::LC_FUNCTION_STARTS);
    ASSERT_TRUE(Starts);
    EXPECT_EQ(ExportOff + Serialized.size(), Starts->dataoff);
    auto Exports = readDyldTables(*Out->Image);
    ASSERT_THAT_EXPECTED(Exports, Succeeded());
    EXPECT_EQ(Exports->Exports.size(), 1u);

    // Once an edge points into the discarded area, its destination is live
    // and must parse. Here 0xff is an unterminated terminal-size ULEB.
    Bytes[Off + 4] = Live.size();
    auto Bad = TestImage::create(Bytes);
    ASSERT_THAT_EXPECTED(Bad, Succeeded());
    EXPECT_THAT(createFailure(**Bad), HasSubstr("export node"));

    // A nonzero gap *before* the last reachable node is not a suffix.
    Bytes[Off + 4] = 6;
    Bytes[Off + 5] = '\x7f';
    std::copy(Live.begin() + 5, Live.end(), Bytes.begin() + Off + 6);
    Bad = TestImage::create(Bytes);
    ASSERT_THAT_EXPECTED(Bad, Succeeded());
    EXPECT_THAT(createFailure(**Bad), HasSubstr("unreferenced nonzero bytes"));
  }
}

TEST(MachOWriter, WeakBindAddend) {
  auto withWeakBinds = [](StringRef Program) {
    ImageSpec Spec;
    Spec.ChainedFixups = Spec.Signed = false;
    Spec.UnclaimedLinkEditBytes = Program.str();
    ImageLayout L;
    auto Original = build(Spec, &L);
    std::string Bytes = Original->data().str();
    const size_t Cmd = Original->findCommand(MachO::LC_DYLD_INFO_ONLY)->Offset;
    write32le(&Bytes[Cmd + offsetof(MachO::dyld_info_command, weak_bind_off)],
              L.UnclaimedOffset);
    write32le(&Bytes[Cmd + offsetof(MachO::dyld_info_command, weak_bind_size)],
              Program.size());
    return TestImage::create(Bytes);
  };

  const std::string Zeros(9, '\x80'), Ones(9, '\xff');
  // Set symbol 'x', pointer type, segment 2 offset 24, and the addend.
  const StringRef State("\x40x\0\x51\x72\x18\x60", 7);
  const std::string Valid[] = {
      "\x7e",         // -2
      Ones + '\0',    // INT64_MAX
      Zeros + '\x7f', // INT64_MIN (SLEB)
      Zeros + '\x01', // INT64_MIN (old ld64)
      Ones + '\x01',  // -1 (old ld64)
  };
  for (const std::string &Addend : Valid) {
    SCOPED_TRACE(toHex(Addend));
    const std::string Program = (State + Addend + "\x90").str(); // DO_BIND
    auto In = withWeakBinds(Program);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    auto Out = write(**In, Request());
    ASSERT_THAT_EXPECTED(Out, Succeeded());
    EXPECT_EQ(toStringRef(Out->Image->object().getDyldInfoWeakBindOpcodes()),
              Program);
  }

  const std::string Invalid[] = {
      Zeros,              // truncated
      Zeros + '\x02',     // above bit 63
      Zeros + '\x7e',     // not sign extension
      Zeros + "\x80\x01", // eleven bytes
  };
  for (const std::string &Bad : Invalid) {
    SCOPED_TRACE(toHex(Bad));
    auto In = withWeakBinds((State + Bad).str());
    ASSERT_THAT_EXPECTED(In, Succeeded());
    EXPECT_THAT(createFailure(**In), HasSubstr("invalid bind addend"));
  }
}

TEST(MachOWriter, EmptyExportTrieEdge) {
  ImageSpec Spec;
  Spec.ChainedFixups = Spec.Signed = false;
  auto withTrie = [&](StringRef New) {
    Spec.ExportTrie = New.str();
    return TestImage::create(buildImage(Spec));
  };
  // Root -> "a"; children "b" and "" lead to the terminals for "ab" and
  // "a", respectively. The empty edge's child offset is byte 11.
  const StringRef Trie("\0\1a\0\5"
                       "\0\2b\0\x0c\0\x10"
                       "\2\0\4\0"
                       "\2\0\0\0",
                       20);
  // Apple's classic linker (ld64) can also attach suffixes directly to the
  // terminal that the empty edge names. This encodes the same two exports.
  const StringRef Subtree("\0\1a\0\5"
                          "\0\1\0\x09"
                          "\2\0\0\1b\0\x10"
                          "\2\0\4\0",
                          20);
  for (StringRef Program : {Trie, Subtree}) {
    auto In = withTrie(Program);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    auto Out = writeAndVerify(**In, {});
    ASSERT_TRUE(Out);
    std::vector<std::pair<std::string, uint64_t>> Exports;
    Error E = Error::success();
    for (const object::ExportEntry &Entry : Out->Image->object().exports(E))
      Exports.emplace_back(Entry.name().str(), Entry.address());
    ASSERT_THAT_ERROR(std::move(E), Succeeded());
    EXPECT_THAT(Exports,
                ::testing::UnorderedElementsAre(::testing::Pair("a", 0u),
                                                ::testing::Pair("ab", 4u)));
  }

  for (uint8_t Child : {5, 127}) {
    std::string Bad = Trie.str();
    Bad[11] = Child;
    auto Image = withTrie(Bad);
    ASSERT_THAT_EXPECTED(Image, Succeeded());
    EXPECT_THAT(createFailure(**Image),
                HasSubstr(Child == 5 ? "cycle" : "child offset"));
  }
  auto Nameless = withTrie(StringRef("\0\1\0\4\2\0\0\0", 8));
  ASSERT_THAT_EXPECTED(Nameless, Succeeded());
  EXPECT_THAT(createFailure(**Nameless),
              HasSubstr("export with an empty name"));

  // Both the parent and the empty edge claim "a".
  auto Duplicate = withTrie(StringRef("\0\1a\0\5"
                                      "\2\0\0\1\0\x0b"
                                      "\2\0\4\0",
                                      15));
  ASSERT_THAT_EXPECTED(Duplicate, Succeeded());
  EXPECT_THAT(createFailure(**Duplicate), HasSubstr("duplicate export name"));

  // The empty edge's child and a sibling cannot both export "ab".
  auto RepeatedSuffix = withTrie(StringRef("\0\1a\0\5"
                                           "\0\2b\0\x0c\0\x10"
                                           "\2\0\4\0"
                                           "\2\0\0\1b\0\x17"
                                           "\2\0\0\0",
                                           27));
  ASSERT_THAT_EXPECTED(RepeatedSuffix, Succeeded());
  EXPECT_THAT(createFailure(**RepeatedSuffix), HasSubstr("duplicate export"));
}

TEST(MachOWriter, RepeatedBindSlot) {
  ImageSpec Spec;
  Spec.ChainedFixups = Spec.Signed = false;
  ImageLayout L;
  auto Original = build(Spec, &L);
  ASSERT_TRUE(Original);
  const StringRef Bind =
      toStringRef(Original->object().getDyldInfoBindOpcodes());
  const size_t BindOff = Bind.data() - Original->data().data();
  auto withProgram = [&](StringRef Program) {
    std::string Bytes = Original->data().str();
    std::fill(std::copy(Program.begin(), Program.end(), &Bytes[BindOff]),
              &Bytes[BindOff] + Bind.size(), '\0');
    return TestImage::create(Bytes);
  };
  // A complete, regular self-bind of 'x' in __DATA. Apple's classic linker
  // (ld64) combines -8 and the implicit pointer increment to bind exactly the
  // same slot twice.
  const StringRef State("\x30\x40x\0\x51", 5);
  const StringRef Segment("\x72\x38", 2);
  const StringRef Minus8("\xf8\xff\xff\xff\xff\xff\xff\xff\xff\x01", 10);
  const std::string Twice = (State + Segment + "\xa0" + Minus8 + "\x90").str();
  ASSERT_LT(Twice.size(), Bind.size());
  auto In = withProgram(Twice);
  ASSERT_THAT_EXPECTED(In, Succeeded());
  Expected<DyldTables> Tables = readDyldTables(**In);
  ASSERT_THAT_EXPECTED(Tables, Succeeded());
  ASSERT_EQ(Tables->Binds.size(), 2u);
  EXPECT_EQ(Tables->Binds[0], Tables->Binds[1]);
  Request R;
  R.Segments.push_back(codeSegment(L.LinkEditAddress));
  EXPECT_TRUE(writeAndVerify(**In, R));

  // Apple's ld sorts the binds of a symbol by their addends, and steps back
  // from one pointer to an earlier one.
  const StringRef Minus16("\xf0\xff\xff\xff\xff\xff\xff\xff\xff\x01", 10);
  const std::string Back = (State + Segment + "\xa0" + Minus16 + "\x90").str();
  ASSERT_LT(Back.size(), Bind.size());
  auto Stepped = withProgram(Back);
  ASSERT_THAT_EXPECTED(Stepped, Succeeded());
  Expected<DyldTables> SteppedTables = readDyldTables(**Stepped);
  ASSERT_THAT_EXPECTED(SteppedTables, Succeeded());
  ASSERT_EQ(SteppedTables->Binds.size(), 2u);
  EXPECT_NE(SteppedTables->Binds[0], SteppedTables->Binds[1]);
  EXPECT_TRUE(writeAndVerify(**Stepped, R));

  auto Reject = [&](const Twine &Program, StringRef Why) {
    const std::string Opcodes = Program.str();
    ASSERT_LT(Opcodes.size(), Bind.size());
    auto Bad = withProgram(Opcodes);
    ASSERT_THAT_EXPECTED(Bad, Succeeded());
    EXPECT_THAT(createFailure(**Bad), HasSubstr(Why.str()));
  };
  // A step back to an address before the segment.
  Reject(State + StringRef("\x72\x00\xa0", 3) + Minus16,
         "bind cursor increment outside");
  Reject(State + "\x90", "without a segment");
  // Last valid pointer in a 16 KiB segment. The second DO_BIND starts at EOF.
  Reject(State + "\x72\xf8\x7f\x90\x90", "site outside file-backed segment");
  Reject(State + Segment + "\xc0\x02" + Minus8,
         "invalid skip in counted fixup");
  // This count exceeds the slots in the segment. The opcode reader
  // rejects it before the writer counts a site.
  Reject(State + Segment + "\xc0" + Minus8 + StringRef("\0", 1),
         "repetition exceeds file-backed extent");
}

TEST(MachOWriter, SetMainEntry) {
  ImageSpec Spec;
  ImageLayout L;
  auto In = build(Spec, &L);
  ASSERT_TRUE(In);
  Request R;
  R.Segments.push_back(codeSegment(L.LinkEditAddress));
  R.Entry = L.LinkEditAddress + 4;
  auto Out = write(*In, R);
  ASSERT_THAT_EXPECTED(Out, Succeeded());
  ASSERT_EQ(Out->Image->countCommands(MachO::LC_MAIN), 1u);
  for (const auto &Cmd : Out->Image->object().load_commands())
    if (Cmd.C.cmd == MachO::LC_MAIN)
      EXPECT_EQ(Out->Image->object().getEntryPointCommand(Cmd).entryoff,
                *R.Entry - L.ImageBase);
  R.Entry = L.LinkEditAddress + 1;
  EXPECT_THAT(writeFailure(*In, R), HasSubstr("LC_MAIN"));
  R.Entry = L.DataAddress;
  EXPECT_THAT(writeFailure(*In, R), HasSubstr("LC_MAIN"));
  Spec.FileType = MachO::MH_DYLIB;
  auto Dylib = build(Spec);
  ASSERT_TRUE(Dylib);
  R.Segments.clear();
  EXPECT_THAT(writeFailure(*Dylib, R), HasSubstr("LC_MAIN"));
}

TEST(MachOWriter, TaggedRebaseValues) {
  constexpr uint64_t TagByte = 0x80;
  for (bool Chained : {false, true}) {
    SCOPED_TRACE(Chained ? "chained" : "classic");
    ImageSpec Spec;
    Spec.Signed = false;
    Spec.ChainedFixups = Chained;
    ImageLayout L;
    std::string Bytes = buildImage(Spec, &L);
    Request R;
    R.Segments.push_back(codeSegment(L.LinkEditAddress));
    char *P = Bytes.data() + L.DataOffset + 8;
    uint64_t Next = read64le(P) & (uint64_t(0xfff) << 51);
    auto setTarget = [&](uint64_t VA) {
      uint64_t Word = Chained ? Next | (TagByte << 36) | (VA - L.ImageBase)
                              : (TagByte << 56) | VA;
      write64le(P, Word);
    };
    for (uint64_t VA :
         {L.Functions.front(), L.LinkEditAddress,
          Chained ? L.LinkEditAddress + 2 * L.PageSize : uint64_t(0x1234)}) {
      setTarget(VA);
      auto In = TestImage::create(Bytes);
      ASSERT_THAT_EXPECTED(In, Succeeded());
      EXPECT_TRUE(writeAndVerify(**In, R));
    }
    for (uint64_t VA :
         {L.LinkEditAddress + 1, L.LinkEditAddress + L.PageSize}) {
      setTarget(VA);
      auto In = TestImage::create(Bytes);
      ASSERT_THAT_EXPECTED(In, Succeeded());
      const std::string Message = createFailure(**In);
      EXPECT_THAT(Message, HasSubstr("rebase at file offset"));
      EXPECT_THAT(Message, HasSubstr("__LINKEDIT at 0x" + utohexstr(VA, true)));
    }
  }
}

TEST(MachOWriter, LastSectionEndLabel) {
  ImageSpec Spec;
  Spec.ChainedFixups = Spec.Signed = false;
  ImageLayout L;
  auto Original = build(Spec, &L);
  ASSERT_TRUE(Original);
  std::string Bytes = Original->data().str();
  const auto *Data = Original->findSegment("__DATA");
  ASSERT_TRUE(Data);
  ASSERT_EQ(Data->Sections.size(), 2u);
  const auto &Sec = Data->Sections.back();
  ASSERT_EQ(sectionName(Sec), "__data");
  size_t SizeOff = Original->commands()[Data->CommandIndex].Offset +
                   sizeof(MachO::segment_command_64) + sizeof(Sec) +
                   offsetof(MachO::section_64, size);
  write64le(&Bytes[SizeOff], L.LinkEditAddress - Sec.addr);

  // Like _blob_end in a page-sized __data section: both the export and the
  // N_SECT symbol keep their old numeric value when __LINKEDIT moves away.
  const auto Table = Original->object().getSymtabLoadCommand();
  auto Symbols = readSymbols(*Original);
  ASSERT_THAT_EXPECTED(Symbols, Succeeded());
  auto It = llvm::find_if(
      *Symbols, [](const Symbol &S) { return S.Name == "_exported"; });
  ASSERT_NE(It, Symbols->end());
  const size_t Sym =
      Table.symoff + (It - Symbols->begin()) * sizeof(MachO::nlist_64);
  const size_t SectOff = Sym + offsetof(MachO::nlist_64, n_sect);
  Bytes[SectOff] = Data->FirstOrdinal + 1;
  write64le(&Bytes[Sym + offsetof(MachO::nlist_64, n_value)],
            L.LinkEditAddress);
  const StringRef Trie =
      toStringRef(Original->object().getDyldInfoExportsTrie());
  const size_t TrieOff = Trie.data() - Original->data().data();
  auto setExport = [&](uint64_t VA) {
    // Single _exported leaf, four terminal bytes: regular flags and a
    // three-byte ULEB (image offset 0x8000 at the shared boundary).
    const uint64_t Offset = VA - L.ImageBase;
    ASSERT_EQ(Offset >> 14, 2u);
    std::string Encoded("\0\1_exported\0\x0d\x04\0", 15);
    Encoded += static_cast<char>(0x80 | (Offset & 0x7f));
    Encoded += static_cast<char>(0x80 | ((Offset >> 7) & 0x7f));
    Encoded += static_cast<char>(Offset >> 14);
    Encoded += '\0'; // no children
    ASSERT_LE(Encoded.size(), Trie.size());
    Encoded.resize(Trie.size(), '\0');
    Bytes.replace(TrieOff, Trie.size(), Encoded);
  };
  setExport(L.LinkEditAddress);
  auto In = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(In, Succeeded());
  Request R;
  R.Segments.push_back(codeSegment(L.LinkEditAddress));
  EXPECT_TRUE(writeAndVerify(**In, R));

  auto checkBadSymbol = [&](uint64_t VA, uint8_t Ordinal, StringRef Why) {
    auto BadBytes = Bytes;
    BadBytes[SectOff] = Ordinal;
    write64le(&BadBytes[Sym + offsetof(MachO::nlist_64, n_value)], VA);
    auto Bad = TestImage::create(BadBytes);
    ASSERT_THAT_EXPECTED(Bad, Succeeded());
    const std::string Message = createFailure(**Bad);
    EXPECT_THAT(Message, HasSubstr("_exported"));
    EXPECT_THAT(Message, HasSubstr("0x" + utohexstr(VA, true)));
    EXPECT_THAT(Message, HasSubstr(Why.str()));
  };
  checkBadSymbol(L.LinkEditAddress, Data->FirstOrdinal,
                 "not the end of section");
  checkBadSymbol(L.LinkEditAddress, 255, "invalid n_sect");
  checkBadSymbol(L.LinkEditAddress + 1, Data->FirstOrdinal + 1, "__LINKEDIT");
  setExport(L.LinkEditAddress + 1);
  auto Bad = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(Bad, Succeeded());
  EXPECT_THAT(createFailure(**Bad),
              HasSubstr("export targets __LINKEDIT at 0x" +
                        utohexstr(L.LinkEditAddress + 1, true)));
}

// The stabs of a function end with N_ENSYM. Apple's classic linker (ld64) up
// to version 760 gives it the size of the function, the linkers of Apple
// after it the address. A size is not an address: in an image at the address
// 0 it does not make the byte of __TEXT at that offset one that something
// refers to.
TEST(MachOWriter, StabWithTheSizeOfAFunction) {
  ImageSpec Spec;
  Spec.FileType = MachO::MH_DYLIB;
  Spec.HasStabs = true;
  ImageLayout L;
  std::unique_ptr<TestImage> In = build(Spec, &L);
  ASSERT_TRUE(In);
  ASSERT_EQ(L.ImageBase, 0u);
  const uint64_t Space = loadCommandSpace(*In);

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
    write64le(&Bytes[*Stab + offsetof(MachO::nlist_64, n_value)], Size);
    Expected<std::unique_ptr<TestImage>> Image = TestImage::create(Bytes);
    if (!Image) {
      ADD_FAILURE() << toString(Image.takeError());
      return nullptr;
    }
    return std::move(*Image);
  };

  // The offset of an unused byte after the load commands: the room for load
  // commands does not end there.
  std::unique_ptr<TestImage> Image = WithSize(L.EndOfCommands + 8);
  ASSERT_TRUE(Image);
  EXPECT_EQ(loadCommandSpace(*Image), Space);

  // An offset in __unwind_info: the table can be replaced.
  Image = WithSize(L.UnwindInfoOffset + 4);
  ASSERT_TRUE(Image);
  Expected<std::unique_ptr<MachOWriter>> Writer =
      MachOWriter::create(Image->object());
  ASSERT_THAT_EXPECTED(Writer, Succeeded());
  MachOWriter::LayoutRequest Wanted;
  Wanted.UnwindSize = Spec.UnwindInfoSize;
  EXPECT_TRUE(plan(**Writer, Wanted).Fits);

  // An address of __LINKEDIT: the image is not rejected.
  Image = WithSize(L.LinkEditAddress + 8);
  ASSERT_TRUE(Image);
  EXPECT_THAT_EXPECTED(MachOWriter::create(Image->object()), Succeeded());
}

// The pieces of __LINKEDIT keep the order they have in the input.
TEST(MachOWriter, LinkEditOrder) {
  ImageSpec Spec;
  Spec.DataInCode = ImageSpec::OneDataInCodeEntry;
  Spec.FunctionStartsAfterDataInCode = true;
  ImageLayout Layout;
  std::unique_ptr<TestImage> In = build(Spec, &Layout);
  ASSERT_TRUE(In);
  Request R;
  R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
  R.FunctionStarts = {Layout.LinkEditAddress};
  std::optional<Output> Out = writeAndVerify(*In, R);
  ASSERT_TRUE(Out);
  EXPECT_LT(Out->Image->linkEditData(MachO::LC_DATA_IN_CODE)->dataoff,
            Out->Image->linkEditData(MachO::LC_FUNCTION_STARTS)->dataoff);
}

// Bundles and dylibs, with and without LC_UUID.
TEST(MachOWriter, ImageKinds) {
  for (uint32_t FileType :
       {MachO::MH_EXECUTE, MachO::MH_DYLIB, MachO::MH_BUNDLE})
    for (bool HasUUID : {true, false}) {
      SCOPED_TRACE("file type " + Twine(FileType) +
                   (HasUUID ? "" : " without LC_UUID"));
      ImageSpec Spec;
      Spec.FileType = FileType;
      Spec.HasUUID = HasUUID;
      ImageLayout Layout;
      std::unique_ptr<TestImage> In = build(Spec, &Layout);
      ASSERT_TRUE(In);
      EXPECT_TRUE(writeAndVerify(*In));
      Request R;
      R.Segments.push_back(codeSegment(Layout.LinkEditAddress));
      R.Symbols = {{"_moved", Layout.LinkEditAddress}};
      EXPECT_TRUE(writeAndVerify(*In, R));
    }
}

//===----------------------------------------------------------------------===//
// Identity
//===----------------------------------------------------------------------===//

TEST(MachOWriter, UUID) {
  std::unique_ptr<TestImage> In = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(In);
  // A hash of the output: other contents, other UUID.
  Request R;
  const uint64_t Text = In->findSection("__TEXT", "__text")->addr;
  R.Patches.push_back({Text, {1, 2, 3, 4}});
  std::optional<Output> A = writeAndVerify(*In, R);
  R.Patches[0].Bytes[0] = 5;
  std::optional<Output> B = writeAndVerify(*In, R);
  ASSERT_TRUE(A && B);
  EXPECT_NE(toHex(A->Image->uuid()), toHex(B->Image->uuid()));
  R.KeepUUID = true;
  EXPECT_TRUE(writeAndVerify(*In, R));
}

// A signature that codesign made is replaced as well. The notes name what
// the output lost and advise to sign again, but only for a signing property:
// a plain ad hoc signature has none, however codesign lays it out.
TEST(MachOWriter, SignatureNotes) {
  std::unique_ptr<TestImage> Plain = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Plain);
  Request R;
  // The name of the output does not replace the identifier of the input.
  R.OutputName = "renamed";
  std::optional<Output> Linker = writeAndVerify(*Plain, R);
  ASSERT_TRUE(Linker);
  EXPECT_FALSE(hasNote(*Linker, "CodeDirectory"));

  const char *Resign = "re-sign the output with codesign to restore the "
                       "original signing properties";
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
      {"team", {"CodeDirectory: dropping team identifier", Resign}, {}},
      {"identity",
       {"CodeDirectory: replacing a non-ad-hoc signature with an ad hoc "
        "signature",
        RequirementsSeal, "dropping requirements blob (slot 0x2)",
        "dropping CMS signature blob (slot 0x10000)", Resign},
       {}},
  };
  Cases[0].Options.CMS = "";
  Cases[1].Options.CMS = "";
  Cases[1].Options.AlternateDirectory = true;
  Cases[2].Options.Requirement = "anchor";
  Cases[3].Options.Entitlements = "<plist><dict/></plist>";
  Cases[4].Options.Flags = MachO::CS_ADHOC | MachO::CS_RUNTIME;
  Cases[5].Options.Team = "TEAM123456";
  Cases[6].Options.Flags = 0;
  Cases[6].Options.Requirement = "anchor";
  Cases[6].Options.CMS = "signature";
  for (auto &Case : Cases) {
    SCOPED_TRACE(Case.Name);
    Case.Options.Linker = false;
    Expected<std::string> Bytes = resignImage(*Plain, Case.Options);
    ASSERT_THAT_EXPECTED(Bytes, Succeeded());
    Expected<std::unique_ptr<TestImage>> In = TestImage::create(*Bytes);
    ASSERT_THAT_EXPECTED(In, Succeeded());
    ASSERT_THAT_EXPECTED(readCodeSignature(**In), Succeeded());
    std::optional<Output> Out = writeAndVerify(**In, R);
    ASSERT_TRUE(Out);
    // The notes about the signature follow those the linker's gets as well.
    ASSERT_GE(Out->Notes.size(), Linker->Notes.size());
    const auto Split = Out->Notes.begin() + Linker->Notes.size();
    EXPECT_THAT(std::vector<std::string>(Out->Notes.begin(), Split),
                ElementsAreArray(Linker->Notes));
    EXPECT_THAT(std::vector<std::string>(Split, Out->Notes.end()),
                ElementsAreArray(Case.Notes));
  }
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
  EXPECT_TRUE(writeAndVerify(*In));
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
