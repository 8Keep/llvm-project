//===- bolt/unittests/AArch64TestImage.h ------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// An AArch64 image for tests of the analyses that read the code of an input:
// instruction words and data at chosen addresses. The image is written as a
// small ELF file, so that BOLT sees its sections as sections of an input file.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_UNITTESTS_AARCH64_TEST_IMAGE_H
#define BOLT_UNITTESTS_AARCH64_TEST_IMAGE_H

#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Rewrite/RewriteInstance.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/ObjectYAML/yaml2obj.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <memory>
#include <string>
#include <vector>

namespace llvm {
namespace bolt {

/// Encodings of the instructions that the tests use.
namespace a64 {
inline uint32_t nop() { return 0xd503201f; }
inline uint32_t ret() { return 0xd65f03c0; }
inline uint32_t retReg(unsigned Reg) { return 0xd65f0000 | (Reg << 5); }
inline uint32_t retaa() { return 0xd65f0bff; }
inline uint32_t retab() { return 0xd65f0fff; }
inline uint32_t br(unsigned Reg) { return 0xd61f0000 | (Reg << 5); }
inline uint32_t blr(unsigned Reg) { return 0xd63f0000 | (Reg << 5); }
inline uint32_t brk(unsigned Imm) { return 0xd4200000 | (Imm << 5); }
inline uint32_t udf(unsigned Imm = 0) { return Imm & 0xffff; }
inline uint32_t svc(unsigned Imm = 0x80) { return 0xd4000001 | (Imm << 5); }
inline uint32_t b(uint64_t From, uint64_t To) {
  return 0x14000000 | (((To - From) >> 2) & 0x03ffffff);
}
inline uint32_t bl(uint64_t From, uint64_t To) {
  return 0x94000000 | (((To - From) >> 2) & 0x03ffffff);
}
/// b.cond with the condition \p Cond (0: eq, 1: ne).
inline uint32_t bcond(uint64_t From, uint64_t To, unsigned Cond = 0) {
  return 0x54000000 | ((((To - From) >> 2) & 0x7ffff) << 5) | Cond;
}
inline uint32_t cbz(unsigned Reg, uint64_t From, uint64_t To) {
  return 0xb4000000 | ((((To - From) >> 2) & 0x7ffff) << 5) | Reg;
}
inline uint32_t tbz(unsigned Reg, unsigned Bit, uint64_t From, uint64_t To) {
  return 0x36000000 | (Bit << 19) | ((((To - From) >> 2) & 0x3fff) << 5) | Reg;
}
inline uint32_t adrp(unsigned Reg, uint64_t From, uint64_t To) {
  const uint64_t Pages = (To >> 12) - (From >> 12);
  return 0x90000000 | ((Pages & 3) << 29) | (((Pages >> 2) & 0x7ffff) << 5) |
         Reg;
}
inline uint32_t adr(unsigned Reg, uint64_t From, uint64_t To) {
  const uint64_t Offset = To - From;
  return 0x10000000 | ((Offset & 3) << 29) | (((Offset >> 2) & 0x7ffff) << 5) |
         Reg;
}
/// add Rd, Rn, #Imm (64 bits).
inline uint32_t addImm(unsigned Rd, unsigned Rn, unsigned Imm) {
  return 0x91000000 | (Imm << 10) | (Rn << 5) | Rd;
}
/// ldr Rt, [Rn, #Offset] (64 bits, Offset a multiple of 8).
inline uint32_t ldr(unsigned Rt, unsigned Rn, unsigned Offset = 0) {
  return 0xf9400000 | ((Offset / 8) << 10) | (Rn << 5) | Rt;
}
/// mov Rd, Rm (64 bits).
inline uint32_t mov(unsigned Rd, unsigned Rm) {
  return 0xaa0003e0 | (Rm << 16) | Rd;
}
/// mov Rd, #Imm (64 bits, Imm below 65536).
inline uint32_t movImm(unsigned Rd, unsigned Imm) {
  return 0xd2800000 | (Imm << 5) | Rd;
}
/// add Rd, Rn, Rm (64 bits).
inline uint32_t addReg(unsigned Rd, unsigned Rn, unsigned Rm) {
  return 0x8b000000 | (Rm << 16) | (Rn << 5) | Rd;
}
/// ldr Rt, [Rn, Rm, lsl #3] (64 bits).
inline uint32_t ldrIndexed(unsigned Rt, unsigned Rn, unsigned Rm) {
  return 0xf8607800 | (Rm << 16) | (Rn << 5) | Rt;
}
/// ldrb Rt, [Rn, Rm] (the low 32 bits of Rt).
inline uint32_t ldrbIndexed(unsigned Rt, unsigned Rn, unsigned Rm) {
  return 0x38606800 | (Rm << 16) | (Rn << 5) | Rt;
}
/// add Rd, Rn, Rm, lsl #Shift (64 bits).
inline uint32_t addShifted(unsigned Rd, unsigned Rn, unsigned Rm,
                           unsigned Shift) {
  return 0x8b000000 | (Rm << 16) | (Shift << 10) | (Rn << 5) | Rd;
}
/// The field of a PC-relative load.
inline uint32_t literalField(uint64_t From, uint64_t To) {
  return (((To - From) >> 2) & 0x7ffff) << 5;
}
/// ldr Rt, Label: 8 bytes, or 4 bytes into the low half of Rt.
inline uint32_t ldrLiteral(unsigned Rt, uint64_t From, uint64_t To,
                           unsigned Size = 8) {
  return (Size == 8 ? 0x58000000 : 0x18000000) | literalField(From, To) | Rt;
}
/// ldrsw Rt, Label.
inline uint32_t ldrswLiteral(unsigned Rt, uint64_t From, uint64_t To) {
  return 0x98000000 | literalField(From, To) | Rt;
}
/// prfm pldl1keep, Label.
inline uint32_t prfmLiteral(uint64_t From, uint64_t To) {
  return 0xd8000000 | literalField(From, To);
}
/// ldr of 4, 8 or 16 bytes at Label into the vector register Vt.
inline uint32_t ldrLiteralVector(unsigned Vt, uint64_t From, uint64_t To,
                                 unsigned Size) {
  const uint32_t Opc = Size == 4 ? 0 : Size == 8 ? 1 : 2;
  return 0x1c000000 | (Opc << 30) | literalField(From, To) | Vt;
}
/// str Rt, [Rn, #Offset] (64 bits, Offset a multiple of 8).
inline uint32_t str(unsigned Rt, unsigned Rn, unsigned Offset = 0) {
  return 0xf9000000 | ((Offset / 8) << 10) | (Rn << 5) | Rt;
}
/// ldrb Rt, [Rn, #Offset].
inline uint32_t ldrb(unsigned Rt, unsigned Rn, unsigned Offset = 0) {
  return 0x39400000 | (Offset << 10) | (Rn << 5) | Rt;
}
/// ldur Rt, [Rn, #Offset] (64 bits, Offset from -256 to 255).
inline uint32_t ldur(unsigned Rt, unsigned Rn, int Offset) {
  return 0xf8400000 | ((static_cast<unsigned>(Offset) & 0x1ff) << 12) |
         (Rn << 5) | Rt;
}
/// ldr Rt, [Rn], #Offset (64 bits, Offset from -256 to 255).
inline uint32_t ldrPostIndex(unsigned Rt, unsigned Rn, int Offset) {
  return 0xf8400400 | ((static_cast<unsigned>(Offset) & 0x1ff) << 12) |
         (Rn << 5) | Rt;
}
/// ldp Rt, Rt2, [Rn, #Offset] (64 bits, Offset a multiple of 8).
inline uint32_t ldp(unsigned Rt, unsigned Rt2, unsigned Rn, int Offset = 0) {
  return 0xa9400000 | ((static_cast<unsigned>(Offset / 8) & 0x7f) << 15) |
         (Rt2 << 10) | (Rn << 5) | Rt;
}
/// ldxr Rt, [Rn] (64 bits).
inline uint32_t ldxr(unsigned Rt, unsigned Rn) {
  return 0xc85f7c00 | (Rn << 5) | Rt;
}
/// ld1 {Vt.16b}, [Rn].
inline uint32_t ld1(unsigned Vt, unsigned Rn) {
  return 0x4c407000 | (Rn << 5) | Vt;
}
/// cmp Rn, #Imm (64 bits).
inline uint32_t cmpImm(unsigned Rn, unsigned Imm) {
  return 0xf100001f | (Imm << 10) | (Rn << 5);
}
/// The condition "unsigned higher" of bcond().
constexpr unsigned CondHI = 8;
} // namespace a64

class AArch64TestImage {
public:
  enum class SectionKind { Code, Constants, Data };

