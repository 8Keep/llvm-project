//===- bolt/Passes/EntryRedirect.cpp - Redirect function entries ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/EntryRedirect.h"
#include "bolt/Core/RawCodeHandler.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include <algorithm>
#include <tuple>
#include <utility>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::EntryRedirect;

namespace {

constexpr uint64_t NoSlot = UINT64_MAX;

/// The slots of a bank, numbered from the end that they are used from. The
/// numbers continue past the other end of the bank, so that what an entry
/// reaches does not depend on the size of the bank.
struct Slots {
  /// Begin of a bank that is used from the low end, otherwise its End.
  uint64_t Origin;
  uint64_t Size;
  bool FromHigh;
  /// Number of slots that are inside the bank.
  uint64_t Capacity;

  Slots(const Bank &B, uint64_t Size)
      : Origin(B.Fill == BankFill::FromHigh ? B.End : B.Begin), Size(Size),
        FromHigh(B.Fill == BankFill::FromHigh),
        Capacity((B.End - B.Begin) / Size) {}

  uint64_t address(uint64_t I) const {
    return FromHigh ? Origin - (I + 1) * Size : Origin + I * Size;
  }

  /// Largest D so that the slots 0 to D exist and start in [Lo, Hi]. NoSlot
  /// if slot 0 does not.
  uint64_t lastInRange(uint64_t Lo, uint64_t Hi) const {
    if (FromHigh) {
      if (Origin < Size || Origin - Size < Lo || Origin - Size > Hi)
        return NoSlot;
      return (Origin - Lo) / Size - 1;
    }
    // A slot has to end in the address space.
    Hi = std::min(Hi, UINT64_MAX - Size + 1);
    if (Origin < Lo || Origin > Hi)
      return NoSlot;
    return (Hi - Origin) / Size;
  }

  /// Addresses of the first \p N slots.
  std::pair<uint64_t, uint64_t> extent(uint64_t N) const {
    if (FromHigh)
      return {Origin - N * Size, Origin};
    return {Origin, Origin + N * Size};
  }
};

/// The slots of one bank that entries have reserved which reach only the
/// slots 0 to D for some D. With them reserved, such entries have distinct
/// slots exactly if each one finds a free slot here.
class ReservedSlots {
  /// Node I + 1 is slot I, node 0 is no slot. The root of a node is the last
  /// free slot that is not after it. Nodes past the end are free.
  std::vector<uint32_t> Parent;

  uint32_t find(uint32_t Node) {
    uint32_t Root = Node;
    while (Root < Parent.size() && Parent[Root] != Root)
      Root = Parent[Root];
    while (Node < Parent.size() && Parent[Node] != Root)
      Node = std::exchange(Parent[Node], Root);
    return Root;
  }

public:
  /// Last free slot that is not after \p Last.
  uint64_t findFree(uint32_t Last) {
    uint32_t Root = find(Last + 1);
    return Root ? Root - 1 : NoSlot;
  }

  void reserve(uint64_t Slot) {
    const uint32_t Node = Slot + 1;
    while (Parent.size() <= Node)
      Parent.push_back(Parent.size());
    Parent[Node] = Node - 1;
  }
};

/// The addresses from \p Backward below \p Address to \p Forward above
/// it.
std::pair<uint64_t, uint64_t> window(uint64_t Address, uint64_t Backward,
                                     uint64_t Forward) {
  return {Address >= Backward ? Address - Backward : 0,
          Address <= UINT64_MAX - Forward ? Address + Forward : UINT64_MAX};
}

Error checkBank(const Bank &B, const Twine &Name) {
  if (B.Begin > B.End)
    return createStringError(errc::invalid_argument,
                             Name + " ends before it begins");
  if (B.Begin % 4 || B.End % 4)
    return createStringError(errc::invalid_argument,
                             Name + " is not aligned to 4 bytes");
  return Error::success();
}

void write(BankUse &Use, uint64_t Address, ArrayRef<uint32_t> Instructions) {
  uint8_t *To = Use.Code.data() + (Address - Use.Begin);
  for (uint32_t Instruction : Instructions) {
    support::endian::write32le(To, Instruction);
    To += 4;
  }
}

} // namespace

