//===- bolt/Rewrite/MachOWriterSign.cpp - Mach-O code signatures ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MachOWriterSign.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/SHA256.h"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <utility>

using namespace llvm::MachO;
using namespace llvm::support::endian;

namespace llvm::bolt::macho_writer {
namespace {

// Keep the output layout in sync with LLD's MachO::CodeSignatureSection.
constexpr uint32_t PageShift = 12;
constexpr uint32_t PageSize = 1 << PageShift;
constexpr uint32_t HashSize = CS_SHA256_LEN;
constexpr uint32_t BlobHeaders =
    alignTo<8>(sizeof(CS_SuperBlob) + sizeof(CS_BlobIndex));
constexpr uint32_t OutputFlags = CS_ADHOC | CS_LINKER_SIGNED;

uint64_t headersSize(uint64_t IdentifierSize) {
  return alignTo<16>(BlobHeaders + sizeof(CS_CodeDirectory) + IdentifierSize +
                     1);
}

Error malformed(const Twine &Why) {
  return createStringError(errc::invalid_argument,
                           "malformed Mach-O code signature: " + Why);
}

// The enclosing LC_CODE_SIGNATURE can include padding after the SuperBlob.
// Every length and offset *inside* the signature is relative to its own blob.
Expected<StringRef> readBlob(StringRef Bytes) {
  if (Bytes.size() < 8)
    return malformed("truncated blob header");
  const uint32_t Length = read32be(Bytes.data() + 4);
  if (Length < 8 || Length > Bytes.size())
    return malformed("invalid blob length");
  return Bytes.take_front(Length);
}

struct Child {
  uint32_t Slot;
  StringRef Bytes;
};

Expected<SmallVector<Child, 4>> readChildren(StringRef Blob) {
  if (Blob.size() < sizeof(CS_SuperBlob))
    return malformed("truncated SuperBlob header");
  const uint32_t Count = read32be(Blob.data() + offsetof(CS_SuperBlob, count));
  if (Count > (Blob.size() - sizeof(CS_SuperBlob)) / sizeof(CS_BlobIndex))
    return malformed("truncated SuperBlob index");
  const size_t IndexEnd = sizeof(CS_SuperBlob) + Count * sizeof(CS_BlobIndex);
  SmallVector<Child, 4> Children;
  for (size_t I = sizeof(CS_SuperBlob); I != IndexEnd;
       I += sizeof(CS_BlobIndex)) {
    const uint32_t Slot = read32be(Blob.data() + I);
    const uint32_t Offset = read32be(Blob.data() + I + 4);
    if (Offset < IndexEnd || Offset > Blob.size())
      return malformed("invalid blob offset for slot 0x" +
                       Twine::utohexstr(Slot));
    Expected<StringRef> Bytes = readBlob(Blob.drop_front(Offset));
    if (!Bytes)
      return Bytes.takeError();
    Children.push_back({Slot, *Bytes});
  }
  llvm::sort(Children, [](const Child &A, const Child &B) {
    return A.Bytes.begin() < B.Bytes.begin();
  });
  for (size_t I = 1; I < Children.size(); ++I)
    if (Children[I - 1].Bytes.end() > Children[I].Bytes.begin())
      return malformed("overlapping blobs in SuperBlob");
  llvm::sort(Children,
             [](const Child &A, const Child &B) { return A.Slot < B.Slot; });
  for (size_t I = 1; I < Children.size(); ++I)
    if (Children[I - 1].Slot == Children[I].Slot)
      return malformed("duplicate slot 0x" +
                       Twine::utohexstr(Children[I].Slot));
  return Children;
}

// Some slots defined by Apple's cs_blobs.h are not named in MachO.h yet.
constexpr uint32_t RepresentationSlot = 6;
constexpr uint32_t DEREntitlementsSlot = 7;
constexpr uint32_t SelfLaunchConstraintSlot = 8;
constexpr uint32_t ParentLaunchConstraintSlot = 9;
constexpr uint32_t ResponsibleLaunchConstraintSlot = 10;
constexpr uint32_t LibraryConstraintSlot = 11;
constexpr uint32_t DEREntitlementsMagic = 0xfade7172;

StringRef slotName(uint32_t Slot) {
  switch (Slot) {
  case CSSLOT_INFOSLOT:
    return "Info.plist";
  case CSSLOT_REQUIREMENTS:
    return "requirements";
  case CSSLOT_RESOURCEDIR:
    return "resource directory";
  case CSSLOT_APPLICATION:
    return "application data";
  case CSSLOT_ENTITLEMENTS:
    return "XML entitlements";
  case RepresentationSlot:
    return "representation-specific data";
  case DEREntitlementsSlot:
    return "DER entitlements";
  case SelfLaunchConstraintSlot:
    return "self launch constraint";
  case ParentLaunchConstraintSlot:
    return "parent launch constraint";
  case ResponsibleLaunchConstraintSlot:
    return "responsible-process launch constraint";
  case LibraryConstraintSlot:
    return "library constraint";
  case CSSLOT_SIGNATURESLOT:
    return "CMS signature";
  case CSSLOT_IDENTIFICATIONSLOT:
    return "identification";
  case CSSLOT_TICKETSLOT:
    return "ticket";
  default:
    return "unknown";
  }
}

// MachO.h describes the fixed CodeDirectory through version 0x20400. Older
// versions can put the identifier where a newer version has header fields.
// 0x20500 adds runtime and preEncryptOffset; 0x20600 adds linkage descriptors.
constexpr size_t RuntimeOffset = sizeof(CS_CodeDirectory);
constexpr size_t PreEncryptOffset = RuntimeOffset + 4;
constexpr size_t RuntimeHeaderSize = PreEncryptOffset + 4;
constexpr size_t LinkageOffset = RuntimeHeaderSize + 4;
constexpr size_t LinkageSize = LinkageOffset + 4;
constexpr size_t LinkageHeaderSize = LinkageSize + 4;

size_t directoryHeaderSize(uint32_t Version) {
  if (Version < 0x20000 || Version > CS_SUPPORTSLINKAGE)
    return 0;
  if (Version >= CS_SUPPORTSLINKAGE)
    return LinkageHeaderSize;
  if (Version >= CS_SUPPORTSRUNTIME)
    return RuntimeHeaderSize;
  if (Version >= CS_SUPPORTSEXECSEG)
    return sizeof(CS_CodeDirectory);
  if (Version >= CS_SUPPORTSCODELIMIT64)
    return offsetof(CS_CodeDirectory, execSegBase);
  if (Version >= CS_SUPPORTSTEAMID)
    return offsetof(CS_CodeDirectory, spare3);
  if (Version >= CS_SUPPORTSSCATTER)
    return offsetof(CS_CodeDirectory, teamOffset);
  return offsetof(CS_CodeDirectory, scatterOffset);
}

unsigned digestSize(uint8_t Type) {
  switch (Type) {
  case CS_HASHTYPE_SHA1:
    return CS_SHA1_LEN;
  case CS_HASHTYPE_SHA256:
    return CS_SHA256_LEN;
  case CS_HASHTYPE_SHA256_TRUNCATED:
    return CS_SHA256_TRUNCATED_LEN;
  case CS_HASHTYPE_SHA384:
    return 48;
  case kSecCodeSignatureHashSHA512:
    return 64;
  default:
    return 0;
  }
}

// The variable-length fields have independent offsets, not a prescribed order.
// In particular, a zero in a hash must not terminate an identifier string.
class DirectoryPayload {
  StringRef Blob;
  size_t HeaderSize;
  SmallVector<std::pair<size_t, size_t>, 6> Used;

public:
  DirectoryPayload(StringRef Blob, size_t HeaderSize)
      : Blob(Blob), HeaderSize(HeaderSize) {}

