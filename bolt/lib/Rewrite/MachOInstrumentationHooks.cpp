//===- MachOInstrumentationHooks.cpp - Mach-O startup hook ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MachOInstrumentationHooks.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/MathExtras.h"
#include <cassert>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::macho_hooks;

//===----------------------------------------------------------------------===//
// The startup stub
//===----------------------------------------------------------------------===//

namespace {

/// Size that is reserved for the stub. The stub has 21 instructions, and two
/// more for each of its three calls that a direct branch does not reach.
constexpr uint32_t StubSize = 224;

// The frame of the stub:
//   sp + 88  x30, the return address to dyld
//   sp + 80  x29; x29 points here while the stub has its frame
//   sp + 72  not used
//   sp + 64  x8
//   sp +  0  x0 - x7, later the result of the original entry
constexpr uint32_t FrameSize = 96;
constexpr uint32_t FrameRecordOffset = 80;

// Compact unwind encodings: a frame record that x29 points to, and no frame
// record with the return address in x30 and a stack of the given size.
constexpr uint32_t UnwindFrame = 0x04000000;
constexpr uint32_t UnwindNoStack = 0x02000000;
constexpr uint32_t getUnwindStack(uint32_t Size) {
  return UnwindNoStack | (Size / 16) << 12;
}

enum Register : unsigned { X0 = 0, X8 = 8, X16 = 16, FP = 29, LR, SP };

constexpr uint32_t BrkInstruction = 0xd4200020;

/// Addresses are in the lower half of the address space. The distance of two
/// of them is then a signed number of 64 bits, and the end of a range is not
/// before its start.
constexpr uint64_t AddressLimit = 1ULL << 63;

/// Return true if [Address, Address + Size) is a range of such addresses that
/// does not start at 0.
bool isAddressRange(uint64_t Address, uint64_t Size) {
  return Address != 0 && Address < AddressLimit &&
         AddressLimit - Address >= Size;
}

/// Return true if two such ranges have an address in common.
bool overlaps(uint64_t Address, uint64_t Size, uint64_t OtherAddress,
              uint64_t OtherSize) {
  return Address < OtherAddress + OtherSize && OtherAddress < Address + Size;
}

/// Encodes the instructions of the startup stub at their final address.
class StubAssembler {
  const uint64_t Address;
  /// A description of the code, for messages.
  const StringRef Name;
  SmallVector<uint32_t, StubSize / 4> Code;
  SmallVector<StubUnwindRange, 12> Unwind;
  std::string Failure;

  uint64_t pc() const { return Address + 4 * Code.size(); }

  void emit(uint32_t Instruction) { Code.push_back(Instruction); }

  static uint32_t getPairOffset(uint32_t Offset) {
    assert(Offset % 8 == 0 && Offset < 512 && "invalid offset of a pair");
    return (Offset / 8) << 15;
  }

  static uint32_t getOffset(uint32_t Offset) {
    assert(Offset % 8 == 0 && Offset < 32768 && "invalid offset");
    return (Offset / 8) << 10;
  }

  /// adrp Rd, Target
  void adrp(unsigned Rd, uint64_t Target, StringRef TargetName) {
    int64_t Offset = (Target & ~0xfffULL) - (pc() & ~0xfffULL);
    if (!isInt<33>(Offset)) {
      if (Failure.empty())
        Failure = (TargetName + " at 0x" + Twine::utohexstr(Target) +
                   " is not within 4 GiB of " + Name + " at 0x" +
                   Twine::utohexstr(Address))
                      .str();
      Offset = 0;
    }
    const uint32_t Pages = uint32_t(Offset >> 12) & 0x1fffff;
    emit(0x90000000 | (Pages & 3) << 29 | (Pages >> 2) << 5 | Rd);
  }

public:
  StubAssembler(uint64_t Address, StringRef Name)
      : Address(Address), Name(Name) {}

  /// Start the range of code that has the unwind state \p Encoding.
  void setUnwindState(uint32_t Encoding) {
    const uint32_t Offset = 4 * Code.size();
    if (!Unwind.empty()) {
      if (Unwind.back().Encoding == Encoding)
        return;
      Unwind.back().End = Offset;
    }
    Unwind.push_back({Offset, Offset, Encoding});
  }

  /// add Rd, Rn, #Value, where either register can be sp
  void add(unsigned Rd, unsigned Rn, uint32_t Value) {
    assert(Value < 4096 && "invalid immediate");
    emit(0x91000000 | Value << 10 | Rn << 5 | Rd);
  }

  /// sub Rd, Rn, #Value, where either register can be sp
  void sub(unsigned Rd, unsigned Rn, uint32_t Value) {
    assert(Value < 4096 && "invalid immediate");
    emit(0xd1000000 | Value << 10 | Rn << 5 | Rd);
  }

  /// stp Rt, Rt2, [sp, #Offset]
  void storePair(unsigned Rt, unsigned Rt2, uint32_t Offset) {
    emit(0xa9000000 | getPairOffset(Offset) | Rt2 << 10 | SP << 5 | Rt);
  }

  /// ldp Rt, Rt2, [sp, #Offset]
  void loadPair(unsigned Rt, unsigned Rt2, uint32_t Offset) {
    emit(0xa9400000 | getPairOffset(Offset) | Rt2 << 10 | SP << 5 | Rt);
  }

  /// str Rt, [sp, #Offset]
  void store(unsigned Rt, uint32_t Offset) {
    emit(0xf9000000 | getOffset(Offset) | SP << 5 | Rt);
  }

