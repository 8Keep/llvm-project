//===- bolt/unittests/Passes/EntryRedirect.cpp ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of the planner of entry redirects. Everything that is checked here is
// computed again with code that shares nothing with the planner and with the
// AArch64 handler of the instructions that it plans for: an interpreter of the
// six instructions that the handler encodes, displacements in 128 bits, and a
// planner that follows the description in the header and tries the slots one by
// one.
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Passes/EntryRedirect.h"
#include "bolt/Core/RawCodeHandler.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Error.h"
#include "gtest/gtest.h"
#include <map>
#include <random>
#include <set>
#include <vector>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::EntryRedirect;

namespace {

//===----------------------------------------------------------------------===//
// The instructions, sizes and ranges of the target.
//===----------------------------------------------------------------------===//

const RawCodeHandler &handler() {
  static const std::unique_ptr<RawCodeHandler> Handler =
      createAArch64RawCodeHandler();
  return *Handler;
}

const uint64_t IslandSize = handler().getRedirectLayout().IslandSize;
const uint64_t LandingSize = handler().getRedirectLayout().LandingSize;
const uint64_t StackAdjustment = handler().getRedirectLayout().StackAdjustment;

std::optional<uint32_t> encodeBranch(uint64_t From, uint64_t To) {
  return handler().encodeBranch(From, To);
}

std::optional<SmallVector<uint32_t, 4>> encodeIsland(uint64_t Island,
                                                     uint64_t Landing) {
  return handler().encodeIsland(Island, Landing);
}

std::optional<SmallVector<uint32_t, 2>> encodeLanding(uint64_t Landing,
                                                      uint64_t Copy) {
  return handler().encodeLanding(Landing, Copy);
}

Expected<Plan> planRoutes(ArrayRef<Entry> Entries, const Bank &IslandBank,
                          ArrayRef<Bank> LandingBanks) {
  return EntryRedirect::planRoutes(Entries, IslandBank, LandingBanks,
                                   handler());
}

//===----------------------------------------------------------------------===//
// Interpreter.
//===----------------------------------------------------------------------===//

int64_t signExtend(uint64_t Value, unsigned Bits) {
  const uint64_t Sign = 1ULL << (Bits - 1);
  Value &= (1ULL << Bits) - 1;
  return static_cast<int64_t>((Value ^ Sign) - Sign);
}

struct Machine {
  uint64_t X[31] = {};
  uint64_t SP = 0;
  uint64_t PC = 0;
  /// Words of 8 bytes by address.
  std::map<uint64_t, uint64_t> Stack;
  std::set<uint64_t> Written;
  unsigned Steps = 0;
};

/// Execute one instruction. Return false if it is none of the six.
bool step(Machine &M, uint32_t I) {
  ++M.Steps;
  // b
  if ((I & 0xfc000000) == 0x14000000) {
    M.PC += static_cast<uint64_t>(signExtend(I, 26) * 4);
    return true;
  }
  const unsigned Rt = I & 31, Rn = (I >> 5) & 31, Rt2 = (I >> 10) & 31;
  // stp, 64 bits, pre-index
  if ((I & 0xffc00000) == 0xa9800000) {
    if (Rn != 31 || Rt == 31 || Rt2 == 31)
      return false;
    M.SP += static_cast<uint64_t>(signExtend(I >> 15, 7) * 8);
    M.Stack[M.SP] = M.X[Rt];
    M.Stack[M.SP + 8] = M.X[Rt2];
    M.Written.insert(M.SP);
    M.Written.insert(M.SP + 8);
    M.PC += 4;
    return true;
  }
  // ldp, 64 bits, post-index
  if ((I & 0xffc00000) == 0xa8c00000) {
    if (Rn != 31 || Rt == 31 || Rt2 == 31 || Rt == Rt2)
      return false;
    if (!M.Stack.count(M.SP) || !M.Stack.count(M.SP + 8))
      return false;
    M.X[Rt] = M.Stack[M.SP];
    M.X[Rt2] = M.Stack[M.SP + 8];
    M.SP += static_cast<uint64_t>(signExtend(I >> 15, 7) * 8);
    M.PC += 4;
    return true;
  }
  // adrp
  if ((I & 0x9f000000) == 0x90000000) {
    if (Rt == 31)
      return false;
    const uint64_t Imm = (((I >> 5) & 0x7ffff) << 2) | ((I >> 29) & 3);
    M.X[Rt] =
        (M.PC & ~0xfffULL) + static_cast<uint64_t>(signExtend(Imm, 21) * 4096);
    M.PC += 4;
    return true;
  }
  // add, 64 bits, immediate, no shift
  if ((I & 0xffc00000) == 0x91000000) {
    if (Rt == 31 || Rn == 31)
      return false;
    M.X[Rt] = M.X[Rn] + ((I >> 10) & 0xfff);
    M.PC += 4;
    return true;
  }
  // br
  if ((I & 0xfffffc1f) == 0xd61f0000) {
    if (Rn == 31)
      return false;
    M.PC = M.X[Rn];
    return true;
  }
  return false;
}

/// The code of an image: instructions by address.
using Image = std::map<uint64_t, uint32_t>;

/// Enter the code at \p Old with random registers and run until \p Copy is
/// reached. Return true if that takes \p ExpectedSteps instructions and the
/// registers, sp and the memory at and above sp - 128 are unchanged there.
bool runsTo(const Image &Code, uint64_t Old, uint64_t Copy,
            unsigned ExpectedSteps, std::mt19937_64 &Rng) {
  Machine M;
  uint64_t Initial[31];
  for (unsigned I = 0; I < 31; ++I)
    Initial[I] = M.X[I] = Rng();
  const uint64_t SP = (Rng() & 0x0000fffffffffff0ULL) + 0x10000;
  M.SP = SP;
  M.PC = Old;
  while (M.PC != Copy || M.Steps == 0) {
    auto It = Code.find(M.PC);
    if (It == Code.end() || M.Steps > 7 || !step(M, It->second))
      return false;
  }
  if (M.Steps != ExpectedSteps || M.SP != SP)
    return false;
  for (unsigned I = 0; I < 31; ++I)
    if (M.X[I] != Initial[I])
      return false;
  for (uint64_t Address : M.Written)
    if (Address < SP - StackAdjustment || Address >= SP - 128)
      return false;
  return true;
}

//===----------------------------------------------------------------------===//
// Displacements, computed in 128 bits.
//===----------------------------------------------------------------------===//

APInt wide(uint64_t Value) { return APInt(128, Value); }
APInt wideSigned(int64_t Value) { return APInt(128, Value, /*isSigned=*/true); }

bool isInRange(const APInt &Value, int64_t Min, int64_t Max) {
  return Value.sge(wideSigned(Min)) && Value.sle(wideSigned(Max));
}

/// True if \p Value is an address.
bool isAddress(const APInt &Value) {
  return Value.sge(wide(0)) && Value.sle(wide(UINT64_MAX));
}

bool branchFits(uint64_t From, uint64_t To) {
  return From % 4 == 0 && To % 4 == 0 &&
         isInRange(wide(To) - wide(From), -(1LL << 27), (1LL << 27) - 4);
}

bool adrpFits(uint64_t Island, uint64_t Landing) {
  const APInt Pages = wide(Landing >> 12) - (wide(Island) + wide(4)).lshr(12);
  return isInRange(Pages, -(1LL << 20), (1LL << 20) - 1);
}

//===----------------------------------------------------------------------===//
// Encoders.
//===----------------------------------------------------------------------===//

TEST(EntryRedirect, FixedInstructions) {
  // The words that an assembler produces for the instructions in the header.
  auto Island = encodeIsland(0x100003ff0, 0x10a004abc);
  ASSERT_TRUE(Island);
  // stp x16, x17, [sp, #-144]!
  EXPECT_EQ((*Island)[0], 0xa9b747f0u);
  // adrp x16, 0x10a004000 from 0x100003ff4: 0xa001 pages.
  EXPECT_EQ((*Island)[1], 0x90000010u | (1u << 29) | (0x2800u << 5));
  // add x16, x16, #0xabc
  EXPECT_EQ((*Island)[2], 0x91000210u | (0xabcu << 10));
  // br x16
  EXPECT_EQ((*Island)[3], 0xd61f0200u);

  auto Landing = encodeLanding(0x200000000, 0x200000100);
  ASSERT_TRUE(Landing);
  // ldp x16, x17, [sp], #144
  EXPECT_EQ((*Landing)[0], 0xa8c947f0u);
  // b from 0x200000004 to 0x200000100
  EXPECT_EQ((*Landing)[1], 0x14000000u | ((0x100 - 4) / 4));

  // b backward by one instruction and forward by the longest distance.
  EXPECT_EQ(encodeBranch(0x1000, 0xffc), 0x17ffffffu);
  EXPECT_EQ(encodeBranch(0x1000, 0x1000 + 0x7fffffc), 0x15ffffffu);

  EXPECT_EQ(IslandSize, 16u);
  EXPECT_EQ(LandingSize, 8u);
}

TEST(EntryRedirect, BranchRange) {
  const uint64_t Bases[] = {0,
                            4,
                            0x8000000,
                            0x8000004,
                            0x100000000,
                            0x7ffffffffffffffcULL,
                            0x8000000000000000ULL,
                            0xfffffffff8000000ULL,
                            0xfffffffffffffffcULL};
  const int64_t Deltas[] = {
      0,          4,          -4, 0x7fffffc, 0x8000000, 0x8000004, -0x8000000,
      -0x8000004, -0x7fffffc, 1,  2,         -1,        0x7fffff8, -0x7fffff8};
  auto Check = [](uint64_t From, int64_t Delta) {
    const uint64_t To = From + static_cast<uint64_t>(Delta);
    // A distance across the end of the address space is not accepted.
    const bool IsTarget = isAddress(wide(From) + wideSigned(Delta));
    const std::optional<uint32_t> Branch = encodeBranch(From, To);
    EXPECT_EQ(Branch.has_value(), IsTarget && branchFits(From, To))
        << "from " << From << " by " << Delta;
    if (!Branch)
      return;
    EXPECT_EQ(*Branch >> 26, 5u);
    Machine M;
    M.PC = From;
    EXPECT_TRUE(step(M, *Branch));
    EXPECT_EQ(M.PC, To);
  };
  for (uint64_t Base : Bases)
    for (int64_t Delta : Deltas)
      for (uint64_t Odd : {0, 1, 2})
        Check(Base + Odd, Delta);

  std::mt19937_64 Rng(1);
  for (unsigned I = 0; I < 50000 && !testing::Test::HasFailure(); ++I) {
    const uint64_t From = Rng() & ~3ULL;
    const uint64_t Bits = Rng();
    const unsigned NumBits = 4 + Rng() % 28;
    Check(From, signExtend(Bits, NumBits) & ~3LL);
  }
}

TEST(EntryRedirect, IslandRange) {
  // The page of the adrp is the page of Island + 4, and it reaches 2^20
  // pages backward and 2^20 - 1 pages forward.
  auto Check = [](uint64_t Island, uint64_t Landing) {
    const auto Code = encodeIsland(Island, Landing);
    const bool Fits = Island % 4 == 0 && Landing % 4 == 0 &&
                      adrpFits(Island, Landing) &&
                      Landing <= UINT64_MAX - LandingSize + 1 &&
                      Island <= UINT64_MAX - IslandSize + 1;
    EXPECT_EQ(Code.has_value(), Fits)
        << "island " << Island << " landing " << Landing;
    if (!Code)
      return;
    Machine M;
    M.PC = Island;
    M.SP = 0x7000;
    M.X[16] = 1;
    M.X[17] = 2;
    for (unsigned K = 0; K < 4; ++K) {
      EXPECT_EQ(M.PC, Island + 4 * K);
      EXPECT_TRUE(step(M, (*Code)[K]));
    }
    EXPECT_EQ(M.PC, Landing);
    EXPECT_EQ(M.SP, 0x7000 - StackAdjustment);
    EXPECT_EQ(M.Stack[M.SP], 1u);
    EXPECT_EQ(M.Stack[M.SP + 8], 2u);
    EXPECT_EQ(M.X[17], 2u);
  };
  const uint64_t Islands[] = {0,
                              0xff8,
                              0xffc,
                              0x1000,
                              0x100003ff8,
                              0x100003ffc,
                              0x100004000,
                              0xfffffffffffffff0ULL,
                              0x8000000000000ff8ULL,
                              0x8000000000000ffcULL};
  for (uint64_t Island : Islands)
    for (int64_t Pages : {0, 1, -1, (1 << 20) - 1, 1 << 20, (1 << 20) + 1,
                          -(1 << 20), -(1 << 20) - 1, -(1 << 20) + 1})
      for (uint64_t Low : {0x0, 0x4, 0xabc, 0xff8, 0xffc, 0x1}) {
        const APInt Landing =
            ((wide(Island) + wide(4)).lshr(12) + wideSigned(Pages)) *
                wide(4096) +
            wide(Low);
        if (isAddress(Landing))
          Check(Island, Landing.getZExtValue());
      }

  std::mt19937_64 Rng(2);
  for (unsigned I = 0; I < 50000 && !testing::Test::HasFailure(); ++I) {
    const uint64_t Island = Rng() & ~3ULL & (I % 2 ? ~0ULL : 0xffffffffffffULL);
    const uint64_t Bits = Rng();
    const unsigned NumBits = 20 + Rng() % 16;
    const APInt Landing =
        wide(Island) + wideSigned(signExtend(Bits, NumBits) & ~3LL);
    if (isAddress(Landing))
      Check(Island, Landing.getZExtValue());
  }

  EXPECT_FALSE(encodeIsland(0xfffffffffffffff4ULL, 0xfffffffffffffff0ULL));
}

TEST(EntryRedirect, LandingRange) {
  // The branch is the second instruction of a landing.
  const uint64_t Landing = 0x300000000;
  for (int64_t Delta : {4, 8, 0x8000000, 0x8000004, -0x7fffffc, -0x8000000,
                        0x7fffffc, 0x8000000 - 8, 12, 0, -4, 6}) {
    const uint64_t Copy = Landing + static_cast<uint64_t>(Delta);
    const auto Code = encodeLanding(Landing, Copy);
    EXPECT_EQ(Code.has_value(), branchFits(Landing + 4, Copy)) << Delta;
    if (!Code)
      continue;
    Machine M;
    M.PC = Landing;
    M.SP = 0x7000 - StackAdjustment;
    M.Stack[M.SP] = 11;
    M.Stack[M.SP + 8] = 12;
    EXPECT_TRUE(step(M, (*Code)[0]));
    EXPECT_TRUE(step(M, (*Code)[1]));
    EXPECT_EQ(M.PC, Copy);
    EXPECT_EQ(M.SP, 0x7000u);
    EXPECT_EQ(M.X[16], 11u);
    EXPECT_EQ(M.X[17], 12u);
  }
  EXPECT_FALSE(encodeLanding(0xfffffffffffffffcULL, 0xfffffffffffffff0ULL));
  EXPECT_FALSE(encodeLanding(0x1002, 0x2000));
  EXPECT_FALSE(encodeLanding(0x1000, 0x2002));
}

//===----------------------------------------------------------------------===//
// What holds for the plan of any input.
//===----------------------------------------------------------------------===//

bool comesFirst(ArrayRef<Entry> Entries, uint32_t A, uint32_t B) {
  if (Entries[A].ExecCount != Entries[B].ExecCount)
    return Entries[A].ExecCount > Entries[B].ExecCount;
  if (Entries[A].OldAddress != Entries[B].OldAddress)
    return Entries[A].OldAddress < Entries[B].OldAddress;
  return A < B;
}

/// Far entries of \p P that have a branch island or only miss a free slot: a
/// bank of islands with the size of an island for each of them is enough for
/// all.
uint64_t getNumFarEligible(const Plan &P) {
  return P.count(RouteKind::Island) + P.count(RouteKind::IslandCapacity) +
         P.count(RouteKind::LandingCapacity);
}

/// Check the part of the bank \p B that a plan uses for \p N entries, with
/// slots of \p Size bytes.
void checkUse(const BankUse &Use, const Bank &B, uint64_t Size, uint64_t N) {
  EXPECT_EQ(Use.End - Use.Begin, N * Size);
  EXPECT_EQ(Use.Code.size(), N * Size);
  EXPECT_LE(N, (B.End - B.Begin) / Size);
  if (B.Fill == BankFill::FromHigh) {
    EXPECT_EQ(Use.End, B.End);
    EXPECT_GE(Use.Begin, B.Begin);
  } else {
    EXPECT_EQ(Use.Begin, B.Begin);
    EXPECT_LE(Use.End, B.End);
  }
}

/// Check that \p P is consistent, that every displacement of it fits, and
/// that the code it describes takes every redirected entry to its new code
/// without a change of a register.
void checkPlan(ArrayRef<Entry> Entries, const Bank &IslandBank,
               ArrayRef<Bank> LandingBanks, const Plan &P,
               std::mt19937_64 &Rng) {
  ASSERT_EQ(P.Routes.size(), Entries.size());
  ASSERT_EQ(P.LandingUse.size(), LandingBanks.size());

  // The image: the code of the banks and the branches at the original
  // entries.
  Image Code;
  auto AddCode = [&](const BankUse &Use) {
    for (uint64_t I = 0; I < Use.Code.size(); I += 4) {
      EXPECT_FALSE(Code.count(Use.Begin + I));
      Code[Use.Begin + I] = support::endian::read32le(Use.Code.data() + I);
    }
  };
  AddCode(P.IslandUse);
  for (const BankUse &Use : P.LandingUse)
    AddCode(Use);

  std::array<uint64_t, NumRouteKinds> Count = {};
  uint64_t NumIslands = 0;
  std::vector<uint64_t> NumLandings(LandingBanks.size());
  // The slots that have an entry.
  std::set<uint64_t> UsedSlots;
  for (uint32_t I = 0; I < Entries.size(); ++I) {
    const Route &R = P.Routes[I];
    const Entry &E = Entries[I];
    ++Count[static_cast<unsigned>(R.Kind)];
    EXPECT_EQ(R.isRedirected(), R.Branch != 0);
    if (R.Kind == RouteKind::Direct) {
      EXPECT_TRUE(branchFits(E.OldAddress, E.CopyAddress));
      EXPECT_EQ(R.Island, 0u);
      EXPECT_EQ(R.Landing, 0u);
    } else {
      EXPECT_TRUE(!branchFits(E.OldAddress, E.CopyAddress) ||
                  R.Kind == RouteKind::Invalid);
    }
    if (R.Kind == RouteKind::Island) {
      ++NumIslands;
      ASSERT_LT(R.LandingBank, LandingBanks.size());
      ++NumLandings[R.LandingBank];
      const BankUse &L = P.LandingUse[R.LandingBank];
      ASSERT_TRUE(R.Island >= P.IslandUse.Begin && R.Island < P.IslandUse.End &&
                  (R.Island - P.IslandUse.Begin) % IslandSize == 0);
      ASSERT_TRUE(R.Landing >= L.Begin && R.Landing < L.End &&
                  (R.Landing - L.Begin) % LandingSize == 0);
      // No other entry has the island or the landing.
      EXPECT_TRUE(UsedSlots.insert(R.Island).second);
      EXPECT_TRUE(UsedSlots.insert(R.Landing).second);
      EXPECT_TRUE(branchFits(E.OldAddress, R.Island));
      EXPECT_TRUE(adrpFits(R.Island, R.Landing));
      EXPECT_TRUE(branchFits(R.Landing + 4, E.CopyAddress));
    }
    if (R.isRedirected()) {
      EXPECT_FALSE(Code.count(E.OldAddress));
      Code[E.OldAddress] = R.Branch;
    }
  }
  EXPECT_EQ(Count, P.NumRoutes);
  // The used part of a bank has a slot for each entry that uses the bank
  // and no other slot.
  checkUse(P.IslandUse, IslandBank, IslandSize, NumIslands);
  for (size_t B = 0; B < LandingBanks.size(); ++B)
    checkUse(P.LandingUse[B], LandingBanks[B], LandingSize, NumLandings[B]);
  EXPECT_EQ(P.getNumRedirected(), Count[0] + Count[1]);

  for (uint32_t I = 0; I < Entries.size(); ++I) {
    const Route &R = P.Routes[I];
    if (R.isRedirected())
      EXPECT_TRUE(runsTo(Code, Entries[I].OldAddress, Entries[I].CopyAddress,
                         R.Kind == RouteKind::Direct ? 1 : 7, Rng));
  }
}

//===----------------------------------------------------------------------===//
// A planner that follows the description in the header and tries every slot.
//===----------------------------------------------------------------------===//

struct ReferenceBank {
  Bank B;
  uint64_t Size;

