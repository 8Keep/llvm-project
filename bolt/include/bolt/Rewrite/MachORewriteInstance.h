//===- bolt/Rewrite/MachORewriteInstance.h - MachO rewriter -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A linked Mach-O image lacks complete static relocation information. Keep
// the input code and data at their addresses, emit selected functions into a
// new segment and redirect their original entries to the new code.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_REWRITE_INSTANCE_H
#define BOLT_REWRITE_MACHO_REWRITE_INSTANCE_H

#include "bolt/Core/Linker.h"
#include "bolt/Passes/EntryRedirect.h"
#include "bolt/Passes/LoadsFromCode.h"
#include "bolt/Rewrite/MachODyldInfo.h"
#include "bolt/Rewrite/MachOSkippedFunctions.h"
#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "bolt/Rewrite/MachOWriter.h"
#include "bolt/Rewrite/RewriteInstanceBase.h"
#include "bolt/Utils/NameResolver.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/Error.h"
#include <memory>
#include <optional>
#include <string>

namespace llvm {
namespace object {
class MachOObjectFile;
} // namespace object

namespace bolt {

class BinaryContext;
class BinaryFunction;
class EntryValueAnalysis;
class JITLinkLinker;
class JumpTableBoundsAnalysis;
namespace macho_hooks {
struct ExitHookPlan;
} // namespace macho_hooks

class MachORewriteInstance : public RewriteInstanceBase {
  class SelectOutputFunctions;
  object::MachOObjectFile *InputFile;

  NameResolver NR;

  std::unique_ptr<BOLTLinker> Linker;

  std::unique_ptr<MachOWriter> Writer;

  /// The information that the input gives the loader about its pointers and its
  /// imports.
  MachODyldInfo DyldInfo;

  /// The segments that the output adds to the input, complete after
  /// finalizeLinkedCode().
  std::vector<MachOWriter::Segment> NewSegments;

  /// The unwind information of the input and of the new code.
  MachOUnwindRewriter Unwind;

  /// The jump tables that the functions use.
  std::unique_ptr<JumpTableBoundsAnalysis> JumpTables;

  /// The analysis of what the code of the input does with the values that
  /// registers have when it is entered.
  std::unique_ptr<EntryValueAnalysis> EntryValues;

  /// Functions without unwind information that are emitted only if code that
  /// is known to be code calls them.
  DenseSet<const BinaryFunction *> UnconfirmedFunctions;

  /// Functions that are skipped because they were not selected: they are not in
  /// the profile, or the options exclude them.
  DenseSet<const BinaryFunction *> UnselectedFunctions;

  /// The functions for which examineJumpTableUsers() built a control flow
  /// graph, until dropExaminedFunctions() discards it.
  std::vector<BinaryFunction *> ExaminedFunctions;

  /// The bytes of the code sections that the code appears to load.
  LoadsFromCode LoadedCode;

  /// Functions with a pointer in data to an address inside them other than
  /// their start.
  DenseSet<const BinaryFunction *> FunctionsWithInteriorPointers;

  /// Functions with instructions that their entry does not lead to. Empty
  /// with --macho-reuse-unwind-entries=0, which does not read it.
  DenseSet<const BinaryFunction *> FunctionsWithUnreachedCode;

  /// The number and the size of the functions that are skipped, by reason.
  SkippedFunctions Skipped;

  /// Address of the Mach-O header.
  uint64_t ImageBase{0};

  /// Address range of the new segment and of the code in it.
  uint64_t NewSegmentAddress{0};
  uint64_t NewSegmentEndAddress{0};
  uint64_t NewCodeEndAddress{0};
  // Prefer named code, but not at the expense of fitting the unwind table.
  unsigned CodeSections{0};
  // Reserve both writable section headers until the linked contents are known.
  unsigned DataSections{2};
  // Address and byte capacity of the landing areas reserved during VM layout.
  std::vector<std::pair<uint64_t, uint64_t>> LandingAreas;
  uint64_t DataSegmentAddress{0};
  uint64_t DataSegmentEndAddress{0};
  uint64_t StartupAddress{0};
  std::unique_ptr<macho_hooks::ExitHookPlan> ExitHooks;
  // A fixed slot may have unexecuted padding after its last instruction.
  struct HookUnwindRange {
    CompactUnwindEntry Entry;
    uint64_t End;
  };
  std::vector<HookUnwindRange> HookUnwind;
  uint64_t getExitWrapperAddress(size_t Index) const;
  BinaryFunction *ManualDumpFunction{nullptr};
  Error findManualDumpFunction();
  bool hasFrontHooks() const;
  uint64_t reservedHookBytes() const;
  uint64_t getManualWrapperAddress() const;