  /// ldr Rt, [sp, #Offset]
  void load(unsigned Rt, uint32_t Offset) {
    emit(0xf9400000 | getOffset(Offset) | SP << 5 | Rt);
  }

  /// Set \p Rd to the address \p Target.
  void setAddress(unsigned Rd, uint64_t Target, StringRef Name) {
    adrp(Rd, Target, Name);
    if (Target & 0xfff)
      add(Rd, Rd, Target & 0xfff);
  }

  /// Call the code at \p Target, or branch to it without changing x30.
  void branch(uint64_t Target, bool IsCall, StringRef Name) {
    const int64_t Offset = Target - pc();
    if (isInt<28>(Offset)) {
      emit((IsCall ? 0x94000000 : 0x14000000) |
           (uint32_t(Offset >> 2) & 0x03ffffff));
      return;
    }
    setAddress(X16, Target, Name);
    branchToRegister(X16, IsCall);
  }

  void call(uint64_t Target, StringRef Name) { branch(Target, true, Name); }

  /// blr Rn, or br Rn
  void branchToRegister(unsigned Rn, bool IsCall) {
    emit((IsCall ? 0xd63f0000 : 0xd61f0000) | Rn << 5);
  }

  /// ret
  void ret() { emit(0xd65f03c0); }

  /// Return the code, followed by brk instructions up to \p Size bytes, and its
  /// description. \p T is StartupStub.
  template <typename T> Expected<T> finish(uint32_t Size) {
    if (!Failure.empty())
      return createStringError(errc::result_out_of_range, Failure);
    T Result;
    Result.CodeSize = 4 * Code.size();
    if (Result.CodeSize > Size)
      return createStringError(errc::invalid_argument,
                               Name + " does not fit its size");
    Unwind.back().End = Result.CodeSize;
    Result.Unwind.assign(Unwind.begin(), Unwind.end());
    Code.resize(Size / 4, BrkInstruction);
    Result.Bytes.resize(Size);
    for (size_t I = 0; I < Code.size(); ++I)
      support::endian::write32le(Result.Bytes.data() + 4 * I, Code[I]);
    return Result;
  }
};

} // namespace

uint64_t macho_hooks::getStartupStubSize() { return StubSize; }

uint32_t macho_hooks::getStartupStubFrameEncoding() { return UnwindFrame; }

Expected<StartupStub>
macho_hooks::buildStartupStub(const StartupStubAddresses &Addresses) {
  const StartupStubAddresses &A = Addresses;
  auto checkCode = [&](uint64_t Address, StringRef Name) -> Error {
    if (!isAddressRange(Address, 4) || Address % 4)
      return createStringError(errc::invalid_argument,
                               "invalid address of " + Name + ": 0x" +
                                   Twine::utohexstr(Address));
    if (overlaps(Address, 4, A.Stub, StubSize))
      return createStringError(errc::invalid_argument,
                               Name + " is inside the startup stub");
    return Error::success();
  };
  if (!isAddressRange(A.Stub, StubSize) || A.Stub % 4)
    return createStringError(errc::invalid_argument,
                             "invalid address of the startup stub: 0x" +
                                 Twine::utohexstr(A.Stub));
  if (Error E = checkCode(A.Main, "the original entry"))
    return std::move(E);
  if (Error E = checkCode(A.Setup, "the setup routine"))
    return std::move(E);
  if (Error E = checkCode(A.Fini, "the exit routine"))
    return std::move(E);
  StubAssembler Asm(A.Stub, "the startup stub");

  auto restoreArguments = [&]() {
    Asm.loadPair(X0, X0 + 1, 0);
    Asm.loadPair(X0 + 2, X0 + 3, 16);
    Asm.loadPair(X0 + 4, X0 + 5, 32);
    Asm.loadPair(X0 + 6, X0 + 7, 48);
    Asm.load(X8, 64);
  };
  auto removeFrame = [&]() {
    Asm.loadPair(FP, LR, FrameRecordOffset);
    Asm.setUnwindState(getUnwindStack(FrameSize));
    Asm.add(SP, SP, FrameSize);
    Asm.setUnwindState(UnwindNoStack);
  };

  // Create the frame and save what the original entry is called with. Nothing
  // is stored below sp.
  Asm.setUnwindState(UnwindNoStack);
  Asm.sub(SP, SP, FrameSize);
  Asm.setUnwindState(getUnwindStack(FrameSize));
  Asm.storePair(FP, LR, FrameRecordOffset);
  Asm.add(FP, SP, FrameRecordOffset);
  Asm.setUnwindState(UnwindFrame);
  Asm.storePair(X0, X0 + 1, 0);
  Asm.storePair(X0 + 2, X0 + 3, 16);
  Asm.storePair(X0 + 4, X0 + 5, 32);
  Asm.storePair(X0 + 6, X0 + 7, 48);
  Asm.store(X8, 64);

  Asm.call(A.Setup, "the setup routine");

  // Nothing runs the exit routine at exit(): run it when the original entry
  // returns, and return what it returned.
  restoreArguments();
  Asm.call(A.Main, "the original entry");
  Asm.store(X0, 0);
  Asm.call(A.Fini, "the exit routine");
  Asm.load(X0, 0);
  removeFrame();
  Asm.ret();

  Expected<StartupStub> Stub = Asm.finish<StartupStub>(StubSize);
  return Stub;
}