  /// A section of the image: instruction words or bytes from an address on.
  class Section {
  public:
    Section(std::string Name, uint64_t Address, SectionKind Kind)
        : Name(std::move(Name)), Address(Address), Kind(Kind) {}

    /// The address of the next byte.
    uint64_t here() const { return Address + Bytes.size(); }

    /// Append a word and return its address.
    uint64_t emit(uint32_t Word) {
      char Buffer[4];
      support::endian::write32le(Buffer, Word);
      Bytes.append(Buffer, 4);
      return here() - 4;
    }

    /// Append words and return the address of the first one.
    uint64_t emit(std::initializer_list<uint32_t> List) {
      const uint64_t First = here();
      for (uint32_t Word : List)
        emit(Word);
      return First;
    }

    /// Append bytes and return the address of the first one.
    uint64_t emitBytes(std::initializer_list<uint8_t> List) {
      const uint64_t First = here();
      for (uint8_t Byte : List)
        Bytes.push_back(static_cast<char>(Byte));
      return First;
    }

    std::string Name;
    uint64_t Address;
    SectionKind Kind;
    std::string Bytes;
  };

  /// Add a section that starts at \p Address.
  Section &addSection(StringRef Name, uint64_t Address,
                      SectionKind Kind = SectionKind::Code) {
    assert(!BC && "the image is complete");
    Sections.push_back(std::make_unique<Section>(Name.str(), Address, Kind));
    return *Sections.back();
  }