  /// Name of the segment that holds the code emitted by BOLT.
  static StringRef getBOLTSegmentName() { return "__BOLT"; }

  /// Skip \p Function and record \p Reason.
  void skipFunction(BinaryFunction &Function, SkipReason Reason);

  /// Remove the functions that are no longer emitted from the list of the
  /// functions of the output. A step that skips functions after the passes have
  /// made that list calls this.
  void removeSkippedFromOutput();

  /// Return the reason why \p Function cannot be emitted at a new address,
  /// independently of the selection of functions, if there is one: the location
  /// of its code, the references to it, its unwind information, or its
  /// instructions. Otherwise set \p FunctionEntry to the entry of the unwind
  /// table for the function. A function without unwind information that passes
  /// is recorded as one that a call has to confirm.
  std::optional<SkipReason> findMoveObstacle(BinaryFunction &Function,
                                             CompactUnwindEntry &FunctionEntry);

  /// Build a control flow graph for the skipped functions for which the jump
  /// table analysis needs one: a jump table of a function that is emitted can
  /// end where the table of such a function starts, and only the graph of that
  /// function confirms the start of its table. Must be called when the
  /// functions that are emitted have their graphs, before the jump tables are
  /// verified. \p EnteredInside are the functions for which
  /// findFunctionsEnteredInside() found, or could not rule out, an entry that
  /// the control flow graph of the function does not have: they are not
  /// examined.
  void
  examineJumpTableUsers(const DenseSet<const BinaryFunction *> &EnteredInside);

  /// Disassemble \p Function, which is skipped, register its jump tables and
  /// build its control flow graph, the way it is done for a function that is
  /// emitted. Return false if the function is skipped for another reason than
  /// the selection, if findMoveObstacle() has a reason to skip it, or if its
  /// graph cannot be built: what was built for the function is discarded, and
  /// it stays ignored.
  bool examineFunction(BinaryFunction &Function);

  /// Discard what examineJumpTableUsers() built for its functions: none of it
  /// is emitted or examined by a pass.
  void dropExaminedFunctions();

  /// Return the register that holds the number of a system call.
  MCPhysReg getSystemCallNumberReg() const;

  /// Collect the evidence that the unwind table, the code and the data of the
  /// image give about the addresses in its code sections and about their use.
  /// Reject an image whose pointers cannot be read.
  Error collectCodeReferences();

  /// Reject an image with a part that refers to addresses of its code in a
  /// way that BOLT cannot update.
  Error checkRuntimeMetadata() const;

  /// Decide which of the functions without unwind information are emitted.
  void confirmFunctionsWithoutUnwindInfo();

  /// Skip the functions of a code section other than __TEXT,__text if the image
  /// has the address of the end of the section.
  void checkSectionBounds();

  /// Return a reason why \p Function, which has no unwind information, cannot
  /// be confirmed to be a function, if there is one.
  std::optional<SkipReason>
  checkFunctionWithoutUnwindInfo(const BinaryFunction &Function);

  /// Skip functions so that the unwind table does not have to name more
  /// personality routines than it can.
  void limitPersonalities();

  /// Skip the functions that have an exception table for a personality routine
  /// other than the ones that are known to read the format of the tables that
  /// BOLT writes. Reject an image whose bound pointers cannot be read.
  Error checkPersonalities();

  using UnwindRange = MachOUnwindRewriter::UnwindRange;
  using BankRanges = MachOUnwindRewriter::BankRanges;

  /// Return the functions that have an instruction which no path from an
  /// entry of the function leads to, and that is not a trap: code that
  /// something else enters.
  DenseSet<const BinaryFunction *> findFunctionsWithUnreachedCode() const;

  /// The kinds of entry into the inside of a function that
  /// findFunctionsEnteredInside() counts.
  enum class InsideEntries {
    /// Every entry that the image shows.
    All,
    /// The entries that the control flow graph of the function can lack. Code
    /// that the entries of a function do not lead to does not count as an
    /// entry.
    NotInGraph,
  };

