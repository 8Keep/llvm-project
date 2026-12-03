//===- bolt/Passes/EntryRedirect.h - Redirect function entries --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Plans how the original entry of each function of an image reaches the new
// code of the function. This is how functions are entered when the code of
// the input keeps its addresses (CodeMovementMode::EntryRedirect).
//
// A redirected entry is replaced by one instruction: a branch to the new code
// if the branch reaches it, and a branch to a branch island (island) otherwise.
// An entry for which no route fits is left as it is.
//
// An island is in a bank of islands close to the original code, in space
// that the input does not use. It continues at a landing, which can be far
// away. A landing is in a bank of landings close to the new code, and
// branches to it.
//
// The new code is entered with every register, the stack pointer and the flags
// as they were at the original entry. Between an island and its landing, the
// stack pointer is below the caller's.
//
// The target provides the instructions of the branch, of an island and of a
// landing, with their sizes and ranges (RawCodeHandler::encodeBranch(),
// encodeIsland(), encodeLanding(), getBranchRange() and getRedirectLayout()).
// The planner only works with addresses. It does not depend on the format of
// the file, and the caller writes the instructions.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_ENTRY_REDIRECT_H
#define BOLT_PASSES_ENTRY_REDIRECT_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include <array>
#include <cstdint>
#include <vector>

namespace llvm {
namespace bolt {

class RawCodeHandler;

namespace EntryRedirect {

/// From which end of a bank its slots are used.
enum class BankFill : uint8_t {
  /// Slot I starts at Begin + I * size.
  FromLow,
  /// Slot I starts at End - (I + 1) * size.
  FromHigh,
};

/// Reserved addresses [Begin, End) for islands or for landings. Begin and End
/// are multiples of 4 and banks do not overlap. A bank can be empty. The
/// slots that a plan uses are slots 0 to N - 1, without gaps.
struct Bank {
  uint64_t Begin = 0;
  uint64_t End = 0;
  BankFill Fill = BankFill::FromLow;
};

/// A function entry to redirect.
struct Entry {
  /// Address of the original entry: 4 bytes of it are replaced.
  uint64_t OldAddress = 0;
  /// Address of the new code.
  uint64_t CopyAddress = 0;
  /// Entries with a higher count get islands first; of entries with the same
  /// count the one with the lower OldAddress.
  uint64_t ExecCount = 0;
};

enum class RouteKind : uint8_t {
  /// A branch to the new code at the original entry.
  Direct,
  /// A branch to an island at the original entry.
  Island,
  // The others leave the original entry as it is.
  /// No slot of the bank of islands is in the range of a branch from the
  /// original entry, or entries that come first and cannot use another slot
  /// have all of them. A larger bank does not help.
  IslandReach,
  /// No slot of a bank of landings is in the range of a branch to the new
  /// code, or entries that come first and cannot use another slot have all
  /// of them. A larger bank does not help.
  LandingReach,
  /// As LandingReach, but the slots that are in the range of a branch to the
  /// new code extend past the ones that the islands reach.
  AdrpReach,
  /// A free slot in the bank of islands is missing. This reason comes
  /// before LandingCapacity: it is also the reason for an entry that finds
  /// the banks of landings full as well, which a larger bank of islands
  /// alone does not help.
  IslandCapacity,
  /// Only a free slot in a bank of landings is missing.
  LandingCapacity,
  /// An address is not a multiple of 4, the new code is at the original
  /// entry, an address is inside a bank, or a valid entry that comes first
  /// has the same OldAddress: of the valid entries with one OldAddress the
  /// one with the highest ExecCount gets a route, the first of them if
  /// several have that count. A bug of the caller.
  Invalid,
};
constexpr unsigned NumRouteKinds = 8;

/// Name of a kind for messages.
StringRef getRouteKindName(RouteKind Kind);

struct Route {
  RouteKind Kind = RouteKind::Invalid;
  /// The instruction to write to OldAddress (little endian). 0 unless
  /// isRedirected().
  uint32_t Branch = 0;
  /// For Island: index of the bank of landings, and the addresses of the
  /// island and of the landing.
  uint32_t LandingBank = 0;
  uint64_t Island = 0;
  uint64_t Landing = 0;

  bool isRedirected() const {
    return Kind == RouteKind::Direct || Kind == RouteKind::Island;
  }
};

/// The part of a bank that a plan uses.
struct BankUse {
  /// Addresses of the used slots: one range at the end of the bank that its
  /// slots are used from. Begin == End if no slot is used.
  uint64_t Begin = 0;
  uint64_t End = 0;
  /// The code of [Begin, End).
  SmallVector<uint8_t, 0> Code;
};

struct Plan {
  /// One route for each entry, in the order of the entries.
  std::vector<Route> Routes;
  BankUse IslandUse;
  /// One for each bank of landings, in the order of the banks.
  std::vector<BankUse> LandingUse;
  /// Number of entries of each kind.
  std::array<uint64_t, NumRouteKinds> NumRoutes = {};

  uint64_t count(RouteKind Kind) const {
    return NumRoutes[static_cast<unsigned>(Kind)];
  }
  uint64_t getNumRedirected() const {
    return count(RouteKind::Direct) + count(RouteKind::Island);
  }
  /// Entries that a branch does not reach from the original entry.
  uint64_t getNumFar() const {
    return Routes.size() - count(RouteKind::Direct) - count(RouteKind::Invalid);
  }
};

/// Choose a route for each entry. \p RawCode has the instructions, the
/// sizes and the ranges of the target.
///
/// Far entries are processed in order of descending ExecCount, then ascending
/// OldAddress. An entry gets an island if that leaves a valid route to every
/// entry that came before. It uses the first bank of \p LandingBanks that has a
/// slot for it. In each bank the used slots are slots 0 to N - 1: first the
/// entries that reach only some of them, the ones that reach the fewest first,
/// then the others in the order above.
///
/// An island reaches a bank of landings only if every island that the plan
/// could use reaches it, and an entry reaches a bank only through slot 0 and
/// the slots that follow it.
///
/// Every displacement is checked with the final addresses. Fails only if the
/// banks are not valid or there are 2^32 entries or more.
Expected<Plan> planRoutes(ArrayRef<Entry> Entries, const Bank &IslandBank,
                          ArrayRef<Bank> LandingBanks,
                          const RawCodeHandler &RawCode);

} // namespace EntryRedirect
} // namespace bolt
} // namespace llvm

#endif
