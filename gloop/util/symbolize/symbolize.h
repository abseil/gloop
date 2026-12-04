// Copyright 2026 Google LLC.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Removing the following header is prohibited as it can introduce undefined
// behavior.
// clang-format off
#include "gloop/enforce_gloop_support.h"
// clang-format on

// Classes for symbolizing stack traces of the current process. This
// works by parsing the currently running executable and its shared
// libraries.

#ifndef THIRD_PARTY_GLOOP_UTIL_SYMBOLIZE_SYMBOLIZE_H__
#define THIRD_PARTY_GLOOP_UTIL_SYMBOLIZE_SYMBOLIZE_H__

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/base/call_once.h"
#include "absl/base/optimization.h"
#include "absl/container/flat_hash_set.h"
#include "absl/flags/declare.h"
#include "absl/hash/hash.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "gloop/base/arena.h"
#include "gloop/base/proc_maps.h"
#include "gloop/strings/util.h"
#include "gloop/util/coding/shrunk-array.h"
#include "gloop/util/symbolize/symbol_map_sink.h"

extern absl::Flag<int> FLAGS_symbol_map_compression_level;

class ProcMapsIterator;

namespace util {
namespace internal {
struct AddressRange {
  uint64_t start = 0;
  uint64_t end = 0;
};

// Resolves symbols for return-address frames in `stack` (querying each frame at
// `pc - 1`), loading only the executable mappings that contain them when the
// process-wide SymbolMap cache has not yet been built and the process has at
// least the minimum number of executable mappings for on-demand loading.
std::vector<std::string> GetSymbolsAtPositionsOnDemand(
    absl::Span<void* const> stack, bool demangle);

// Overrides the minimum number of executable mappings required before
// GetSymbolsAtPositionsOnDemand() loads mappings on demand instead of
// delegating to SymbolMap::GetCached(). Returns the previous threshold.
size_t SetOnDemandMinMappingsForTesting(size_t min_mappings);

// Returns the number of cold on-demand PopulateSymbols() invocations performed
// in this process.
size_t OnDemandLoadCountForTesting();
}  // namespace internal

class SymbolMapIterator;
// SymbolMap stores the symbols of the current process and translates
// memory addresses into symbol names.
class SymbolMap : public internal::SymbolMapSink {
 public:
  // This type is neither copyable nor movable.
  SymbolMap(const SymbolMap&) = delete;
  SymbolMap& operator=(const SymbolMap&) = delete;

  // Return a SymbolMap containing the symbols for the current
  // process. The result is only computed once, so repeated accesses
  // should be fast, but may be stale if objects have been dynamically
  // loaded.
  // Finalizes the map. See also symbolize.cc description of
  // --symbol_map_copy_names flag, which affects global behavior.
  static const SymbolMap& GetCached();

  // Indicates if the cached symbol map was already built (by a GetCached()
  // call).
  static bool IsCacheInitialized();

  // Return a SymbolMap containing all symbols for the current
  // process. It is computed on demand and belongs to the caller.
  // `compression_level` must be in the range 0..3 inclusive.
  // Default to *not compressing* the SymbolMap; the caller will likely
  // destroy the result soon after obtaining it.
  static std::unique_ptr<SymbolMap> Create(bool copy_symbol_names = true,
                                           int compression_level = 0) {
    return CreateInternal(copy_symbol_names, compression_level);
  }

  // Return an empty SymbolMap. Used for testing.
  // Default to *not compressing* the SymbolMap.
  static SymbolMap* GetEmpty(int compression_level = 0);

  // Return the number of symbols loaded into this map.
  // Finalizes the map.
  int num_symbols() const;
  // Finalizes the map.
  size_t bytes_allocated() const;

  // Given a memory address, fetch information about the symbol which
  // contains that address. For example, it can find the function
  // pointed to by a program counter. Returns true if a match is found
  // and stores the name of the symbol, the starting address, and the
  // total size at the locations specified. If any output pointers are
  // nullptr, that particular information is not stored. Returns false
  // and does not update any values if it can not find a matching
  // symbol, or if `name` is not nullptr and the symbol's name can not be
  // read (e.g. because the storage of the file it is mapped from returns
  // I/O errors).
  // Finalizes the map.
  bool GetSymbolInfoAtPosition(uint64_t pos, const char** name, uint64_t* start,
                               uint64_t* size) const;

  // Similar to GetSymbolInfoAtPosition, but simply looks up the
  // symbol name and returns it directly.  Returns nullptr if it does not
  // know the name of the symbol.
  // Finalizes the map.
  const char* GetSymbolAtPosition(uint64_t pos) const;

  // Similar to GetSymbolAtPosition() but it returns the demangled
  // name as a 'string' object.  If demangling is not supported, it
  // just returns the original (not demangled) name as string.
  // Returns an empty string it does not know the name of the symbol.
  // Finalizes the map.
  std::string GetDemangledSymbolAtPosition(uint64_t pos) const;

  // Same function as above but appends result to 'out'.
  // Finalizes the map.
  void GetDemangledSymbolAtPositionToString(uint64_t pos,
                                            std::string* out) const;