  /// Return the functions whose code in the input can be entered at another
  /// address than its start, as far as the image shows: a symbol, an exported
  /// symbol or an initializer of the image is inside it, code outside of it
  /// branches there, code forms an address inside it, an exception table of
  /// another function has a landing pad there, or it has code that its entry
  /// does not lead to. With InsideEntries::All, BOLT found no other entry into
  /// the input code of a function that is not in the result, and expects that
  /// this code does not run once the entry of the function is redirected. With
  /// InsideEntries::NotInGraph, the result has the functions whose control flow
  /// graph may lack an entry that the image shows: such a graph is not used to
  /// confirm a jump table.
  DenseSet<const BinaryFunction *>
  findFunctionsEnteredInside(InsideEntries Entries) const;

  /// Skip functions if the unwind table of the output has no room to describe
  /// their new code. Reject an input whose header cannot describe the new code.
  Error limitUnwindInfo();

  /// Name the stubs that the linker created for the functions of other images
  /// the way BOLT names the entries of a procedure linkage table, and record
  /// them in the CodeEvidence of the BinaryContext.
  void registerStubNames();

  /// Skip the functions with a branch that may need a stub that changes x16, if
  /// the code that the branch goes to can read the value that x16 has when it
  /// is entered, or if a caller of the function can read x16 after the call.
  /// Set FarStubsAreSafe.
  void checkFarBranches();

  /// Return an upper bound of the address at which the new code ends if its
  /// functions have at most \p MaxNewCodeSize bytes (see
  /// FarStubSafety::getMaxNewCodeSizeWithStubs()). The bound includes the
  /// landings, the code that calls the instrumentation runtime, the runtime
  /// library, and the padding between the sections.
  uint64_t getMaxNewCodeEnd(uint64_t MaxNewCodeSize) const;

  /// Return an upper bound of the number of bytes before the new code of the
  /// functions: at most a landing for each of them, the code that calls the
  /// instrumentation runtime, and the padding before the section.
  uint64_t getMaxFrontBytes() const;

  /// The size of the file of the instrumentation runtime library, which
  /// bounds the code of the library in the output.
  uint64_t RuntimeLibrarySize{0};

  /// True if checkFarBranches() has checked the branches of the functions of
  /// the output: their branches can go through a stub that changes x16. False
  /// if it found that no branch can need a stub and did not check them.
  bool FarStubsAreSafe{false};

  /// Return true if the code at \p Address is a stub that a linker created for
  /// a function of another image. registerStubNames() records the addresses for
  /// which this holds in the CodeEvidence of the BinaryContext, which all other
  /// code uses.
  bool isImportStub(uint64_t Address) const;

  /// Ordinary copies can retain the input table if none of the candidates
  /// with unwind information fit. Used island and landing banks need new rows.
  bool KeepsInputUnwindInfo{false};

  /// Return the size of the load command of the segment for new data, if the
  /// output has one.
  uint64_t getDataSegmentCommandSize() const;

  /// Plan the complete proposed layout with the writer, including the metadata
  /// for new code and the read-write instrumentation segment.
  Expected<MachOWriter::LayoutPlan> planLayout(unsigned CodeSections,
                                               uint64_t Table = 0,
                                               uint64_t Islands = 0) const;

  /// The result of planCodeSections().
  struct CodeSectionPlan {
    /// The bytes that the load commands leave for the unwind table of the
    /// output.
    uint64_t UnwindCapacity{0};
    /// The size of an unwind table for all functions, if a layout can be
    /// planned with it.
    std::optional<uint64_t> UnwindInfoSize;
  };

  /// The advice that a message gives about the room for all functions.
  struct RoomAdvice {
    /// A sentence without its period that says how to link the input for that
    /// room, or why more room does not help this image. Empty if neither is
    /// known.
    std::string Text;
    /// True if Text names an option of the linker.
    bool IsOption{false};
    /// True if Text names a limit of what the option achieves.
    bool HasLimit{false};

    /// Return the start of a sentence that offers \p Alternative, which starts
    /// with a verb, as the other option or as the only one.
    std::string orElse(const Twine &Alternative) const;

    /// Return Text as a sentence that follows another one, with the period
    /// that ends that one, or nothing.
    std::string asNextSentence() const {
      return Text.empty() ? std::string() : ". " + Text;
    }

    /// Return Text as the start of a line, or nothing.
    std::string asLine() const;
  };

  /// The room after the load commands of the input that the new code of all
  /// functions and the redirection of all their entries need, and the limits
  /// that remain with that room.
  struct RoomForAll {
    /// The room, as the value of the linker option -headerpad. 0 if the
    /// image has it.
    uint64_t HeaderPad{0};