StringRef EntryRedirect::getRouteKindName(RouteKind Kind) {
  switch (Kind) {
  case RouteKind::Direct:
    return "direct branch";
  case RouteKind::Island:
    return "branch island";
  case RouteKind::IslandReach:
    return "no branch island in reach of the original code";
  case RouteKind::LandingReach:
    return "no landing in reach of the new code";
  case RouteKind::AdrpReach:
    return "no landing in reach of the branch islands";
  case RouteKind::IslandCapacity:
    return "no room for a branch island";
  case RouteKind::LandingCapacity:
    return "no room for a landing";
  case RouteKind::Invalid:
    return "invalid addresses";
  }
  llvm_unreachable("unknown kind of route");
}

Expected<Plan> EntryRedirect::planRoutes(ArrayRef<Entry> Entries,
                                         const Bank &IslandBank,
                                         ArrayRef<Bank> LandingBanks,
                                         const RawCodeHandler &RawCode) {
  const RawCodeHandler::RedirectLayout &Layout = RawCode.getRedirectLayout();
  const RawCodeHandler::BranchRange Branch = RawCode.getBranchRange();
  const uint64_t IslandSize = Layout.IslandSize;
  const uint64_t LandingSize = Layout.LandingSize;
  if (Entries.size() > UINT32_MAX)
    return createStringError(errc::invalid_argument,
                             "too many entries to redirect");
  if (Error E = checkBank(IslandBank, "the bank of branch islands"))
    return std::move(E);
  // Banks that have addresses, in address order.
  std::vector<std::pair<uint64_t, uint64_t>> Reserved;
  if (IslandBank.Begin != IslandBank.End)
    Reserved.push_back({IslandBank.Begin, IslandBank.End});
  for (const Bank &B : LandingBanks) {
    if (Error E = checkBank(B, "a bank of landings"))
      return std::move(E);
    if (B.Begin != B.End)
      Reserved.push_back({B.Begin, B.End});
  }
  llvm::sort(Reserved);
  for (size_t I = 1; I < Reserved.size(); ++I)
    if (Reserved[I - 1].second > Reserved[I].first)
      return createStringError(errc::invalid_argument,
                               "banks of branch islands and landings overlap");
  auto IsReserved = [&](uint64_t Address) {
    auto It = llvm::upper_bound(
        Reserved, Address,
        [](uint64_t A, const std::pair<uint64_t, uint64_t> &B) {
          return A < B.first;
        });
    return It != Reserved.begin() && Address < std::prev(It)->second;
  };

  Plan P;
  P.Routes.resize(Entries.size());
  P.LandingUse.resize(LandingBanks.size());

  // Entries with usable addresses. The original entries are multiples of 4,
  // so the instructions that replace them only overlap if two are the same.
  std::vector<uint32_t> Valid;
  Valid.reserve(Entries.size());
  for (uint32_t I = 0; I < Entries.size(); ++I) {
    const Entry &E = Entries[I];
    if (E.OldAddress % 4 == 0 && E.CopyAddress % 4 == 0 &&
        E.OldAddress != E.CopyAddress && !IsReserved(E.OldAddress) &&
        !IsReserved(E.CopyAddress))
      Valid.push_back(I);
  }
  // Entries that get branch islands first come first.
  auto ComesFirst = [&](uint32_t A, uint32_t B) {
    if (Entries[A].ExecCount != Entries[B].ExecCount)
      return Entries[A].ExecCount > Entries[B].ExecCount;
    if (Entries[A].OldAddress != Entries[B].OldAddress)
      return Entries[A].OldAddress < Entries[B].OldAddress;
    return A < B;
  };
  llvm::sort(Valid, [&](uint32_t A, uint32_t B) {
    if (Entries[A].OldAddress != Entries[B].OldAddress)
      return Entries[A].OldAddress < Entries[B].OldAddress;
    return ComesFirst(A, B);
  });

  std::vector<uint32_t> Far;
  for (size_t I = 0; I < Valid.size(); ++I) {
    const Entry &E = Entries[Valid[I]];
    if (I && Entries[Valid[I - 1]].OldAddress == E.OldAddress)
      continue;
    Route &R = P.Routes[Valid[I]];
    if (std::optional<uint32_t> Direct =
            RawCode.encodeBranch(E.OldAddress, E.CopyAddress)) {
      R.Kind = RouteKind::Direct;
      R.Branch = *Direct;
    } else {
      // Until it has an island.
      R.Kind = RouteKind::IslandReach;
      Far.push_back(Valid[I]);
    }
  }
  llvm::sort(Far, ComesFirst);

  const Slots Islands(IslandBank, IslandSize);
  std::vector<Slots> Landings;
  for (const Bank &B : LandingBanks)
    Landings.emplace_back(B, LandingSize);

  // An entry that reaches the slots 0 to D of a bank and more of them than
  // there are far entries reaches every slot that can be used.
  const uint64_t NumFar = Far.size();

  // The last slot of each bank of landings that every island that can be
  // used reaches: at most one island for each far entry, and no more than
  // the bank of islands has. An island reaches the pages around the page of
  // one of its instructions.
  std::vector<uint64_t> LastForAdrp(Landings.size(), NoSlot);
  const uint64_t MaxIslands =
      std::max<uint64_t>(std::min(Islands.Capacity, NumFar), 1);
  if (Islands.lastInRange(0, UINT64_MAX) != NoSlot) {
    const uint64_t NumIslands =
        std::min(MaxIslands, Islands.lastInRange(0, UINT64_MAX) + 1);
    const auto [Lowest, End] = Islands.extent(NumIslands);
    const uint64_t PageSize = Layout.PageSize;
    const uint64_t NumPages = UINT64_MAX / PageSize + 1;
    const uint64_t LowPage = (Lowest + Layout.IslandPageOffset) / PageSize;
    const uint64_t HighPage =
        (End - IslandSize + Layout.IslandPageOffset) / PageSize;
    const uint64_t FirstPage =
        HighPage > Layout.PagesBackward ? HighPage - Layout.PagesBackward : 0;
    const uint64_t LastPage =
        std::min(LowPage + Layout.PagesForward, NumPages - 1);
    if (FirstPage <= LastPage)
      for (size_t B = 0; B < Landings.size(); ++B)
        LastForAdrp[B] = Landings[B].lastInRange(
            FirstPage * PageSize, LastPage * PageSize + (PageSize - 1));
  }

  struct Assigned {
    uint32_t Index;
    uint32_t Bank;
    /// Last slots that the entry reaches.
    uint64_t LastIsland;
    uint64_t LastLanding;
  };
  std::vector<Assigned> Chosen;
  ReservedSlots ReservedIslands;
  std::vector<ReservedSlots> ReservedLandings(Landings.size());
  std::vector<uint64_t> NumLandings(Landings.size());

  // Find a slot for an entry that reaches the slots 0 to Last. An entry that
  // reaches all slots that can be used has one, as there are no more entries
  // than such slots.
  auto IsLimited = [&](uint64_t Last) { return Last < NumFar - 1; };
  auto HasSlot = [&](ReservedSlots &Reservations, uint64_t Last) {
    return !IsLimited(Last) || Reservations.findFree(Last) != NoSlot;
  };
  auto Reserve = [&](ReservedSlots &Reservations, uint64_t Last) {
    if (IsLimited(Last))
      Reservations.reserve(Reservations.findFree(Last));
  };

  for (uint32_t Index : Far) {
    const Entry &E = Entries[Index];
    RouteKind &Kind = P.Routes[Index].Kind;

    // The slots that the branch at the original entry reaches.
    const auto [OldLo, OldHi] =
        window(E.OldAddress, Branch.Backward, Branch.Forward);
    const uint64_t LastIsland = Islands.lastInRange(OldLo, OldHi);
    if (LastIsland == NoSlot) {
      Kind = RouteKind::IslandReach;
      continue;
    }

    // The slots with a landing whose branch reaches the new code.
    const auto [CopyLo, CopyHi] =
        window(E.CopyAddress, Branch.Forward + Layout.LandingBranchOffset,
               Branch.Backward - Layout.LandingBranchOffset);
    bool ReachesCopy = false;
    bool ReachedByAdrp = false;
    bool IsFull = false;
    bool CopyLimits = false;
    size_t Bank = Landings.size();
    uint64_t LastLanding = NoSlot;
    for (size_t B = 0; B < Landings.size(); ++B) {
      const uint64_t Last = Landings[B].lastInRange(CopyLo, CopyHi);
      if (Last == NoSlot)
        continue;
      ReachesCopy = true;
      if (LastForAdrp[B] == NoSlot)
        continue;
      ReachedByAdrp = true;
      if (!HasSlot(ReservedLandings[B], std::min(Last, LastForAdrp[B]))) {
        CopyLimits |= Last <= LastForAdrp[B];
        continue;
      }
      if (NumLandings[B] == Landings[B].Capacity) {
        IsFull = true;
        continue;
      }
      Bank = B;
      LastLanding = std::min(Last, LastForAdrp[B]);
      break;
    }

    // The reasons that a larger bank does not change come first. Of the two
    // that a larger bank changes, the bank of islands comes first: an entry
    // that finds the bank of islands and its banks of landings full is reported
    // as IslandCapacity, although it needs a free landing as well.
    if (!ReachesCopy)
      Kind = RouteKind::LandingReach;
    else if (!ReachedByAdrp)
      Kind = RouteKind::AdrpReach;
    else if (!HasSlot(ReservedIslands, LastIsland))
      Kind = RouteKind::IslandReach;
    else if (Bank == Landings.size() && !IsFull)
      Kind = CopyLimits ? RouteKind::LandingReach : RouteKind::AdrpReach;
    else if (Chosen.size() == Islands.Capacity)
      Kind = RouteKind::IslandCapacity;
    else if (Bank == Landings.size())
      Kind = RouteKind::LandingCapacity;
    else {
      Kind = RouteKind::Island;
      Reserve(ReservedIslands, LastIsland);
      Reserve(ReservedLandings[Bank], LastLanding);
      ++NumLandings[Bank];
      Chosen.push_back(
          {Index, static_cast<uint32_t>(Bank), LastIsland, LastLanding});
    }
  }

  // Use the first slots of each bank. The entries that do not reach all of
  // the used slots come first, in the order of the last slot they reach:
  // with that order each one has a slot that it reaches, as they have
  // distinct slots in some order. Chosen is in the order of the far entries.
  auto Place = [](std::vector<const Assigned *> &Users,
                  uint64_t Assigned::*Last) {
    const uint64_t LastUsed = Users.size() - 1;
    llvm::stable_sort(Users, [&](const Assigned *A, const Assigned *B) {
      return std::min(A->*Last, LastUsed) < std::min(B->*Last, LastUsed);
    });
  };
  auto SetUse = [](BankUse &Use, const Slots &S, uint64_t N) {
    std::tie(Use.Begin, Use.End) = S.extent(N);
    Use.Code.resize(N * S.Size);
  };

  std::vector<const Assigned *> Users;
  for (const Assigned &A : Chosen)
    Users.push_back(&A);
  if (!Users.empty())
    Place(Users, &Assigned::LastIsland);
  SetUse(P.IslandUse, Islands, Users.size());
  for (size_t I = 0; I < Users.size(); ++I) {
    Route &R = P.Routes[Users[I]->Index];
    R.Island = Islands.address(I);
    R.LandingBank = Users[I]->Bank;
  }
  for (size_t B = 0; B < Landings.size(); ++B) {
    Users.clear();
    for (const Assigned &A : Chosen)
      if (A.Bank == B)
        Users.push_back(&A);
    if (!Users.empty())
      Place(Users, &Assigned::LastLanding);
    SetUse(P.LandingUse[B], Landings[B], Users.size());
    for (size_t I = 0; I < Users.size(); ++I) {
      Route &R = P.Routes[Users[I]->Index];
      R.Landing = Landings[B].address(I);
    }
  }

  // Encode with the final addresses. This checks every displacement again.
  for (const Assigned &A : Chosen) {
    const Entry &E = Entries[A.Index];
    Route &R = P.Routes[A.Index];
    const std::optional<uint32_t> ToIsland =
        RawCode.encodeBranch(E.OldAddress, R.Island);
    const auto Island = RawCode.encodeIsland(R.Island, R.Landing);
    const auto Landing = RawCode.encodeLanding(R.Landing, E.CopyAddress);
    if (!ToIsland || !Island || !Landing)
      return createStringError(errc::invalid_argument,
                               "internal error: a branch island for 0x" +
                                   Twine::utohexstr(E.OldAddress) +
                                   " is out of reach");
    assert(4 * Island->size() == IslandSize &&
           4 * Landing->size() == LandingSize &&
           "unexpected size of a branch island or of a landing");
    R.Branch = *ToIsland;
    write(P.IslandUse, R.Island, *Island);
    write(P.LandingUse[A.Bank], R.Landing, *Landing);
  }

  for (const Route &R : P.Routes)
    ++P.NumRoutes[static_cast<unsigned>(R.Kind)];
  return std::move(P);
}
