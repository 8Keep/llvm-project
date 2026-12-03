//===- bolt/Core/RawCodeHandler.h - Code as instruction words ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The interface to the target for code that BOLT reads and writes as
// instruction words, without MC. When code is moved without relocations
// (CodeMovementMode::EntryRedirect), the analyses read the code of the input
// that BOLT does not disassemble in this way: the code of functions that are
// skipped and the code that a linker added. The code that leads from the
// entry of a function in the input to its new code is written in this way,
// after the new code is linked.
//
// The interface is for targets whose instructions are words of 32 bits. A
// BinaryContext of a target without an implementation has no handler.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_CORE_RAW_CODE_HANDLER_H
#define BOLT_CORE_RAW_CODE_HANDLER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include <cstdint>
#include <memory>
#include <optional>

namespace llvm {
namespace bolt {

/// Target-specific operations on instruction words. One handler is owned by
/// each BinaryContext of a target that has one. The functions take a word and
/// its address, or the bytes of code and their address, so that an analysis can
/// examine every word of an image.
class RawCodeHandler {
public:
  virtual ~RawCodeHandler() = default;

  /// The number of instructions after an instruction that sets a register to an
  /// address for which a search in the words of the code assumes that the
  /// register still has the address: findLoads() does, and so do the analyses
  /// that follow addresses themselves.
  static constexpr unsigned NumInstructionsWithAddress = 4;

  /// The kind of an instruction word, as far as the analyses distinguish kinds.
  /// Only the bits that distinguish the kinds are tested, so a word that is not
  /// a valid instruction has the kind of the instructions that share those
  /// bits.
  enum class InstKind : uint8_t {
    /// None of the kinds below.
    Other,
    /// An instruction without an effect.
    NoOp,
    /// An unconditional branch to an address in the word.
    Branch,
    /// A call to an address in the word.
    Call,
    /// A conditional branch to an address in the word.
    ConditionalBranch,
    /// A conditional branch to an address in the word with a hint for the
    /// branch predictor. BOLT does not emit such a branch.
    HintedConditionalBranch,
    /// A branch that compares two registers, or a register and a number.
    /// BOLT does not emit such a branch, and its destination is not given.
    CompareAndBranch,
    /// A branch to the address in a register.
    IndirectBranch,
    /// A call to the address in a register.
    IndirectCall,
    /// A return to the address in a register.
    Return,
    /// A call to the address in a register that checks the address first.
    AuthIndirectCall,
    /// A return to the address in the link register that checks the address
    /// first, with the stack pointer. The word names no register.
    AuthReturn,
    /// Any other word with the operation code of a call to the address in a
    /// register.
    UnknownIndirectCall,
    /// Any other word of the group of the branches, calls and returns
    /// through a register, like a branch that checks its address and the
    /// return from an exception. Also a return that checks its address with
    /// the address of an instruction, which is a word of another group and
    /// names no register.
    OtherIndirect,
    /// A system call.
    SystemCall,
    /// A call to a hypervisor or to the firmware.
    HypervisorCall,
    /// A trap that ends the execution.
    Trap,
    /// The trap of a breakpoint, after which a debugger can continue.
    DebuggerTrap,
    /// A word that is defined not to be an instruction. It ends the
    /// execution like a trap.
    Undefined,
    /// A system instruction that writes a register.
    SystemResult,
    /// An instruction that sets a register to a PC-relative address:
    /// matchAddress() gives the details.
    Address,
    /// A word of the group of the loads from a PC-relative address:
    /// matchPCRelativeLoad() gives the details.
    PCRelativeLoad,
  };

  /// The result of classify() for an instruction word.
  struct InstInfo {
    InstKind Kind = InstKind::Other;
    /// For the words of the group of the branches, calls and returns through
    /// a register (isIndirect()): bits 9:5 of the word. They are the number
    /// of the register with the address for the kinds IndirectBranch,
    /// IndirectCall, Return and AuthIndirectCall, and the field is
    /// meaningful only for these. A word of the kind OtherIndirect or
    /// UnknownIndirectCall does not always name a register there: the bits
    /// of eret are 31. The field is 0 for a word that is classified without
    /// the bits: of the kind AuthReturn, or a retaasppc or retabsppc with a
    /// label.
    uint8_t Reg = 0;
    /// False if the word was classified with a register (classify(Word,
    /// Reg)) and the instruction is known not to read or write it.
    bool MayUseQueriedReg = true;
    /// For the branches and the call to an address in the word: the distance
    /// from the instruction to the address, in bytes.
    int32_t Displacement = 0;