  // Add given named symbol to the symbol map, which must not have
  // been finalized. Returns false if the symbol is invalid.
  bool AddSymbol(const char* name, uint64_t start, uint64_t size) {
    return AddSymbol(name, reinterpret_cast<const char*>(~0L), start, size);
  }
  // Same as above, but don't read memory past section_end.
  bool AddSymbol(const char* name, const char* section_end, uint64_t start,
                 uint64_t size) override;

  // Return true if the binary appears to be stripped. Even a stripped
  // binary may be able to collect symbol names from glibc, so the mere
  // presence of some symbol names is not sufficient; we rely on the dynamic
  // linker to identify the main program and test directly whether it has a
  // symbol table.
  bool binary_is_stripped() const { return stripped_; }

  // Returns an iterator for this symbol map.  It is the client's
  // responsibility to delete the iterator when it is done with it.
  // Finalizes the map.
  using Iterator = SymbolMapIterator;
  Iterator* GetIterator() const;

  // Returns an iterator for this symbol map starting from the first symbol
  // beginning at or after address pos.  It is the client's responsibility to
  // delete the iterator when it is done with it.
  // Finalizes the map.
  Iterator* GetIteratorFrom(uint64_t pos) const;

  // Register a library generated on-the-fly (not listed in /proc/self/map).
  // If used at all, AddGeneratedLibrary() needs to be called before the first
  // call to GetCached() to have any effect.
  static void AddGeneratedLibrary(std::string elf_name, uint64_t map_beg,
                                  uint64_t map_end, uint64_t map_offset);

 private:
  friend class SymbolMapIterator;
  friend struct SymbolMapTestPeer;
  friend std::vector<std::string> internal::GetSymbolsAtPositionsOnDemand(
      absl::Span<void* const> stack, bool demangle);

  SymbolMap(bool copy_symbol_names, int symbol_map_compression_level);

  static void OnceInit();
  static std::unique_ptr<SymbolMap> CreateInternal(bool copy_symbol_names,
                                                   int compression_level);

  // Populates `symbols` from the current process's executable mappings.
  // If `filter_addrs` (sorted ascending) is non-empty, only loads files that
  // have at least one executable mapping containing an address in
  // `filter_addrs`, appends all executable `[start, end)` ranges of those
  // loaded files to `loaded_ranges` (if non-null), and appends matched
  // non-symbolizable VMA ranges (e.g. JIT/anonymous/non-r-xp mappings) to
  // `unsymbolizable_ranges` (if non-null).
  // If `min_mappings > 0` and fewer than `min_mappings` named executable
  // mappings exist in the process, returns false without parsing any ELF files
  // so callers can defer to the full process-wide SymbolMap instead.
  static bool PopulateSymbols(
      SymbolMap& symbols, absl::Span<const uint64_t> filter_addrs = {},
      size_t min_mappings = 0,
      std::vector<internal::AddressRange>* loaded_ranges = nullptr,
      std::vector<internal::AddressRange>* unsymbolizable_ranges = nullptr);

  // Reserves capacity for at least `count` more symbols, plus some headroom
  // so that symbols from subsequent small DSOs and the vDSO usually fit
  // without reallocating. When it does have to reallocate, grows capacity by
  // at least 1.5x, so that repeated calls stay amortized O(1).
  void ReserveAdditionalSymbols(size_t count) override;

  // Ensures that Finalize has been called for this instance.
  void EnsureFinalized() const;

  // Must be called through the once_ mechanism.
  void Finalize();

  // Contains information about a given symbol, the value_type in
  // SymbolMap::Map.
  struct Symbol {
    Symbol(const char* name, uint64_t addr, uint64_t size)
        : name(name), addr(addr), size(size) {}
    Symbol() = default;

    const char* name = nullptr;
    uint64_t addr = 0;
    uint64_t size = 0;
  };

  struct SymbolCmp {
    bool operator()(const Symbol& sym, uint64_t pos) const {
      return sym.addr < pos;
    }
    bool operator()(uint64_t pos, const Symbol& sym) const {
      return pos < sym.addr;
    }
  };

  // Wrapper around ShrunkArray
  class CompressedUintArray {
   public:
    CompressedUintArray() = default;

    // Assigns the contents of this object.
    // compression_level must be in the range 1..3 inclusive.
    void Assign(absl::Span<uint64_t> value, int compression_level);
    void Assign(absl::Span<uint32_t> value, int compression_level);

    // Returns the number of values in the shrunk array.
    size_t size() const { return number_of_items_; }

    // Returns the number of bytes used to hold the shrunk array.
    size_t shrunk_array_byte_length() const;

    // Obtains value at the given index.
    // `index` must be < this->size().
    uint64_t Get(size_t index) const;

    // Returns a reader bound to the contained shrunk_array_.
    // Assign must have been called beforehand.
    // Note that subsequent calls to Assign will implicitly invalidate the
    // reader.
    // Note that users must add the bias onto values returned by the reader.
    std::unique_ptr<ShrunkArray::Reader> Bind() const;

    uint64_t GetBias() const { return bias_; }