    /// True if no function gets new code, whatever the room.
    bool HasNoFunctions{false};

    /// True if the image has no section ordinal left for the section of the
    /// new code.
    bool HasNoSectionOrdinal{false};

    /// True if the unwind table has to keep its address: it cannot use the
    /// room, and the free space after the table can differ from link to link.
    bool UnwindTableKeepsAddress{false};

    /// The reason why the image gets no branch islands, if an entry can need
    /// one and the room has none: a clause.
    std::string NoIslandsReason;

    /// The number of entries that can need a branch island in that room and can
    /// be out of reach of a branch to it.
    uint64_t NumEntriesBeyondIslands{0};

    /// True if the segments of the image with that room can take more
    /// than MaxImageSize.
    bool CanExceedImageSize{false};
  };

  /// Plan the room for all functions, for the messages that say how to link the
  /// input: for the commands of the new segments with the section header of the
  /// new code, for an unwind table for all functions, and for a branch island
  /// for every entry if a branch may not reach the end of the new code from the
  /// code of the input. The room is an upper bound: the functions are those of
  /// this run and the ones that are skipped because a branch of them could need
  /// a stub, which another link can make eligible; the new code is as large as
  /// getMaxNewCodeEnd() says; every entry of the table takes the room of an
  /// entry of a regular page; and the table is after the load commands. With
  /// -v=2, print the bounds. Must be called while the functions have their
  /// control flow graphs.
  Expected<RoomForAll> planRoomForAll() const;

  /// Set RoomForAllFunctions to what planRoomForAll() returns. A layout
  /// that cannot be planned is an error.
  Error findRoomForAll();

  /// Return the advice of a message about the room for all functions: about the
  /// room of the unwind table if \p ForTable is set, about the room for the
  /// load commands and for the redirection of the entries otherwise. Return an
  /// empty advice if the room has not been planned.
  RoomAdvice getAdviceForAll(bool ForTable) const;

  /// Return the rejection of new code that would get no section. \p Advice says
  /// how to link the input for the room of its header, if a link can make that
  /// room.
  static Error rejectSectionlessCode(const RoomAdvice &Advice);

  /// Set InstrumentedFunctions to the functions to which the instrumentation
  /// pass added counters or calls whose targets it records.
  void findInstrumentedFunctions();

  /// The number of functions for which the instrumentation pass prepared
  /// counters or the recording of the targets of calls, and the number of them
  /// that are not in the output. The functions that checkFarBranches() skipped
  /// are in neither number.
  struct InstrumentedCount {
    uint64_t NumWithCounters{0};
    uint64_t NumNotInOutput{0};
  };

  /// Count them. \p IsInOutput returns whether a function is in the output:
  /// while the passes run, a function that is to be emitted, and after them,
  /// one that is emitted.
  InstrumentedCount countInstrumentedFunctions(
      function_ref<bool(const BinaryFunction &)> IsInOutput) const;

  /// Return the rejection of a file for which a pass after the instrumentation
  /// pass removed \p NumWithoutNewCode of the \p NumWithCounters functions with
  /// counters from the output.
  static Error rejectFunctionsWithoutNewCode(uint64_t NumWithoutNewCode,
                                             uint64_t NumWithCounters);

  /// Warn the user of --macho-instrument-partial about what the profile lacks.
  void warnAboutPartialProfile() const;

  /// A function that is skipped because a branch of it could need a
  /// stub that changes a register that the code at its target can read:
  /// its address, and the bound of the size of its new code. Another link
  /// of the input can make it a function that gets new code.
  struct FunctionSkippedForFarStubs {
    uint64_t Address;
    uint64_t MaxNewCodeSize;
  };
  std::vector<FunctionSkippedForFarStubs> FunctionsSkippedForFarStubs;

  /// The room that is named by every message of the run that says how to link
  /// the input, once findRoomForAll() has planned it.
  std::optional<RoomForAll> RoomForAllFunctions;

  /// The functions for whose new code the instrumentation pass prepared
  /// counters or the recording of the targets of calls. A later pass can remove
  /// one from the output.
  DenseSet<const BinaryFunction *> InstrumentedFunctions;

  /// The gaps in the profile of an instrumented output: the instrumented
  /// functions that are skipped because the unwind table has no room for their
  /// new code, which have no counters, with the size of their code; the ones
  /// that a pass removed from the output after the instrumentation pass; and
  /// the functions with counters whose original entry is not redirected: when
  /// called through that entry, these functions run their original code
  /// without counters. An instrumented caller still counts such a call.
  uint64_t NumWithoutTableRoom{0};
  uint64_t SizeWithoutTableRoom{0};
  uint64_t NumWithoutNewCode{0};
  uint64_t NumEntriesNotRedirected{0};