    /// Return the address that an instruction at \p PC branches to or calls,
    /// if the address is in the word.
    std::optional<uint64_t> getDirectTarget(uint64_t PC) const {
      switch (Kind) {
      case InstKind::Branch:
      case InstKind::Call:
      case InstKind::ConditionalBranch:
      case InstKind::HintedConditionalBranch:
        return PC + static_cast<uint64_t>(static_cast<int64_t>(Displacement));
      default:
        return std::nullopt;
      }
    }

    /// Return true for a conditional branch to an address in the word.
    bool isConditionalBranch() const {
      return Kind == InstKind::ConditionalBranch ||
             Kind == InstKind::HintedConditionalBranch;
    }

    /// Return true for a word of the group of the branches, calls and
    /// returns through a register, and for a return that checks its address
    /// with the address of an instruction.
    bool isIndirect() const {
      return Kind == InstKind::IndirectBranch ||
             Kind == InstKind::IndirectCall || Kind == InstKind::Return ||
             Kind == InstKind::AuthIndirectCall ||
             Kind == InstKind::AuthReturn ||
             Kind == InstKind::UnknownIndirectCall ||
             Kind == InstKind::OtherIndirect;
    }

    /// Return true for a word with the operation code of a call to the address
    /// in a register.
    bool hasIndirectCallOpcode() const {
      return Kind == InstKind::IndirectCall ||
             Kind == InstKind::AuthIndirectCall ||
             Kind == InstKind::UnknownIndirectCall;
    }

    /// Return true for a call to an address in the word or to the address in a
    /// register.
    bool isCall() const {
      return Kind == InstKind::Call || Kind == InstKind::IndirectCall ||
             Kind == InstKind::AuthIndirectCall;
    }

    /// Return true for a trap that ends the execution.
    bool isTrap() const {
      return Kind == InstKind::Trap || Kind == InstKind::Undefined;
    }

    /// Return true for an instruction after which execution does not
    /// continue with the next instruction: an unconditional branch, a
    /// branch or a return to the address in a register, a return that
    /// checks the address first, and a trap. For OtherIndirect this is not
    /// known, and the result is false.
    bool isEndOfExecution() const {
      return Kind == InstKind::Return || Kind == InstKind::AuthReturn ||
             Kind == InstKind::IndirectBranch || Kind == InstKind::Branch ||
             isTrap();
    }

    /// Return true for an instruction that can continue somewhere else than
    /// with the next instruction, or not at all.
    bool isControlTransfer() const {
      return Kind == InstKind::Branch || Kind == InstKind::Call ||
             isConditionalBranch() || Kind == InstKind::CompareAndBranch ||
             isIndirect() || isTrap();
    }
  };

  /// Return what the instruction word \p Word does.
  virtual InstInfo classify(uint32_t Word) const = 0;

  /// Return what the instruction word \p Word does, and set
  /// InstInfo::MayUseQueriedReg if the instruction can read or write the
  /// register with the number \p Reg in instruction words. It can if the word
  /// names the register, or if it is an instruction that uses registers without
  /// naming them. An analysis that follows one register decodes only these
  /// words.
  virtual InstInfo classify(uint32_t Word, unsigned Reg) const = 0;

  /// Return true if the instruction \p Word makes the instruction that follows
  /// it, \p Next, read the register that a stub for a far branch changes
  /// (MCPlusBuilder::getFarStubReg()), although neither word names the
  /// register. Without \p Next, return true if it does so for some instruction.
  /// What such a pair does with other registers is not reported.
  virtual bool readsFarStubRegWithNext(uint32_t Word,
                                       std::optional<uint32_t> Next) const {
    return false;
  }

  /// A register that can hold an address is identified by its number in
  /// instruction words. NoRegister stands for an operand that is not such a
  /// register: one that always reads as zero, or the stack pointer.
  static constexpr uint8_t NoRegister = 0xff;

  /// An instruction that sets a register to a PC-relative address.
  struct AddressInfo {
    /// The register, or NoRegister.
    uint8_t Reg;
    /// The address, or the first address of its page.
    uint64_t Value;
    /// 1 if Value is the address. Otherwise the instruction sets the
    /// register to the first address of a page, for an instruction that
    /// follows to add the rest: the size of the page.
    uint64_t Size;

