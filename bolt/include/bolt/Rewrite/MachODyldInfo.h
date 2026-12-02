//===- bolt/Rewrite/MachODyldInfo.h - MachO pointers, imports ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The information that a linked Mach-O image gives the loader about its
// pointers and about the functions of other images that it uses: the bind and
// rebase opcodes, the exported symbols, the segments that the location of a
// pointer is relative to, and the stubs.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_DYLD_INFO_H
#define BOLT_REWRITE_MACHO_DYLD_INFO_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace llvm {
namespace object {
class MachOObjectFile;
} // namespace object

namespace bolt {

/// The information that a linked image gives dyld about its pointers and
/// symbols: the binds and rebases, the exported symbols and the import stubs.
class MachODyldInfo {
public:
  /// Read the segments of \p Obj, which has to be a 64-bit image: its
  /// segments, sections and symbols are read as such. The object has to
  /// outlive this. It is not changed: libObject walks the chained fixups in
  /// a function that is not const.
  explicit MachODyldInfo(object::MachOObjectFile &Obj);

  /// A stub that the linker created for the calls to a function of another
  /// image: an entry of a section of stubs for which the indirect symbol table
  /// has the index of a symbol.
  struct ImportStub {
    uint64_t Address{0};
    uint64_t Size{0};
    /// The name of the symbol as the symbol table has it, if it can be read.
    std::optional<StringRef> Name;
    /// True if the image imports the symbol from a library whose install name
    /// starts with /usr/lib/ or /System/Library/; the library is not opened. A
    /// function of the same name in another library can be another function,
    /// and an image that does not name the library of a symbol can get the
    /// function from any library.
    bool IsSystemImport{false};
  };

  /// Call \p Callback for the stubs of the image, in the order of their
  /// sections and of their addresses. The caller has to have checked the
  /// indirect symbols of the stub sections: libObject ends the program for
  /// one that is no index of the symbol table. The stubs of a section whose
  /// indirect symbols are after the end of their table are left out.
  void forEachImportStub(function_ref<void(const ImportStub &)> Callback) const;

  /// Return true if the code at \p Offset of \p Contents, the contents of a
  /// section of stubs, starts like the stubs that linkers create. \p Offset
  /// has to be an offset inside \p Contents.
  static bool isImportStubCode(StringRef Contents, uint64_t Offset);

  /// The streams of opcodes of LC_DYLD_INFO and LC_DYLD_INFO_ONLY that name
  /// the pointers for dyld to write.
  enum class FixupStream { Rebase, Bind, WeakBind, LazyBind };

  /// A pointer that a stream of opcodes names.
  struct Fixup {
    /// The index of the segment of the pointer, in the order of the load
    /// commands, and the offset of the pointer in the segment.
    unsigned Segment{0};
    uint64_t Offset{0};
    /// The other members are those of a bind. The name of the symbol.
    StringRef Name;
    /// The number that dyld adds to the address of the symbol.
    int64_t Addend{0};
    /// The ordinal of the library of the symbol, which counts from 1, or one
    /// of MachO::BIND_SPECIAL_DYLIB_*, which are 0 and negative. A weak bind
    /// names no library and has 0. Whether the image loads as many libraries
    /// as the ordinal says is for the caller to check.
    int32_t Ordinal{0};
    /// MachO::BIND_SYMBOL_FLAGS_*.
    uint8_t Flags{0};
  };

  /// Call \p Callback for every pointer that the opcodes \p Opcodes of the
  /// stream \p Kind name, in the order of the opcodes. Every opcode is
  /// checked before it reports a pointer: the walk ends with an error at the
  /// first byte that is no opcode of the stream or cannot be read, and at an
  /// opcode that names a pointer outside the contents of its segment in the
  /// file. Such an opcode reports nothing; the opcodes before it have reported
  /// theirs. An error that \p Callback returns ends the walk and is returned.
  ///
  /// \p SegmentFileSizes has the size of the contents in the file of every
  /// segment, in the order of the load commands. The last segment is
  /// __LINKEDIT, where dyld writes no pointer. Opcodes can name a pointer
  /// more than once, and one opcode can name as many pointers as its segment
  /// has room for: a caller that has to bound the work counts the pointers
  /// and ends the walk.
  ///
  /// A record of the lazy binds is all that dyld reads when a stub is called
  /// for the first time: it takes no segment, library, symbol or addend from
  /// the preceding record.
  ///
  /// The reader of libObject does not read all that linkers write: it rejects
  /// an addend of ten bytes that ends like a number without a sign, and it adds
  /// the step of the last bind once more at each entry of the weak binds for a
  /// definition that is not weak. It treats the address of the first section of
  /// a segment as its start; LLD writes segments that start before that.
  static Error forEachFixup(FixupStream Kind, ArrayRef<uint8_t> Opcodes,
                            ArrayRef<uint64_t> SegmentFileSizes,
                            function_ref<Error(const Fixup &)> Callback);

  /// Call \p Callback for every pointer that the opcodes of the stream
  /// \p Kind of the image name, as the function above does, with the
  /// segments of the image.
  Error forEachFixup(FixupStream Kind,
                     function_ref<Error(const Fixup &)> Callback) const;

  /// A symbol that an image exports.
  struct ExportedSymbol {
    uint64_t Flags{0};
    /// The offset of the symbol in the image: of a symbol with a resolver
    /// the offset of its stub, of an absolute symbol its value.
    uint64_t Offset{0};
  };

  /// Return the symbol \p Name of the exported symbols \p Trie, if the image
  /// defines it. Like dyld, this looks only at the nodes on the path to the
  /// name. For a trie that was not validated before, the result can be read
  /// from bytes that are no node of it: the lookup keeps its reads inside
  /// \p Trie, not inside the node it is at, and it stops after as
  /// many steps as the trie has bytes.
  static std::optional<ExportedSymbol> lookupExport(ArrayRef<uint8_t> Trie,
                                                    StringRef Name);

  /// Return the address of the pointer at \p SegmentOffset of the segment
  /// with the index \p SegmentIndex, or 0 if the image has no such segment.
  uint64_t getFixupAddress(int32_t SegmentIndex, uint64_t SegmentOffset) const;

  /// Return the names of the symbols of other images that the image binds
  /// the pointers at \p Addresses to, as the chained fixups and the bind
  /// opcodes have them: the weak and the lazy binds are not read. A pointer
  /// that is not bound has no name. The names are in the object. An error
  /// of the chained fixups or of the bind opcodes is returned.
  Expected<DenseMap<uint64_t, StringRef>>
  getBoundNames(const DenseSet<uint64_t> &Addresses) const;

  /// The file offset and the file size of each segment.
  ArrayRef<std::pair<uint64_t, uint64_t>> getSegmentFileRanges() const {
    return SegmentFileRanges;
  }

private:
  object::MachOObjectFile &Obj;
  std::vector<uint64_t> SegmentAddresses;
  std::vector<std::pair<uint64_t, uint64_t>> SegmentFileRanges;
};

} // namespace bolt
} // namespace llvm

#endif