  /// The address of slot \p I, which can be outside of the address space.
  APInt address(uint64_t I) const {
    return B.Fill == BankFill::FromHigh
               ? wide(B.End) - (wide(I) + wide(1)) * wide(Size)
               : wide(B.Begin) + wide(I) * wide(Size);
  }
  bool exists(uint64_t I) const {
    const APInt Address = address(I);
    return isAddress(Address) && isAddress(Address + wide(Size) - wide(1));
  }
  uint64_t capacity() const { return (B.End - B.Begin) / Size; }
};

/// Number of leading slots of \p B, of the first \p Limit, for which
/// \p Fits holds.
template <typename FitsTy>
uint64_t numLeading(const ReferenceBank &B, uint64_t Limit, FitsTy Fits) {
  uint64_t N = 0;
  while (N < Limit && B.exists(N) && Fits(B.address(N).getZExtValue()))
    ++N;
  return N;
}

/// Return true if entries that reach Reach[I] leading slots of a bank can
/// have distinct slots.
bool canPlace(std::vector<uint64_t> Reach) {
  llvm::sort(Reach);
  for (size_t I = 0; I < Reach.size(); ++I)
    if (Reach[I] <= I)
      return false;
  return true;
}

std::vector<Route> planReference(ArrayRef<Entry> Entries,
                                 const Bank &IslandBank,
                                 ArrayRef<Bank> LandingBanks) {
  std::vector<Route> Routes(Entries.size());
  auto IsInBank = [&](uint64_t Address) {
    if (Address >= IslandBank.Begin && Address < IslandBank.End)
      return true;
    for (const Bank &B : LandingBanks)
      if (Address >= B.Begin && Address < B.End)
        return true;
    return false;
  };
  std::vector<uint32_t> Far;
  for (uint32_t I = 0; I < Entries.size(); ++I) {
    const Entry &E = Entries[I];
    bool IsValid = E.OldAddress % 4 == 0 && E.CopyAddress % 4 == 0 &&
                   E.OldAddress != E.CopyAddress && !IsInBank(E.OldAddress) &&
                   !IsInBank(E.CopyAddress);
    // Of the entries with one original entry only the first one is used.
    for (uint32_t J = 0; IsValid && J < Entries.size(); ++J) {
      const Entry &O = Entries[J];
      if (J != I && O.OldAddress == E.OldAddress && O.CopyAddress % 4 == 0 &&
          O.OldAddress != O.CopyAddress && !IsInBank(O.CopyAddress) &&
          comesFirst(Entries, J, I))
        IsValid = false;
    }
    if (!IsValid)
      continue;
    if (branchFits(E.OldAddress, E.CopyAddress)) {
      Routes[I].Kind = RouteKind::Direct;
      continue;
    }
    Far.push_back(I);
  }
  llvm::sort(Far,
             [&](uint32_t A, uint32_t B) { return comesFirst(Entries, A, B); });
  const uint64_t NumFar = Far.size();
  const ReferenceBank Islands{IslandBank, IslandSize};
  std::vector<ReferenceBank> Landings;
  for (const Bank &B : LandingBanks)
    Landings.push_back({B, LandingSize});

  // The islands that a plan can use.
  uint64_t NumUsable =
      std::max<uint64_t>(std::min(Islands.capacity(), NumFar), 1);
  while (NumUsable && !Islands.exists(NumUsable - 1))
    --NumUsable;
  auto AdrpFromAll = [&](uint64_t Landing) {
    for (uint64_t I = 0; I < NumUsable; ++I)
      if (!adrpFits(Islands.address(I).getZExtValue(), Landing))
        return false;
    return NumUsable != 0;
  };

  struct Pick {
    uint32_t Index;
    size_t Bank;
    uint64_t ReachIsland, ReachLanding;
  };
  std::vector<Pick> Picks;
  auto IslandReaches = [&]() {
    std::vector<uint64_t> Reach;
    for (const Pick &P : Picks)
      Reach.push_back(P.ReachIsland);
    return Reach;
  };
  auto LandingReaches = [&](size_t B) {
    std::vector<uint64_t> Reach;
    for (const Pick &P : Picks)
      if (P.Bank == B)
        Reach.push_back(P.ReachLanding);
    return Reach;
  };

  for (uint32_t Index : Far) {
    const Entry &E = Entries[Index];
    RouteKind &Kind = Routes[Index].Kind;
    const uint64_t ReachIsland =
        numLeading(Islands, NumFar, [&](uint64_t Address) {
          return branchFits(E.OldAddress, Address);
        });
    if (!ReachIsland) {
      Kind = RouteKind::IslandReach;
      continue;
    }
    bool ReachesCopy = false, ReachedByAdrp = false, IsFull = false;
    bool CopyLimits = false;
    size_t Bank = Landings.size();
    uint64_t ReachLanding = 0;
    for (size_t B = 0; B < Landings.size(); ++B) {
      const uint64_t ByCopy =
          numLeading(Landings[B], NumFar, [&](uint64_t Address) {
            return branchFits(Address + 4, E.CopyAddress);
          });
      if (!ByCopy)
        continue;
      ReachesCopy = true;
      const uint64_t ByAdrp = numLeading(Landings[B], NumFar, AdrpFromAll);
      if (!ByAdrp)
        continue;
      ReachedByAdrp = true;
      std::vector<uint64_t> Reach = LandingReaches(B);
      Reach.push_back(std::min(ByCopy, ByAdrp));
      if (!canPlace(Reach)) {
        CopyLimits |= ByCopy <= ByAdrp;
        continue;
      }
      if (Reach.size() > Landings[B].capacity()) {
        IsFull = true;
        continue;
      }
      Bank = B;
      ReachLanding = std::min(ByCopy, ByAdrp);
      break;
    }
    std::vector<uint64_t> Reach = IslandReaches();
    Reach.push_back(ReachIsland);
    if (!ReachesCopy)
      Kind = RouteKind::LandingReach;
    else if (!ReachedByAdrp)
      Kind = RouteKind::AdrpReach;
    else if (!canPlace(Reach))
      Kind = RouteKind::IslandReach;
    else if (Bank == Landings.size() && !IsFull)
      Kind = CopyLimits ? RouteKind::LandingReach : RouteKind::AdrpReach;
    else if (Reach.size() > Islands.capacity())
      Kind = RouteKind::IslandCapacity;
    else if (Bank == Landings.size())
      Kind = RouteKind::LandingCapacity;
    else {
      Kind = RouteKind::Island;
      Picks.push_back({Index, Bank, ReachIsland, ReachLanding});
    }
  }

  // The slots: the entries that do not reach all of the used ones first, in
  // the order of what they reach.
  auto Place = [&](std::vector<const Pick *> Users, uint64_t Pick::*Reach,
                   const ReferenceBank &B, uint64_t Route::*Address) {
    const uint64_t N = Users.size();
    llvm::stable_sort(Users, [&](const Pick *A, const Pick *C) {
      return std::min(A->*Reach, N) < std::min(C->*Reach, N);
    });
    for (uint64_t I = 0; I < N; ++I)
      Routes[Users[I]->Index].*Address = B.address(I).getZExtValue();
  };
  std::vector<const Pick *> Users;
  for (const Pick &P : Picks) {
    Users.push_back(&P);
    Routes[P.Index].LandingBank = P.Bank;
  }
  Place(Users, &Pick::ReachIsland, Islands, &Route::Island);
  for (size_t B = 0; B < Landings.size(); ++B) {
    Users.clear();
    for (const Pick &P : Picks)
      if (P.Bank == B)
        Users.push_back(&P);
    Place(Users, &Pick::ReachLanding, Landings[B], &Route::Landing);
  }
  return Routes;
}

bool areBanksValid(const Bank &IslandBank, ArrayRef<Bank> LandingBanks) {
  std::vector<Bank> All(LandingBanks.begin(), LandingBanks.end());
  All.push_back(IslandBank);
  for (const Bank &B : All)
    if (B.Begin > B.End || B.Begin % 4 || B.End % 4)
      return false;
  for (size_t I = 0; I < All.size(); ++I)
    for (size_t J = I + 1; J < All.size(); ++J)
      if (All[I].Begin != All[I].End && All[J].Begin != All[J].End &&
          All[I].Begin < All[J].End && All[J].Begin < All[I].End)
        return false;
  return true;
}

struct Coverage {
  uint64_t NumCompared = 0;
  uint64_t NumPlansWithIslands = 0;
  uint64_t NumInvalidBanks = 0;
  std::array<uint64_t, NumRouteKinds> NumRoutes = {};
};

/// Plan and compare the result with the reference.
void compareWithReference(ArrayRef<Entry> Entries, const Bank &IslandBank,
                          ArrayRef<Bank> LandingBanks, std::mt19937_64 &Rng,
                          Coverage &Seen) {
  Expected<Plan> P = planRoutes(Entries, IslandBank, LandingBanks);
  const bool IsValid = areBanksValid(IslandBank, LandingBanks);
  EXPECT_EQ(static_cast<bool>(P), IsValid);
  if (!P) {
    ++Seen.NumInvalidBanks;
    consumeError(P.takeError());
    return;
  }
  if (!IsValid)
    return;
  checkPlan(Entries, IslandBank, LandingBanks, *P, Rng);
  const std::vector<Route> Reference =
      planReference(Entries, IslandBank, LandingBanks);
  ++Seen.NumCompared;
  Seen.NumPlansWithIslands += P->count(RouteKind::Island) != 0;
  for (size_t I = 0; I < Entries.size(); ++I) {
    const Route &A = P->Routes[I];
    const Route &B = Reference[I];
    ++Seen.NumRoutes[static_cast<unsigned>(A.Kind)];
    EXPECT_EQ(A.Kind, B.Kind) << "entry " << I;
    EXPECT_EQ(A.Island, B.Island) << "entry " << I;
    EXPECT_EQ(A.Landing, B.Landing) << "entry " << I;
    EXPECT_EQ(A.LandingBank, B.LandingBank) << "entry " << I;
  }
}

/// Small layouts with addresses at the limits of every displacement.
TEST(EntryRedirect, RandomLayoutsMatchReference) {
  std::mt19937_64 Rng(3);
  Coverage Seen;
  auto Pick = [&](uint64_t N) { return Rng() % N; };
  auto Jitter = [&](int64_t Range) {
    return static_cast<uint64_t>(static_cast<int64_t>(Pick(2 * Range + 1)) -
                                 Range) *
           4;
  };
  for (unsigned Round = 0; Round < 10000 && !testing::Test::HasFailure();
       ++Round) {
    // Where the image is: low, high, at the ends of the address space.
    uint64_t Base;
    switch (Pick(8)) {
    case 0:
      Base = 0;
      break;
    case 1:
      Base = 0xffffffffffffffffULL - (Pick(3) << 32) - 0x3fffffff;
      break;
    case 2:
      Base = Pick(64) * 4;
      break;
    default:
      Base = 0x100000000ULL + Pick(4) * 0x4000;
    }
    Base &= ~3ULL;
    Bank IslandBank;
    IslandBank.Fill = Pick(6) ? BankFill::FromHigh : BankFill::FromLow;
    // At the start of a page or close to the end of one.
    IslandBank.Begin = Base + Pick(3) * 4;
    IslandBank.Begin += Pick(4) ? 0 : 0xfc0 + Pick(16) * 4;
    IslandBank.End = IslandBank.Begin + Pick(14) * 16;
    IslandBank.End += Pick(3) * 4;
    if (IslandBank.End < IslandBank.Begin)
      IslandBank.End = IslandBank.Begin;
    if (!Pick(60))
      IslandBank.End += 2;
    const uint64_t IslandOrigin = IslandBank.Fill == BankFill::FromHigh
                                      ? IslandBank.End
                                      : IslandBank.Begin;

    std::vector<Bank> LandingBanks(Pick(4));
    std::vector<uint64_t> Origins;
    for (Bank &B : LandingBanks) {
      B.Fill = Pick(2) ? BankFill::FromHigh : BankFill::FromLow;
      uint64_t At;
      switch (Pick(6)) {
      case 0:
        // At the limit of adrp, forward.
        At = IslandOrigin + (1ULL << 32) + Jitter(0x900);
        break;
      case 1:
        // At the limit of adrp, backward.
        At = IslandOrigin - (1ULL << 32) + Jitter(0x900);
        break;
      case 2:
        At = IslandOrigin + (Pick(8) << 28);
        At += Jitter(64);
        break;
      default:
        At = IslandOrigin + 0x10000000 + (Pick(3) << 27);
        At += Jitter(64);
      }
      At &= ~3ULL;
      B.Begin = At;
      B.End = At + Pick(10) * 8;
      B.End += Pick(2) * 4;
      if (B.End < B.Begin)
        B.End = B.Begin;
      if (!Pick(80))
        B.Begin += 1;
      Origins.push_back(B.Fill == BankFill::FromHigh ? B.End : B.Begin);
    }
    // Banks that overlap, unless they are empty.
    if (!LandingBanks.empty() && !Pick(40))
      LandingBanks.back() = LandingBanks.front();

    std::vector<Entry> Entries(Pick(18));
    for (Entry &E : Entries) {
      // The original entry: at the limit of b from the first islands, close
      // to them, or out of reach.
      switch (Pick(8)) {
      case 0:
      case 1:
      case 2:
        E.OldAddress = IslandOrigin + (1ULL << 27) + Jitter(24);
        break;
      case 3:
        E.OldAddress = IslandOrigin - (1ULL << 27) + Jitter(24);
        break;
      case 4:
        E.OldAddress = IslandOrigin + (1ULL << 28) + Jitter(8);
        break;
      default:
        E.OldAddress = IslandOrigin + 0x1000 + Jitter(0x100000);
      }
      // The new code: at the limit of b from the first landings of a bank,
      // close to a bank, or close to the original entry.
      if (!Origins.empty() && Pick(8)) {
        const uint64_t Origin = Origins[Pick(Origins.size())];
        switch (Pick(4)) {
        case 0:
          E.CopyAddress = Origin + (1ULL << 27) + Jitter(16);
          break;
        case 1:
          E.CopyAddress = Origin - (1ULL << 27) + Jitter(16);
          break;
        default:
          E.CopyAddress = Origin + 0x4000 + Jitter(0x1000);
        }
      } else {
        E.CopyAddress = E.OldAddress + Jitter(Pick(2) ? 0x2000001 : 16);
      }
      E.OldAddress &= ~3ULL;
      E.CopyAddress &= ~3ULL;
      if (!Pick(50))
        E.OldAddress += 1 + Pick(3);
      if (!Pick(50))
        E.CopyAddress += 1 + Pick(3);
      E.ExecCount = Pick(4) ? Pick(3) : Rng();
    }
    if (Entries.size() > 2 && !Pick(10))
      Entries[1].OldAddress = Entries[0].OldAddress;
    if (!Entries.empty() && !Pick(30))
      Entries[0].OldAddress = IslandBank.Begin;
    if (!Entries.empty() && !LandingBanks.empty() && !Pick(30))
      Entries[0].CopyAddress = LandingBanks[0].Begin;
    compareWithReference(Entries, IslandBank, LandingBanks, Rng, Seen);
  }

  // The layouts reach every kind of route and both outcomes for the banks.
  EXPECT_GT(Seen.NumCompared, 8000u);
  EXPECT_GT(Seen.NumPlansWithIslands, 2000u);
  EXPECT_GT(Seen.NumInvalidBanks, 300u);
  for (unsigned Kind = 0; Kind < NumRouteKinds; ++Kind)
    EXPECT_GT(Seen.NumRoutes[Kind], 1000u)
        << getRouteKindName(static_cast<RouteKind>(Kind));
}

/// Many entries that only reach a few islands or landings each.
TEST(EntryRedirect, ContendedSlotsMatchReference) {
  std::mt19937_64 Rng(4);
  Coverage Seen;
  for (unsigned Round = 0; Round < 200 && !testing::Test::HasFailure();
       ++Round) {
    Bank IslandBank{0x100000000ULL, 0x100000000ULL + 16 * (Rng() % 40),
                    Rng() % 5 ? BankFill::FromHigh : BankFill::FromLow};
    const uint64_t IslandOrigin = IslandBank.Fill == BankFill::FromHigh
                                      ? IslandBank.End
                                      : IslandBank.Begin;
    std::vector<Bank> LandingBanks(1 + Rng() % 2);
    uint64_t At = 0x120000000ULL;
    for (Bank &B : LandingBanks) {
      B = {At, At + 8 * (Rng() % 40),
           Rng() % 2 ? BankFill::FromHigh : BankFill::FromLow};
      At += 0x10000000 + 0x4000;
    }
    std::vector<Entry> Entries(Rng() % 48);
    for (Entry &E : Entries) {
      const int64_t Sign = IslandBank.Fill == BankFill::FromHigh ? 1 : -1;
      // The entry reaches the first islands only: up to 2^27 from slot 0.
      E.OldAddress = IslandOrigin + Sign * ((1LL << 27) - 16 * 2) -
                     Sign * 4 * static_cast<int64_t>(Rng() % 160);
      const Bank &B = LandingBanks[Rng() % LandingBanks.size()];
      if (B.Fill == BankFill::FromHigh)
        E.CopyAddress = B.End + (1ULL << 27) - 4 * (Rng() % 120);
      else
        E.CopyAddress = B.Begin - (1ULL << 27) + 4 * (Rng() % 120);
      E.ExecCount = Rng() % 6;
    }
    compareWithReference(Entries, IslandBank, LandingBanks, Rng, Seen);
  }
  auto NumRoutes = [&](RouteKind Kind) {
    return Seen.NumRoutes[static_cast<unsigned>(Kind)];
  };
  EXPECT_EQ(Seen.NumCompared, 200u);
  EXPECT_GT(NumRoutes(RouteKind::Island), 1000u);
  EXPECT_GT(NumRoutes(RouteKind::IslandCapacity), 400u);
  EXPECT_GT(NumRoutes(RouteKind::LandingCapacity), 400u);
  EXPECT_GT(NumRoutes(RouteKind::IslandReach), 0u);
  EXPECT_GT(NumRoutes(RouteKind::LandingReach), 0u);
}

//===----------------------------------------------------------------------===//
// Layouts with known results.
//===----------------------------------------------------------------------===//

// A layout like an image with 200 MiB of code: free space before the
// code for 16 islands, the code, the new code with room for 8 landings on
// each side.
constexpr uint64_t Text = 0x100008000;
constexpr Bank IslandRoom{0x100007f00, Text, BankFill::FromHigh};
constexpr Bank After{0x118000000, 0x118000040, BankFill::FromLow};
constexpr Bank Before{0x110000000, 0x110000040, BankFill::FromHigh};

TEST(EntryRedirect, RoutesOfEachKind) {
  std::mt19937_64 Rng(5);
  const std::vector<Entry> Entries = {
      {Text + 0x100, 0x110001000, 5},     // far, hot
      {Text + 0x7000000, 0x110002000, 9}, // far, hotter
      {0x10c000000, 0x110003000, 1},      // in the range of b
      {Text + 0x8000000, 0x117000000, 3}, // no island in reach
      {Text + 0x200, 0x130000000, 7},     // no landing in reach
      {Text + 0x302, 0x110001000, 7},     // not an address of an instruction
      {Text + 0x100, 0x110005000, 2},     // the first original entry, colder
  };
  const Plan P = cantFail(planRoutes(Entries, IslandRoom, {Before, After}));
  checkPlan(Entries, IslandRoom, {Before, After}, P, Rng);
  EXPECT_EQ(P.Routes[0].Kind, RouteKind::Island);
  EXPECT_EQ(P.Routes[1].Kind, RouteKind::Island);
  EXPECT_EQ(P.Routes[2].Kind, RouteKind::Direct);
  EXPECT_EQ(P.Routes[3].Kind, RouteKind::IslandReach);
  EXPECT_EQ(P.Routes[4].Kind, RouteKind::LandingReach);
  EXPECT_EQ(P.Routes[5].Kind, RouteKind::Invalid);
  EXPECT_EQ(P.Routes[6].Kind, RouteKind::Invalid);
  // The hotter entry has the first slots, from the high end of the bank of
  // islands and of the bank before the new code.
  EXPECT_EQ(P.Routes[1].Island, Text - 16);
  EXPECT_EQ(P.Routes[0].Island, Text - 32);
  EXPECT_EQ(P.Routes[1].Landing, Before.End - 8);
  EXPECT_EQ(P.Routes[0].Landing, Before.End - 16);
  EXPECT_EQ(P.Routes[0].LandingBank, 0u);
  EXPECT_EQ(P.IslandUse.Begin, Text - 32);
  EXPECT_EQ(P.IslandUse.End, Text);
  EXPECT_EQ(P.LandingUse[0].Begin, Before.End - 16);
  EXPECT_EQ(P.LandingUse[0].End, Before.End);
  EXPECT_EQ(P.LandingUse[1].Begin, After.Begin);
  EXPECT_EQ(P.LandingUse[1].End, After.Begin);
  EXPECT_EQ(P.getNumFar(), 4u);
  EXPECT_EQ(getNumFarEligible(P), 2u);
  EXPECT_EQ(P.getNumRedirected(), 3u);
  // The bytes of the island of the hotter entry.
  const uint8_t *Island = &P.IslandUse.Code[16];
  EXPECT_EQ(support::endian::read32le(Island), 0xa9b747f0u);
  EXPECT_EQ(support::endian::read32le(Island + 4) & 0x9f00001f, 0x90000010u);
  EXPECT_EQ(support::endian::read32le(Island + 8),
            0x91000210u | ((P.Routes[1].Landing & 0xfff) << 10));
  EXPECT_EQ(support::endian::read32le(Island + 12), 0xd61f0200u);

  for (unsigned Kind = 0; Kind < NumRouteKinds; ++Kind)
    EXPECT_FALSE(getRouteKindName(static_cast<RouteKind>(Kind)).empty());
}

TEST(EntryRedirect, Capacity) {
  std::mt19937_64 Rng(6);
  // 20 far entries, 16 islands, 8 landings: the coldest twelve miss a
  // landing.
  std::vector<Entry> Entries;
  for (unsigned I = 0; I < 20; ++I)
    Entries.push_back(
        {Text + 0x100ULL * I, 0x110001000ULL + 0x40ULL * I, uint64_t(I / 2)});
  const Plan P = cantFail(planRoutes(Entries, IslandRoom, {Before}));
  checkPlan(Entries, IslandRoom, {Before}, P, Rng);
  EXPECT_EQ(P.count(RouteKind::Island), 8u);
  EXPECT_EQ(P.count(RouteKind::LandingCapacity), 12u);
  for (unsigned I = 0; I < 20; ++I)
    EXPECT_EQ(P.Routes[I].Kind,
              I < 12 ? RouteKind::LandingCapacity : RouteKind::Island);
  EXPECT_EQ(getNumFarEligible(P), 20u);

  // With 8 more landings the coldest four miss an island, and the entries
  // that the first bank has no room for use the second one, in its order.
  const Plan Q = cantFail(planRoutes(Entries, IslandRoom, {Before, After}));
  checkPlan(Entries, IslandRoom, {Before, After}, Q, Rng);
  EXPECT_EQ(Q.count(RouteKind::Island), 16u);
  EXPECT_EQ(Q.count(RouteKind::IslandCapacity), 4u);
  for (unsigned I = 0; I < 20; ++I)
    EXPECT_EQ(Q.Routes[I].Kind,
              I < 4 ? RouteKind::IslandCapacity : RouteKind::Island);
  EXPECT_EQ(Q.Routes[19].LandingBank, 0u);
  EXPECT_EQ(Q.Routes[11].LandingBank, 1u);
  EXPECT_EQ(Q.Routes[10].Landing, After.Begin);
  EXPECT_EQ(Q.Routes[11].Landing, After.Begin + 8);
  EXPECT_EQ(Q.Routes[4].Landing, After.Begin + 48);
  EXPECT_EQ(Q.IslandUse.Begin, IslandRoom.Begin);
  EXPECT_EQ(Q.LandingUse[1].End, After.End);
  EXPECT_EQ(Q.LandingUse[0].Begin, Before.Begin);
  // Of two entries with the same count the one with the lower address is
  // first.
  EXPECT_EQ(Q.Routes[18].Island, Text - 16);
  EXPECT_EQ(Q.Routes[19].Island, Text - 32);
}

TEST(EntryRedirect, CapacityOfBothBanks) {
  std::mt19937_64 Rng(12);
  // Two far entries, and one or two slots in each bank. Where the colder
  // entry finds both banks full, the reason is the bank of islands, which
  // comes first: one more island alone gives it no route.
  constexpr uint64_t Copy = 0x110001000;
  const std::vector<Entry> Entries = {{Text, Copy, 2}, {Text + 4, Copy + 4, 1}};
  for (const unsigned NumIslands : {1u, 2u}) {
    for (const unsigned NumLandings : {1u, 2u}) {
      const Bank Islands{Text - IslandSize * NumIslands, Text,
                         BankFill::FromHigh};
      const Bank Landings{Copy - LandingSize * NumLandings, Copy,
                          BankFill::FromHigh};
      const Plan P = cantFail(planRoutes(Entries, Islands, {Landings}));
      checkPlan(Entries, Islands, {Landings}, P, Rng);
      EXPECT_EQ(P.Routes[0].Kind, RouteKind::Island);
      RouteKind Colder = RouteKind::Island;
      if (NumIslands == 1)
        Colder = RouteKind::IslandCapacity;
      else if (NumLandings == 1)
        Colder = RouteKind::LandingCapacity;
      EXPECT_EQ(P.Routes[1].Kind, Colder)
          << NumIslands << " islands, " << NumLandings << " landings";
    }
  }
}

TEST(EntryRedirect, LimitedReach) {
  std::mt19937_64 Rng(7);
  {
    // An entry that only reaches island 0 gets it, though a hotter entry
    // came first: the hotter one reaches the others too.
    const std::vector<Entry> Entries = {
        {Text + 0x1000, 0x11a001000, 100},
        {Text - 16 + 0x8000000, 0x11a002000, 1},
        {Text - 16 + 0x8000000 - 4, 0x11a002100, 0}};
    const Plan P = cantFail(planRoutes(Entries, IslandRoom, {After}));
    checkPlan(Entries, IslandRoom, {After}, P, Rng);
    EXPECT_EQ(P.Routes[1].Kind, RouteKind::Island);
    EXPECT_EQ(P.Routes[1].Island, Text - 16);
    EXPECT_EQ(P.Routes[0].Island, Text - 32);
    EXPECT_EQ(P.Routes[2].Kind, RouteKind::IslandReach);
  }
  {
    // A bank of landings more than 4 GiB above the islands.
    const Bank Far{0x200008000, 0x200008100, BankFill::FromLow};
    const Bank Near{0x200006ff8, 0x200007000, BankFill::FromLow};
    const std::vector<Entry> Entries = {{Text + 0x100, 0x200009000, 1},
                                        {Text + 0x200, 0x200009100, 2}};
    const Plan P = cantFail(planRoutes(Entries, IslandRoom, {Far}));
    checkPlan(Entries, IslandRoom, {Far}, P, Rng);
    EXPECT_EQ(P.count(RouteKind::AdrpReach), 2u);
    EXPECT_EQ(getNumFarEligible(P), 0u);
    // The last page that adrp reaches from an island at 0x100007ff0 has one
    // landing of the second bank. A larger bank would not have more.
    const Plan Q = cantFail(planRoutes(Entries, IslandRoom, {Far, Near}));
    checkPlan(Entries, IslandRoom, {Far, Near}, Q, Rng);
    EXPECT_EQ(Q.Routes[1].Kind, RouteKind::Island);
    EXPECT_EQ(Q.Routes[1].LandingBank, 1u);
    EXPECT_EQ(Q.Routes[1].Landing, 0x200006ff8u);
    EXPECT_EQ(Q.Routes[0].Kind, RouteKind::AdrpReach);
  }
  {
    // Three entries that only reach landing 0, which is also the last one
    // that adrp reaches: the colder ones have no landing in reach.
    const Bank Near{0x200006ff8, 0x200007100, BankFill::FromLow};
    std::vector<Entry> Entries = {{Text + 0x100, 0x1f8006ffc, 1},
                                  {Text + 0x200, 0x1f8007000, 2},
                                  {Text + 0x300, 0x1f8007004, 3}};
    const Plan P = cantFail(planRoutes(Entries, IslandRoom, {Near}));
    checkPlan(Entries, IslandRoom, {Near}, P, Rng);
    EXPECT_EQ(P.Routes[2].Kind, RouteKind::Island);
    EXPECT_EQ(P.Routes[2].Landing, Near.Begin);
    EXPECT_EQ(P.Routes[0].Kind, RouteKind::LandingReach);
    EXPECT_EQ(P.Routes[1].Kind, RouteKind::LandingReach);
    // The new code of the first entry is in reach of more landings than
    // adrp is.
    Entries[0].CopyAddress = 0x1f8007800;
    const Plan Q = cantFail(planRoutes(Entries, IslandRoom, {Near}));
    checkPlan(Entries, IslandRoom, {Near}, Q, Rng);
    EXPECT_EQ(Q.Routes[2].Kind, RouteKind::Island);
    EXPECT_EQ(Q.Routes[0].Kind, RouteKind::AdrpReach);
    EXPECT_EQ(Q.Routes[1].Kind, RouteKind::LandingReach);
  }
}

TEST(EntryRedirect, EmptyBanks) {
  std::mt19937_64 Rng(8);
  const std::vector<Entry> Entries = {{Text, Text + 0x1000, 0},
                                      {Text + 4, Text + 0x10000000, 0}};
  // No banks.
  const Plan P = cantFail(planRoutes(Entries, Bank(), {}));
  checkPlan(Entries, Bank(), {}, P, Rng);
  EXPECT_EQ(P.count(RouteKind::Direct), 1u);
  EXPECT_EQ(P.count(RouteKind::IslandReach), 1u);
  // Banks without room.
  const Bank NoIslands{Text - 0x100, Text - 0x100, BankFill::FromHigh};
  const Bank NoLandings{0x110000000, 0x110000000, BankFill::FromLow};
  const Plan Q = cantFail(planRoutes(Entries, NoIslands, {NoLandings}));
  checkPlan(Entries, NoIslands, {NoLandings}, Q, Rng);
  EXPECT_EQ(Q.count(RouteKind::IslandCapacity), 1u);
  EXPECT_EQ(getNumFarEligible(Q), 1u);
  EXPECT_TRUE(Q.IslandUse.Code.empty());
  // No entries.
  const Plan R = cantFail(planRoutes({}, IslandRoom, {Before}));
  EXPECT_TRUE(R.Routes.empty());
  EXPECT_EQ(R.IslandUse.Begin, IslandRoom.End);
  EXPECT_EQ(R.IslandUse.End, IslandRoom.End);
}

TEST(EntryRedirect, TopOfAddressSpace) {
  std::mt19937_64 Rng(10);
  Coverage Seen;
  {
    // A slot has to end in the address space: the bank of islands starts 12
    // bytes below the end of it and is used from its low end.
    const Bank Top{0xfffffffffffffff4ULL, 0xfffffffffffffffcULL,
                   BankFill::FromLow};
    const Bank Landings{0xffffffff00001000ULL, 0xffffffff00001040ULL,
                        BankFill::FromLow};
    const std::vector<Entry> Entries = {
        {0xfffffffff0000000ULL, 0xffffffff00002000ULL, 1}};
    const Plan P = cantFail(planRoutes(Entries, Top, {Landings}));
    EXPECT_EQ(P.Routes[0].Kind, RouteKind::IslandReach);
    compareWithReference(Entries, Top, {Landings}, Rng, Seen);
  }
  {
    // The same for a bank of landings 4 bytes below the end.
    const Bank Islands{0xffffffff00000f00ULL, 0xffffffff00001000ULL,
                       BankFill::FromHigh};
    const Bank Top{0xfffffffffffffffcULL, 0xfffffffffffffffcULL,
                   BankFill::FromLow};
    const std::vector<Entry> Entries = {
        {0xffffffff00002000ULL, 0xfffffffffffff000ULL, 1}};
    const Plan P = cantFail(planRoutes(Entries, Islands, {Top}));
    EXPECT_EQ(P.Routes[0].Kind, RouteKind::LandingReach);
    compareWithReference(Entries, Islands, {Top}, Rng, Seen);
  }
  {
    // The last page of the address space is a page like the others: the
    // island reaches a bank of landings on it, 2^20 - 1 pages above its
    // own page.
    const Bank Islands{0xffffffff00000f00ULL, 0xffffffff00001000ULL,
                       BankFill::FromHigh};
    const Bank Last{0xfffffffffffff000ULL, 0xfffffffffffff040ULL,
                    BankFill::FromLow};
    const std::vector<Entry> Entries = {
        {0xffffffff00002000ULL, 0xfffffffffffff800ULL, 1}};
    const Plan P = cantFail(planRoutes(Entries, Islands, {Last}));
    EXPECT_EQ(P.Routes[0].Kind, RouteKind::Island);
    EXPECT_EQ(P.Routes[0].Island, 0xffffffff00000ff0ULL);
    EXPECT_EQ(P.Routes[0].Landing, 0xfffffffffffff000ULL);
    compareWithReference(Entries, Islands, {Last}, Rng, Seen);
  }
  EXPECT_EQ(Seen.NumCompared, 3u);
}

TEST(EntryRedirect, InvalidBanks) {
  auto Fails = [&](const Bank &IslandBank, std::vector<Bank> LandingBanks) {
    Expected<Plan> P = planRoutes({}, IslandBank, LandingBanks);
    if (P)
      return false;
    consumeError(P.takeError());
    return true;
  };
  // A bank that ends before it begins, and banks that are not aligned.
  EXPECT_TRUE(Fails({8, 4, BankFill::FromLow}, {}));
  EXPECT_TRUE(Fails({2, 18, BankFill::FromLow}, {}));
  EXPECT_TRUE(Fails({0, 18, BankFill::FromLow}, {}));
  EXPECT_TRUE(
      Fails(IslandRoom, {{0x110000001, 0x110000041, BankFill::FromLow}}));
  // Banks that overlap.
  EXPECT_TRUE(Fails(IslandRoom, {Before, Before}));
  EXPECT_TRUE(Fails(IslandRoom, {{IslandRoom.End - 4, IslandRoom.End + 12,
                                  BankFill::FromLow}}));
  // Banks that touch, and an empty bank inside another one.
  EXPECT_FALSE(Fails(
      IslandRoom, {{IslandRoom.End, IslandRoom.End + 16, BankFill::FromLow}}));
  EXPECT_FALSE(Fails(IslandRoom, {{IslandRoom.Begin + 8, IslandRoom.Begin + 8,
                                   BankFill::FromLow}}));
}

/// An image with 240 MiB of code after the bank of islands, and 400 MiB of
/// new code 64 MiB after it with a bank of landings on each side.
TEST(EntryRedirect, ManyEntries) {
  std::mt19937_64 Rng(9);
  constexpr uint32_t NumEntries = 20000;
  constexpr uint64_t Code = 0x100800000;
  constexpr uint64_t CodeSize = 240ULL << 20;
  constexpr uint64_t NewCode = Code + CodeSize + (64ULL << 20);
  constexpr uint64_t NewCodeSize = 400ULL << 20;
  constexpr uint64_t Capacity = NumEntries / 3;
  const Bank IslandBank{Code - Capacity * 16, Code, BankFill::FromHigh};
  const Bank Front{NewCode - NumEntries * 8ULL, NewCode, BankFill::FromHigh};
  const Bank Back{NewCode + NewCodeSize,
                  NewCode + NewCodeSize + NumEntries * 8ULL, BankFill::FromLow};
  std::vector<Entry> Entries(NumEntries);
  std::set<uint64_t> Used;
  for (Entry &E : Entries) {
    do
      E.OldAddress = Code + (Rng() % (CodeSize / 4)) * 4;
    while (!Used.insert(E.OldAddress).second);
    E.CopyAddress = NewCode + (Rng() % (NewCodeSize / 4)) * 4;
    E.ExecCount = Rng() % 4 ? Rng() % 1000 : 0;
  }
  const Plan P = cantFail(planRoutes(Entries, IslandBank, {Front, Back}));
  checkPlan(Entries, IslandBank, {Front, Back}, P, Rng);
  // An entry that only misses a free island is not hotter than one that has
  // an island.
  uint64_t ColdestWithIsland = UINT64_MAX;
  for (uint32_t I = 0; I < NumEntries; ++I)
    if (P.Routes[I].Kind == RouteKind::Island)
      ColdestWithIsland = std::min(ColdestWithIsland, Entries[I].ExecCount);
  for (uint32_t I = 0; I < NumEntries; ++I)
    if (P.Routes[I].Kind == RouteKind::IslandCapacity)
      EXPECT_LE(Entries[I].ExecCount, ColdestWithIsland);
  EXPECT_TRUE(P.count(RouteKind::Island) == Capacity ||
              getNumFarEligible(P) < Capacity);
  EXPECT_GT(P.count(RouteKind::Island), 1000u);
  EXPECT_GT(P.count(RouteKind::Direct), 100u);
}

} // namespace

#endif // AARCH64_AVAILABLE