    bool isPage() const { return Size != 1; }
  };

  /// If the instruction \p Word at \p PC sets a register to a PC-relative
  /// address (InstKind::Address), return the register and the address.
  virtual std::optional<AddressInfo> matchAddress(uint32_t Word,
                                                  uint64_t PC) const = 0;

  /// An instruction that sets the register Rd to the sum of the register Rn
  /// and the number Imm. A register can be NoRegister.
  struct AddImmediate {
    uint8_t Rd;
    uint8_t Rn;
    uint64_t Imm;
    /// True if the instruction has the number in units of the size of a
    /// page. The instruction that adds the rest of an address to the
    /// address of its page has the number as it is.
    bool IsShifted;
  };

  /// If the instruction \p Word adds a number to a register that can hold
  /// an address, return the registers and the number.
  virtual std::optional<AddImmediate>
  matchAddImmediate(uint32_t Word) const = 0;

  /// If the code at \p PC is a branch to an address that it computes into a
  /// register, like the code that a linker inserts for a branch that does
  /// not reach its target, return the address. \p Code has the bytes of the
  /// input from \p PC on.
  virtual std::optional<uint64_t> matchThunk(ArrayRef<uint8_t> Code,
                                             uint64_t PC) const = 0;

  /// A word of the group of the loads from a PC-relative address.
  struct PCRelativeLoad {
    /// The kind of the destination of the load.
    enum class DestKind : uint8_t {
      /// A register that can hold an address.
      AddressRegister,
      /// The register that always reads as zero: the value is not kept.
      ZeroRegister,
      /// A register that cannot hold an address, like the ones for
      /// floating-point numbers.
      DataRegister,
      /// Nothing: the instruction is a hint to the processor that the code is
      /// going to use the memory.
      None,
      /// The word is not an instruction.
      Undefined,
    };
    DestKind Dest;
    /// The address of the first byte.
    uint64_t Address;
    /// The number of bytes: 0 for DestKind::None. For DestKind::Undefined it is
    /// the number that the size bits of the word stand for, which is not the
    /// size of a load.
    uint64_t Size;
  };

  /// If \p Word at \p PC is of the group of the loads from a PC-relative
  /// address (InstKind::PCRelativeLoad), return what it loads and from where.
  virtual std::optional<PCRelativeLoad>
  matchPCRelativeLoad(uint32_t Word, uint64_t PC) const = 0;

  /// Return the range of such a load: its address is at most this number of
  /// bytes before the instruction, or less than this number of bytes after it.
  virtual uint64_t getPCRelativeLoadRange() const = 0;

  /// Return true if \p Word is a load or a store at an address that is the
  /// sum of two registers.
  virtual bool hasRegisterOffset(uint32_t Word) const = 0;

  /// Bytes that a load in the code appears to read.
  struct LoadedBytes {
    /// The address of the first byte.
    uint64_t Address;
    /// The number of bytes.
    uint64_t Size;
    /// Set if the address of the load also depends on a value that is not known
    /// from the code, like an index in a register or a register that steps
    /// through memory: the load can be an access to the elements of a table.
    /// This is the address that the code has for the table, which is not always
    /// its start, and Address and Size are the element there. Where the table
    /// ends is not known.
    std::optional<uint64_t> Table;
  };

  /// Find the loads from memory that the code \p Code at \p Address appears to
  /// perform at addresses that its instructions form, and append them to \p
  /// Loads in instruction order.
  ///
  /// The caller looks for the bytes of code sections that a program reads
  /// as data (constants between functions, tables, instructions that are
  /// compared or copied) in code that it does not disassemble. The target
  /// reports a load
  /// - from a PC-relative address, and
  /// - through a register that instructions shortly before the load set to a
  ///   PC-relative address, in one step or in several, the way the compilers
  ///   of the target form the address of data. The target chooses how far
  ///   back and through which instructions it follows a register.
  ///
  /// The result can have loads that the program never performs: bytes that are
  /// not instructions can look like instructions, a register can have another
  /// value at a load than the address that was last put into it, and a target
  /// can count instructions that write memory as loads. Such a load only keeps
  /// the caller from changing the bytes. The result does not have every load of
  /// the program: a load whose address the target does not follow is not
  /// reported.
  virtual void findLoads(ArrayRef<uint8_t> Code, uint64_t Address,
                         SmallVectorImpl<LoadedBytes> &Loads) const = 0;