  /// True if entries were not redirected for another reason than the reach of a
  /// branch island: for the lack of room for a branch island or a landing, or
  /// because no landing is in reach. Set when the routes are planned; for an
  /// image that has the room, getAdviceForAll() then gives no reason.
  bool EntriesLackMoreThanReach{false};

  /// The number of entries that were not redirected because no landing is in
  /// reach of their new code or of the branch islands. More room does not help
  /// them.
  uint64_t NumEntriesWithoutLandingInReach{0};

  /// The number of entries that were not redirected because the landings in
  /// reach are taken. Room after the load commands gives such an entry a
  /// landing only if that room is what kept its bank of landings small.
  uint64_t NumEntriesWithoutLanding{0};

  /// Before the passes lay the code out, reject an input whose load commands
  /// have no room for the commands of the new segments, and choose whether
  /// the new code gets a section header: it does, unless the output is
  /// allowed to have code without one and that leaves more room for the
  /// unwind table. \p UnwindInfoSize is the size of a table that describes
  /// all functions.
  Expected<CodeSectionPlan> planCodeSections(uint64_t UnwindInfoSize);

  /// Reject the input if a function is emitted, the new code gets no section
  /// header and the output has to have one.
  Error requireCodeSection(const CodeSectionPlan &Plan) const;

  /// Return true if requireCodeSection() allows a run that emits functions to
  /// continue.
  bool canEmitCode() const;

  /// Install the runtime used by the arm64 Mach-O entry and exit hooks.
  void setInstrumentationRuntime();
  /// The steps of run(). A step that rejects the input or the options with a
  /// line of BOLT's output returns a RejectionError. Not every failure is
  /// returned this way: buildFunctionsCFG(), the errors of the instrumentation
  /// runtime and code that is shared with the other rewriters terminate
  /// llvm-bolt themselves.
  Error runSteps();
  Error discoverStorage();
  /// Reject instrumentation options that conflict with each other or with the
  /// image. For an image that is instrumented, find its entry and decide what
  /// makes the runtime write the profile when the program ends.
  Error planInstrumentation();
  Error readSpecialSections();
  Error adjustCommandLineOptions();
  Error discoverFileObjects();
  Error readUnwindInfo();
  Error preprocessProfileData();
  Error selectFunctionsToProcess();
  Error disassembleFunctions();
  Error processProfileDataPreCFG();
  void buildFunctionsCFG();
  Error processProfileData();
  Error postProcessFunctions();
  /// Reserve the room at the front of the new segment that has to be known
  /// before the branches are relaxed. Reject an image whose layout cannot be
  /// planned or that has no addresses left for this room.
  Error prepareLandingAreas();
  Error runOptimizationPasses();
  /// Link \p Object, which has the new code, together with the objects of the
  /// instrumentation runtime. Return an error for an archive that cannot be
  /// read, and the rejections: that of \p MapSections, one for objects that
  /// cannot be linked into a Mach-O image, and one for a link that fails.
  Error linkInstrumentationRuntime(
      JITLinkLinker &JITLinker, MemoryBufferRef Object,
      std::function<Error(BOLTLinker::SectionMapper)> MapSections);
  Error emitAndLink();
  /// Return how many landing slots to reserve after the new code, which is in
  /// \p TextSections from \p Address on: one for each emitted function whose
  /// new code can end out of reach of a branch from the entry of its original
  /// code, and not more than the number of branch islands that the header has
  /// room for.
  Expected<uint64_t> countLandingSlots(ArrayRef<BinarySection *> TextSections,
                                       uint64_t Address) const;
  /// Reserve the room for the code that calls the instrumentation runtime after
  /// the new code, which ends at \p Address, unless that code is placed before
  /// the new code. Return the address after it.
  Expected<uint64_t> reserveInstrumentationHooks(uint64_t Address);
  /// Assign the sections that the linker created their addresses in the new
  /// segments.
  Error mapFileSections(BOLTLinker::SectionMapper MapSection);
  Expected<std::string> buildLinkedUnwindInfo(BankRanges Banks = {}) const;
  Error redirectEntries(std::string &Code, std::string BaseTable,
                        uint64_t &NumRedirected);