   private:
    // Implements the Assign function, indirection used to restrict IntegerType
    // to uint32 and uint64.
    template <typename IntegerType>
    void AssignImpl(absl::Span<IntegerType> value, int compression_level);

    // const ShrunkArray::Reader to ensure thread-safety.
    std::unique_ptr<const ShrunkArray::Reader> reader_;
    size_t number_of_items_ = 0;
    std::vector<uint64_t> shrunk_array_;
    uint64_t decode_key_[2] = {0, 0};
    uint64_t bias_ = 0;
  };

  // Arena for symbol names. Only used if copy_symbol_names is true.
  std::unique_ptr<UnsafeArena> name_arena_;

  // Used to filter out duplicate strings. Cleared after we are done
  // building the map. Only used if copy_symbol_names is true.
  using NameHashSet = absl::flat_hash_set<absl::string_view>;
  NameHashSet names_;

  // Vector of symbols (used when symbol_map_compression_level_==0).
  // Sorted by symbol start address when finalized.
  std::vector<Symbol> symbols_;

  mutable absl::once_flag once_;

  // Whether we believe the binary to be stripped.
  bool stripped_ = false;

  // Modified only within Finalize().
  bool finalized_ = false;

  // If true: we copy symbol names in AddSymbol into private memory.
  // If false: we keep a read-only mmap into STRTABs (this reduces overall
  // memory requirement IFF there are multiple copies of the same binary
  // running on a single host). See b/34521730 for motivation.
  const bool copy_symbol_names_ = true;
  // If 0 then the symbols should be stored uncompressed (within symbols_),
  // otherwise the *_shrunk_array_ are used to store the symbols in compressed
  // form.
  int symbol_map_compression_level_;

  // Compressed layout (levels 1-3): names stay global-bias encoded in
  // name_shrunk_array_. Addresses are stored per block of kAddrBlockSize
  // symbols as offsets from the block's first address (addr_block_bases_);
  // offsets that do not fit the inlier cap are stored as tokens at or above
  // addr_overflow_threshold_ that index addr_overflow_. Sizes are stored as
  // ZigZag residuals from the gap to the next symbol when that gap is in
  // (0, kMaxPredictedSizeSpan], and as plain sizes otherwise.
  static constexpr size_t kAddrBlockSize = 32;
  static constexpr uint64_t kMaxPredictedSizeSpan = 65536;

  static constexpr uint64_t ZigZagEncode64(int64_t n) {
    return (static_cast<uint64_t>(n) << 1) ^ static_cast<uint64_t>(n >> 63);
  }

  static constexpr uint64_t ZigZagDecode64(uint64_t n) {
    return (n >> 1) ^ (~(n & 1ULL) + 1ULL);
  }

  uint64_t DecodeAddrFromRaw(size_t index, uint64_t raw_val) const {
    if (ABSL_PREDICT_FALSE(raw_val >= addr_overflow_threshold_)) {
      return addr_overflow_[raw_val - addr_overflow_threshold_];
    }
    return addr_block_bases_[index / kAddrBlockSize] + raw_val;
  }

  uint64_t GetAddr(size_t index) const {
    return DecodeAddrFromRaw(index, addr_shrunk_array_.Get(index));
  }

  const char* GetName(size_t index) const {
    return reinterpret_cast<const char*>(name_shrunk_array_.Get(index));
  }

  // Decodes the size of the symbol at `index`, which starts at `sym_addr`,
  // from its stored value `raw_val`. `next_addr()` returns the start address
  // of the next symbol; it is called only if there is a next symbol.
  template <typename NextAddr>
  uint64_t DecodeSize(size_t index, uint64_t sym_addr, uint64_t raw_val,
                      NextAddr next_addr) const {
    if (index + 1 < size_shrunk_array_.size()) {
      const uint64_t span = next_addr() - sym_addr;
      if (span > 0 && span <= kMaxPredictedSizeSpan) {
        return span - ZigZagDecode64(raw_val);
      }
    }
    return raw_val;
  }

  uint64_t GetSizeWithAddr(size_t index, uint64_t sym_addr) const {
    return DecodeSize(index, sym_addr, size_shrunk_array_.Get(index),
                      [this, index] { return GetAddr(index + 1); });
  }

  // Returns the in-block address offset cap for compression level 1.
  // `symbols` must be sorted by address.
  static uint64_t Level1AddrInlierCap(absl::Span<const Symbol> symbols);

  template <typename Pred>
  size_t PartitionPointAddr(Pred pred) const;
  size_t UpperBoundAddr(uint64_t pos) const;
  size_t LowerBoundAddr(uint64_t pos) const;

  CompressedUintArray name_shrunk_array_;
  CompressedUintArray addr_shrunk_array_;
  CompressedUintArray size_shrunk_array_;
  std::vector<uint64_t> addr_block_bases_;
  std::vector<uint64_t> addr_overflow_;
  uint64_t addr_overflow_threshold_ = 0;
};

}  // namespace util

#endif  // THIRD_PARTY_GLOOP_UTIL_SYMBOLIZE_SYMBOLIZE_H__