  /// Write the sections that were added as an ELF file and create a
  /// BinaryContext that has them as the sections of its input and that
  /// prints to \p OS. Return false (with a test failure) if that is not
  /// possible.
  bool create(raw_ostream &OS = llvm::outs()) {
    initializeTargets();
    std::string YAML = "--- !ELF\n"
                       "FileHeader:\n"
                       "  Class: ELFCLASS64\n"
                       "  Data: ELFDATA2LSB\n"
                       "  Type: ET_EXEC\n"
                       "  Machine: EM_AARCH64\n"
                       "Sections:\n";
    for (const std::unique_ptr<Section> &S : Sections) {
      const char *Flags =
          S->Kind == SectionKind::Code        ? "[ SHF_ALLOC, SHF_EXECINSTR ]"
          : S->Kind == SectionKind::Constants ? "[ SHF_ALLOC ]"
                                              : "[ SHF_ALLOC, SHF_WRITE ]";
      YAML += "  - Name: " + S->Name +
              "\n"
              "    Type: SHT_PROGBITS\n"
              "    Flags: " +
              Flags +
              "\n"
              "    Address: 0x" +
              utohexstr(S->Address) +
              "\n"
              "    AddressAlign: 4\n"
              "    Content: \"" +
              toHex(S->Bytes) + "\"\n";
    }
    YAML += "...\n";

    raw_svector_ostream FileOS(File);
    yaml::Input Input(YAML);
    std::string Messages;
    if (!yaml::convertYAML(Input, FileOS, [&](const Twine &Message) {
          Messages += Message.str() + "\n";
        })) {
      ADD_FAILURE() << "cannot write the test image: " << Messages;
      return false;
    }
    Expected<std::unique_ptr<object::ObjectFile>> ObjOrErr =
        object::ObjectFile::createObjectFile(
            MemoryBufferRef(StringRef(File.data(), File.size()), "image"));
    if (!ObjOrErr) {
      ADD_FAILURE() << "cannot read the test image: "
                    << toString(ObjOrErr.takeError());
      return false;
    }
    ObjFile = std::move(*ObjOrErr);

    const Triple TheTriple("aarch64-unknown-linux-gnu");
    Expected<std::unique_ptr<BinaryContext>> BCOrErr =
        BinaryContext::createBinaryContext(
            TheTriple, TheTriple, std::make_shared<orc::SymbolStringPool>(),
            ObjFile->getFileName(), /*Features=*/nullptr, /*IsPIC=*/true,
            DWARFContext::create(*ObjFile), {OS, llvm::errs()});
    if (!BCOrErr) {
      ADD_FAILURE() << "cannot create a BinaryContext: "
                    << toString(BCOrErr.takeError());
      return false;
    }
    BC = std::move(*BCOrErr);
    BC->initializeRawCodeHandler(createRawCodeHandler(TheTriple.getArch()));
    BC->initializeTarget(std::unique_ptr<MCPlusBuilder>(
        createMCPlusBuilder(TheTriple.getArch(), BC->MIA.get(), BC->MII.get(),
                            BC->MRI.get(), BC->STI.get())));
    for (const object::SectionRef &S : ObjFile->sections()) {
      Expected<StringRef> Name = S.getName();
      if (!Name) {
        consumeError(Name.takeError());
        continue;
      }
      if (S.getSize() && object::ELFSectionRef(S).getFlags() & ELF::SHF_ALLOC)
        BC->registerSection(S);
    }
    return true;
  }

  BinaryContext &getBC() { return *BC; }

  /// Tell BOLT that a function of \p NumWords instructions starts at
  /// \p Address. What follows the function starts right after it.
  BinaryFunction &addFunction(StringRef Name, uint64_t Address,
                              uint64_t NumWords) {
    ErrorOr<BinarySection &> S = BC->getSectionForAddress(Address);
    assert(S && "the function has to be in a section of the image");
    BinaryFunction *Function =
        BC->createBinaryFunction(Name.str(), *S, Address, 4 * NumWords);
    Function->setMaxSize(4 * NumWords);
    return *Function;
  }

  /// Give the address a name, like the name of a symbol of the input.
  MCSymbol *addName(StringRef Name, uint64_t Address, uint64_t Size) {
    return BC->registerNameAtAddress(Name, Address, Size, /*Alignment=*/4);
  }

private:
  static void initializeTargets() {
#define BOLT_TARGET(target)                                                    \
  LLVMInitialize##target##TargetInfo();                                        \
  LLVMInitialize##target##TargetMC();                                          \
  LLVMInitialize##target##AsmParser();                                         \
  LLVMInitialize##target##Disassembler();                                      \
  LLVMInitialize##target##Target();                                            \
  LLVMInitialize##target##AsmPrinter();

#include "bolt/Core/TargetConfig.def"
  }

  std::vector<std::unique_ptr<Section>> Sections;
  SmallString<0> File;
  std::unique_ptr<object::ObjectFile> ObjFile;
  std::unique_ptr<BinaryContext> BC;
};

} // namespace bolt
} // namespace llvm

#endif