  /// Add the entries that instrumentation redirects to \p Count, and set
  /// \p Far if a branch does not reach from a stub of an exit function to
  /// the new segment.
  void countInstrumentationEntries(uint64_t &Count, bool &Far) const;
  /// Place the instrumentation hooks at the front of the new segment, which is
  /// \p Front, and advance \p Front past them. Return the number of entries of
  /// instrumentation from which a branch does not reach its hook.
  Expected<uint64_t> placeFrontInstrumentationHooks(uint64_t &Front);

  struct InstrumentationRedirects;
  /// Add the entries that instrumentation redirects to \p Entries, after
  /// the entries of the functions: the stubs of the exit functions, then the
  /// function that is replaced by a profile dump. Return the index of the
  /// entry after the exit stubs, and set \p NeedsIslands if a branch does
  /// not reach from one of the entries to its new code.
  size_t addInstrumentationEntries(std::vector<EntryRedirect::Entry> &Entries,
                                   bool &NeedsIslands) const;
  /// Check the \p Routes of the entries that instrumentation added to \p
  /// Entries from \p NumFunctions on. An entry that the user requested and that
  /// cannot be redirected is an error.
  Expected<InstrumentationRedirects> checkInstrumentationRedirects(
      ArrayRef<EntryRedirect::Entry> Entries, const EntryRedirect::Plan &Routes,
      size_t NumFunctions, size_t ExitEnd,
      const MachOWriter::LayoutPlan &Layout, const std::string &Table) const;
  /// Report to the user which exits of the program write a profile.
  void printInstrumentationRedirects(const InstrumentationRedirects &Hooks,
                                     const EntryRedirect::Plan &Routes,
                                     size_t ExitEnd) const;
  /// Give \p Code, the segment for the new code and its read-only data, and \p
  /// Data, the segment for the data of the instrumentation runtime, their
  /// addresses and the contents that the linker gave their sections.
  Error createNewSegments(MachOWriter::Segment &Code,
                          MachOWriter::Segment &Data);
  /// Build the code that calls the instrumentation runtime for the addresses
  /// that the linker gave the runtime, and put it into the room that the
  /// layout left for it in \p Code. Complete \p Data.
  Error installInstrumentationHooks(MachOWriter::Segment &Code,
                                    MachOWriter::Segment &Data);
  /// Decide whether the new code gets a section header and symbols, now that
  /// the size of the unwind table is known, and reject an output that the
  /// options do not allow.
  Error chooseCodeSections(uint64_t NumEmitted, uint64_t UnwindInfoSize);
  /// Give \p Code the section headers that were decided on. The entries
  /// have to be redirected first: that step decides whether the read-only
  /// data after the code gets a header of its own.
  void addCodeSections(MachOWriter::Segment &Code) const;
  /// Complete what the output adds to the input, now that the new code has
  /// its addresses: the contents of the new segments, the unwind table, and
  /// the branches from the entries of the original code to the new code.
  Error finalizeLinkedCode();
  /// Register the code that calls the instrumentation runtime with the
  /// writer: the startup code as the entry of the image, and for each piece
  /// a function start and, if the new code has a section, a symbol.
  void registerInstrumentationHooks();
  /// Register the new code of the functions with the writer: for each
  /// fragment a function start and, if the new code has a section, a symbol
  /// with the name of the function.
  void registerNewCode();
  /// Give the writer the new segments, with the symbols and the function
  /// starts of their code, and write the output file.
  Error rewriteFile();
  void printStatistics() const;

public:
  // This constructor has complex initialization that can fail during
  // construction. Constructors can’t return errors, so clients must test \p Err
  // after the object is constructed. Use `create` method instead.
  MachORewriteInstance(object::MachOObjectFile *InputFile, StringRef ToolPath,
                       raw_ostream &Stdout, raw_ostream &Stderr, Error &Err);

  static Expected<std::unique_ptr<MachORewriteInstance>>
  create(object::MachOObjectFile *InputFile, StringRef ToolPath,
         raw_ostream &Stdout = outs(), raw_ostream &Stderr = errs());

  /// Return the name of an option on the command line that only this rewriter
  /// reads, or an empty string. Such an option is an error for an input that
  /// another rewriter handles.
  static StringRef findOwnOptionOnCommandLine();

  ~MachORewriteInstance() override;

  Error setProfile(StringRef FileName) override;

  /// Run all the necessary steps to read, optimize and rewrite the binary.
  Error run() override;
};

} // namespace bolt
} // namespace llvm

#endif