  bool claim(size_t Offset, uint64_t Size) {
    if (Offset < HeaderSize || Offset > Blob.size() ||
        Size > Blob.size() - Offset)
      return false;
    if (!Size)
      return true;
    const size_t End = Offset + Size;
    for (auto [BeginUsed, EndUsed] : Used)
      if (Offset < EndUsed && BeginUsed < End)
        return false;
    Used.emplace_back(Offset, End);
    return true;
  }

  Expected<StringRef> readString(uint32_t Offset, StringRef Field) {
    const StringRef Tail = Blob.substr(Offset);
    const size_t Length = Tail.find('\0');
    if (Length == StringRef::npos || !claim(Offset, Length + 1))
      return malformed("invalid or unterminated CodeDirectory " + Field);
    return Tail.take_front(Length);
  }
};

// What the output signature does not carry over. Only a signing property is
// a reason to sign the output again: a different hash layout is not, and the
// empty blobs codesign adds to a plain ad hoc signature describe nothing.
struct Findings {
  SigningInfo Info;
  bool EmptyRequirements = false;
  bool LostProperty = false;

  void loss(const Twine &What) {
    Info.Notes.push_back(What.str());
    LostProperty = true;
  }
  void layout(const Twine &What) { Info.Notes.push_back(What.str()); }
};

Expected<StringRef> readDirectory(StringRef Blob, StringRef Name,
                                  Findings &Found) {
  if (Blob.size() < 12 || read32be(Blob.data()) != CSMAGIC_CODEDIRECTORY)
    return malformed(Name + " is not a CodeDirectory");
  const uint32_t Version =
      read32be(Blob.data() + offsetof(CS_CodeDirectory, version));
  const size_t HeaderSize = directoryHeaderSize(Version);
  if (!HeaderSize)
    return malformed("unsupported CodeDirectory version 0x" +
                     Twine::utohexstr(Version));
  if (Blob.size() < HeaderSize)
    return malformed("truncated CodeDirectory header");
  CS_CodeDirectory CD{};
  memcpy(&CD, Blob.data(), std::min(HeaderSize, sizeof(CD)));
  DirectoryPayload Payload(Blob, HeaderSize);
  auto Loss = [&](const Twine &What) { Found.loss(Name + ": " + What); };
  auto Layout = [&](const Twine &What) { Found.layout(Name + ": " + What); };

  const unsigned DigestSize = digestSize(CD.hashType);
  if (!DigestSize || CD.hashSize != DigestSize)
    return malformed(
        "unsupported hash type or invalid CodeDirectory hash size");
  const uint32_t NSpecial = read32be(&CD.nSpecialSlots);
  const uint32_t NCode = read32be(&CD.nCodeSlots);
  const uint64_t SpecialBytes = uint64_t(NSpecial) * DigestSize;
  const uint64_t CodeBytes = uint64_t(NCode) * DigestSize;
  const uint32_t HashOffset = read32be(&CD.hashOffset);
  if (HashOffset < SpecialBytes ||
      !Payload.claim(HashOffset - SpecialBytes, SpecialBytes + CodeBytes))
    return malformed("invalid CodeDirectory hash table");

  const uint32_t Scatter = read32be(&CD.scatterOffset);
  const uint64_t Limit64 = read64be(&CD.codeLimit64);
  const uint64_t Limit = Limit64 ? Limit64 : read32be(&CD.codeLimit);
  if (CD.pageSize >= 64)
    return malformed("invalid CodeDirectory page size");
  if (!Scatter) {
    const uint64_t Pages = CD.pageSize
                               ? divideCeil(Limit, uint64_t(1) << CD.pageSize)
                               : uint64_t(Limit != 0);
    if (NCode != Pages)
      return malformed(
          "CodeDirectory code slot count does not match code limit");
  } else {
    // Each CS_Scatter is 24 bytes; count == 0 terminates the vector.
    StringRef Tail = Blob.substr(Scatter);
    size_t Size = 0;
    do {
      if (Tail.size() - Size < 24)
        return malformed("unterminated CodeDirectory scatter vector");
      Size += 24;
    } while (read32be(Tail.data() + Size - 24));
    if (!Payload.claim(Scatter, Size))
      return malformed("invalid CodeDirectory scatter vector");
    Layout("dropping scatter vector");
  }
  if (Version >= CS_SUPPORTSRUNTIME) {
    if (uint32_t Off = read32be(Blob.data() + PreEncryptOffset)) {
      if (!Payload.claim(Off, CodeBytes))
        return malformed("invalid pre-encryption hash table");
      Loss("dropping pre-encryption hashes");
    }
    if (uint32_t Runtime = read32be(Blob.data() + RuntimeOffset))
      Loss("dropping runtime version 0x" + Twine::utohexstr(Runtime));
  }
  if (Version >= CS_SUPPORTSLINKAGE) {
    const uint32_t Off = read32be(Blob.data() + LinkageOffset);
    const uint32_t Size = read32be(Blob.data() + LinkageSize);
    if (Off || Size) {
      if (!Payload.claim(Off, Size))
        return malformed("invalid CodeDirectory linkage range");
      Loss("dropping linkage data");
    }
  }
  Expected<StringRef> Identifier =
      Payload.readString(read32be(&CD.identOffset), "identifier");
  if (!Identifier)
    return Identifier.takeError();
  if (uint32_t Team = read32be(&CD.teamOffset)) {
    Expected<StringRef> ID = Payload.readString(Team, "team identifier");
    if (!ID)
      return ID.takeError();
    Loss("dropping team identifier");
  }

  const uint32_t Flags = read32be(&CD.flags);
  if (!(Flags & CS_ADHOC))
    Loss("replacing a non-ad-hoc signature with an ad hoc signature");
  if (uint32_t Lost = Flags & ~OutputFlags) {
    std::string Detail =
        ("dropping signing flags 0x" + Twine::utohexstr(Lost)).str();
    if (Lost & CS_RUNTIME)
      Detail += " (hardened runtime)";
    if (Lost & CS_REQUIRE_LV)
      Detail += " (library validation)";
    Loss(Detail);
  }
  if (uint64_t Lost =
          read64be(&CD.execSegFlags) & ~uint64_t(CS_EXECSEG_MAIN_BINARY))
    Loss("dropping executable-segment flags 0x" + Twine::utohexstr(Lost));
  if (CD.platform)
    Loss("dropping signing platform " + Twine(unsigned(CD.platform)));
  if (CD.hashType != CS_HASHTYPE_SHA256)
    Layout("replacing hash type " + Twine(unsigned(CD.hashType)) +
           " with SHA-256");
  if (CD.pageSize != PageShift)
    Layout("replacing page-size exponent " + Twine(unsigned(CD.pageSize)) +
           " with 12 (4 KiB)");

  // Slot -i lies i hashes before hashOffset. Zero hashes are placeholders,
  // not evidence of e.g. entitlements or a sealed external resource file.
  uint32_t Other = 0;
  for (uint32_t I = 1; I <= NSpecial; ++I) {
    StringRef Hash =
        Blob.substr(HashOffset - uint64_t(I) * DigestSize, DigestSize);
    if (Hash.find_first_not_of('\0') == StringRef::npos)
      continue;
    if (I == CSSLOT_REQUIREMENTS && Found.EmptyRequirements)
      continue;
    if (I <= LibraryConstraintSlot)
      Loss("dropping seal for " + slotName(I) + " (special slot -" + Twine(I) +
           ")");
    else
      ++Other;
  }
  if (Other)
    Loss("dropping " + Twine(Other) + " other special-slot hashes");
  return *Identifier;
}

Error checkComponent(const Child &C) {
  const uint32_t Magic = read32be(C.Bytes.data());
  switch (C.Slot) {
  case CSSLOT_REQUIREMENTS: {
    if (Magic != CSMAGIC_REQUIREMENTS)
      break;
    auto Requirements = readChildren(C.Bytes);
    if (!Requirements)
      return Requirements.takeError();
    for (const Child &R : *Requirements)
      if (R.Bytes.size() < 12 ||
          read32be(R.Bytes.data()) != CSMAGIC_REQUIREMENT)
        return malformed("invalid requirement blob");
    return Error::success();
  }
  case CSSLOT_ENTITLEMENTS:
    if (Magic != CSMAGIC_EMBEDDED_ENTITLEMENTS)
      break;
    return Error::success();
  case DEREntitlementsSlot:
    if (Magic != DEREntitlementsMagic)
      break;
    return Error::success();
  case CSSLOT_SIGNATURESLOT:
    if (Magic != CSMAGIC_BLOBWRAPPER)
      break;
    return Error::success();
  default:
    return Error::success(); // Opaque payload; its envelope was checked.
  }
  return malformed("unexpected blob magic for " + slotName(C.Slot));
}

} // namespace

Expected<SigningInfo> readSigningInfo(StringRef Blob) {
  Expected<StringRef> Root = readBlob(Blob);
  if (!Root)
    return Root.takeError();
  Findings Found;
  SmallVector<Child, 4> Children;
  switch (read32be(Root->data())) {
  case CSMAGIC_CODEDIRECTORY:
    Children.push_back({CSSLOT_CODEDIRECTORY, *Root});
    break;
  case CSMAGIC_EMBEDDED_SIGNATURE: {
    auto Entries = readChildren(*Root);
    if (!Entries)
      return Entries.takeError();
    Children = std::move(*Entries);
    break;
  }
  default:
    return malformed("expected embedded signature or CodeDirectory");
  }
  if (Children.empty() || Children.front().Slot != CSSLOT_CODEDIRECTORY)
    return malformed("missing primary CodeDirectory");
  // Without explicit requirements codesign writes, and seals, an empty set.
  // checkComponent() validates the blob when the loop gets to it.
  for (const Child &C : Children)
    if (C.Slot == CSSLOT_REQUIREMENTS && C.Bytes.size() >= sizeof(CS_SuperBlob))
      Found.EmptyRequirements =
          read32be(C.Bytes.data()) == CSMAGIC_REQUIREMENTS &&
          !read32be(C.Bytes.data() + offsetof(CS_SuperBlob, count));
  for (const Child &C : Children) {
    const bool Primary = C.Slot == CSSLOT_CODEDIRECTORY;
    const bool Alternate = C.Slot >= CSSLOT_ALTERNATE_CODEDIRECTORIES &&
                           C.Slot < CSSLOT_ALTERNATE_CODEDIRECTORY_LIMIT;
    if (Primary || Alternate) {
      std::string Name = Primary ? "CodeDirectory"
                                 : ("alternate CodeDirectory (slot 0x" +
                                    Twine::utohexstr(C.Slot) + ")")
                                       .str();
      Expected<StringRef> ID = readDirectory(C.Bytes, Name, Found);
      if (!ID)
        return ID.takeError();
      if (Primary)
        Found.Info.Identifier = ID->str();
      else
        Found.layout("dropping " + Name);
      continue;
    }
    if (Error E = checkComponent(C))
      return E;
    // An ad hoc signature from codesign has a CMS blob without a signature.
    if ((C.Slot == CSSLOT_REQUIREMENTS && Found.EmptyRequirements) ||
        (C.Slot == CSSLOT_SIGNATURESLOT && C.Bytes.size() == 8))
      continue;
    Found.loss("dropping " + slotName(C.Slot) + " blob (slot 0x" +
               Twine::utohexstr(C.Slot) + ")");
  }
  if (Found.LostProperty)
    Found.Info.Notes.emplace_back("re-sign the output with codesign to "
                                  "restore the original signing properties");
  return std::move(Found.Info);
}

Expected<uint32_t> signatureSize(uint64_t FileOffset, StringRef Identifier) {
  if (FileOffset > UINT32_MAX || Identifier.size() > UINT32_MAX)
    return createStringError(
        errc::result_out_of_range,
        "Mach-O code signature offset or identifier exceeds 32 bits");
  const uint64_t Size = headersSize(Identifier.size()) +
                        divideCeil(FileOffset, PageSize) * HashSize;
  if (Size > UINT32_MAX)
    return createStringError(errc::result_out_of_range,
                             "Mach-O code signature size exceeds 32 bits");
  if (Identifier.contains('\0'))
    return createStringError(errc::invalid_argument,
                             "Mach-O code signature identifier contains a NUL");
  return uint32_t(Size);
}

void writeSignature(MutableArrayRef<uint8_t> File, uint32_t FileOffset,
                    StringRef Identifier, uint64_t TextFileOff,
                    uint64_t TextFileSize, bool MainExecutable) {
  MutableArrayRef<uint8_t> Sig = File.drop_front(FileOffset);
  const uint32_t Headers = headersSize(Identifier.size());
  const uint32_t Pages = divideCeil(FileOffset, PageSize);
  assert(Sig.size() == uint64_t(Headers) + Pages * HashSize);
  write32be(Sig.data(), CSMAGIC_EMBEDDED_SIGNATURE);
  write32be(Sig.data() + 4, Sig.size());
  write32be(Sig.data() + 8, 1);
  write32be(Sig.data() + sizeof(CS_SuperBlob), CSSLOT_CODEDIRECTORY);
  write32be(Sig.data() + sizeof(CS_SuperBlob) + 4, BlobHeaders);
  CS_CodeDirectory CD{};
  write32be(&CD.magic, CSMAGIC_CODEDIRECTORY);
  write32be(&CD.length, Sig.size() - BlobHeaders);
  write32be(&CD.version, CS_SUPPORTSEXECSEG);
  write32be(&CD.flags, OutputFlags);
  write32be(&CD.hashOffset, Headers - BlobHeaders);
  write32be(&CD.identOffset, sizeof(CD));
  write32be(&CD.nCodeSlots, Pages);
  write32be(&CD.codeLimit, FileOffset);
  CD.hashSize = HashSize;
  CD.hashType = CS_HASHTYPE_SHA256;
  CD.pageSize = PageShift;
  write64be(&CD.execSegBase, TextFileOff);
  write64be(&CD.execSegLimit, TextFileSize);
  write64be(&CD.execSegFlags, MainExecutable ? CS_EXECSEG_MAIN_BINARY : 0);
  memcpy(Sig.data() + BlobHeaders, &CD, sizeof(CD));
  if (!Identifier.empty())
    memcpy(Sig.data() + BlobHeaders + sizeof(CD), Identifier.data(),
           Identifier.size());

  ArrayRef<uint8_t> Remaining = File.take_front(FileOffset);
  uint8_t *Out = Sig.data() + Headers;
  while (!Remaining.empty()) {
    ArrayRef<uint8_t> Page = Remaining.take_front(PageSize);
    auto Hash = SHA256::hash(Page);
    Out = std::copy(Hash.begin(), Hash.end(), Out);
    Remaining = Remaining.drop_front(Page.size());
  }
}

} // namespace llvm::bolt::macho_writer
