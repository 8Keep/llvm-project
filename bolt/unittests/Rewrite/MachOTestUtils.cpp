//===- bolt/unittests/Rewrite/MachOTestUtils.cpp --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MachOTestUtils.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ObjectYAML/yaml2obj.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Testing/Support/SupportHelpers.h"
#include "gtest/gtest.h"
#include <cstring>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;

extern const char *TestMainArgv0;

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
