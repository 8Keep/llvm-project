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
#include "llvm/Support/Path.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Testing/Support/SupportHelpers.h"
#include "gtest/gtest.h"
#include <cstddef>
#include <cstring>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using namespace llvm::support::endian;

extern const char *TestMainArgv0;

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
  for (const object::MachOObjectFile::LoadCommandInfo &L :
       Obj.load_commands()) {
    Image->Commands.push_back(
        {L.C.cmd,
         static_cast<uint64_t>(L.Ptr - Image->Buffer->getBufferStart()),
         StringRef(L.Ptr, L.C.cmdsize)});
    if (L.C.cmd == MachO::LC_SEGMENT_64) {
      Segment S;
      S.Cmd = Obj.getSegment64LoadCommand(L);
      for (unsigned I = 0; I != S.Cmd.nsects; ++I)
        S.Sections.push_back(Obj.getSection64(L, I));
      Image->Segments.push_back(std::move(S));
    }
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