  /// Find the loads in the code \p TargetCode at \p TargetAddress through the
  /// addresses that the code \p BranchCode at \p BranchCodeAddress leaves in
  /// registers, and append them to \p Loads. \p BranchCode ends with a branch
  /// to an address in its word, and \p TargetCode is the code at that address:
  /// it is executed after \p BranchCode if the branch is taken.
  ///
  /// The loads are the ones that findLoads() reports for the two pieces as one
  /// piece of code, without the loads in \p BranchCode. As in findLoads(), an
  /// instruction that gives a register another value does not make the handler
  /// forget the address that the register had: a branch can skip the
  /// instruction, and the value can be the address again. An address that the
  /// target follows into the register replaces the one that the register had,
  /// and an address expires with its age.
  virtual void
  findLoadsAcrossBranch(ArrayRef<uint8_t> BranchCode,
                        uint64_t BranchCodeAddress,
                        ArrayRef<uint8_t> TargetCode, uint64_t TargetAddress,
                        SmallVectorImpl<LoadedBytes> &Loads) const = 0;

  /// The padding at the end of code: bytes that assemblers and linkers fill
  /// the space between the code of a function and the next function with,
  /// which is never executed.
  struct Padding {
    /// The number of bytes at the end of the code that are zeros or
    /// instructions without an effect.
    uint64_t Size;
    /// The number of bytes of them that are zeros and the last bytes of the
    /// code.
    uint64_t NumZeroBytes;
  };

  /// Return the padding at the end of \p Code: the instructions and the
  /// zeros that end where the code ends.
  virtual Padding getTrailingPadding(ArrayRef<uint8_t> Code) const = 0;

  /// The largest distances in bytes of a branch to an address in the word
  /// (encodeBranch()), backward and forward.
  struct BranchRange {
    uint64_t Backward;
    uint64_t Forward;
  };

  virtual BranchRange getBranchRange() const = 0;

  /// Return the instruction at \p From that branches to \p To. No result
  /// if an address is not a multiple of 4 or the distance is not in the
  /// range of the branch; a distance across the end of the address space is
  /// not accepted.
  virtual std::optional<uint32_t> encodeBranch(uint64_t From,
                                               uint64_t To) const = 0;

  /// The sizes and the ranges of the code that leads from the entry of a
  /// function in the input to new code that a branch at the entry does not
  /// reach (see bolt/Passes/EntryRedirect.h): a branch island, which the branch
  /// at the entry reaches, and a landing, which reaches the new code with a
  /// branch.
  struct RedirectLayout {
    /// The sizes of an island and of a landing in bytes.
    uint64_t IslandSize;
    uint64_t LandingSize;
    /// The number of bytes that an island subtracts from the stack pointer and
    /// a landing adds to it. From the instruction of an island that follows the
    /// subtraction to the first instruction of a landing, the stack pointer is
    /// this much below the caller's.
    uint64_t StackAdjustment;
    /// The offset in a landing of its branch to the new code.
    uint64_t LandingBranchOffset;
    /// An island has the address of its landing as the number of pages
    /// between the page of one of its instructions and the page of the
    /// landing, and the rest of the address. The size of a page in bytes,
    /// the offset of that instruction in the island, and the largest
    /// numbers of pages, backward and forward.
    uint64_t PageSize;
    uint64_t IslandPageOffset;
    uint64_t PagesBackward;
    uint64_t PagesForward;
  };

  virtual const RedirectLayout &getRedirectLayout() const = 0;

  /// Return the instructions of the island at \p Island that continues at
  /// \p Landing. No result if an address is not a multiple of 4 or the
  /// landing is not in the range of the island.
  virtual std::optional<SmallVector<uint32_t, 4>>
  encodeIsland(uint64_t Island, uint64_t Landing) const = 0;

  /// Return the instructions of the landing at \p Landing that continues
  /// at \p Copy. No result if an address is not a multiple of 4 or the new
  /// code is not in the range of the branch of the landing.
  virtual std::optional<SmallVector<uint32_t, 2>>
  encodeLanding(uint64_t Landing, uint64_t Copy) const = 0;
};

std::unique_ptr<RawCodeHandler> createAArch64RawCodeHandler();

} // namespace bolt
} // namespace llvm

#endif
