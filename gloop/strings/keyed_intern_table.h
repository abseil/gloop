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

#ifndef THIRD_PARTY_GLOOP_STRINGS_KEYED_INTERN_TABLE_H_
#define THIRD_PARTY_GLOOP_STRINGS_KEYED_INTERN_TABLE_H_

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/optimization.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/memory/memory.h"
#include "absl/meta/type_traits.h"
#include "absl/numeric/bits.h"
#include "absl/strings/string_view.h"
#include "gloop/strings/arena-string.h"

namespace strings {
namespace keyed_intern_table_internal {

template <class E>
using is_scoped_enum =
    std::integral_constant<bool, std::is_enum<E>::value &&
                                     !std::is_convertible<E, int>::value>;

// Range check integral values against std::numeric_limits.
template <typename T>
absl::enable_if_t<std::is_integral<T>::value> AssertWithinRange(size_t count) {
  CHECK_LE(count, static_cast<size_t>(std::numeric_limits<T>::max()));
}

// Use std::underlying_type for scoped enum types.
//
// Arguably this also works for unscoped enum types with fixed underlying type
// (i.e., explicitly specified).  However, that doesn't buy us much as an
// abstraction.  Scoped enums, on the other hand, give us strict integer-like
// types that don't allow accidental arithmetic, implicit conversion, etc.
template <typename T>
absl::enable_if_t<is_scoped_enum<T>::value> AssertWithinRange(size_t count) {
  AssertWithinRange<typename std::underlying_type<T>::type>(count);
}

// For non-integral types we rely on the conversion from size_t to perform the
// range-check (e.g. with SafeInts).
template <typename T>
absl::enable_if_t<!std::is_integral<T>::value && !is_scoped_enum<T>::value>
AssertWithinRange(size_t count) {
  const T ctor_check = static_cast<T>(count);
  (void)ctor_check;
}

// Compact, pointer-stable storage for interned strings indexed by dense
// sequential IDs. Strings fitting within `max_chunk_size_` (up to 64 KiB) are
// packed into progressively sized byte slabs and referenced by 32-bit locators
// stored in fixed 16 KiB blocks (progressively sized for block 0). Larger
// strings or data beyond ~4 GiB spill to a lazily allocated overflow map.
class StringStorage {
 public:
  static constexpr uint32_t kMinChunkSize = 256;
  static constexpr uint32_t kMaxChunkSize = 65536;

  explicit StringStorage(size_t block_size)
      : max_chunk_size_(static_cast<uint32_t>(
            std::clamp<size_t>(block_size, kMinChunkSize, kMaxChunkSize))) {}

  StringStorage(const StringStorage&) = delete;
  StringStorage& operator=(const StringStorage&) = delete;

  size_t size() const { return size_; }

  size_t BytesAllocated() const {
    return bytes_allocated_.load(std::memory_order_relaxed);
  }

  void Reserve(size_t count) {
    if (count == 0) return;
    const size_t num_blocks = ((count - 1) >> kLocBlockShift) + 1;
    if (num_blocks > loc_blocks_.capacity()) {
      loc_blocks_.reserve(num_blocks);
    }
  }

  void Append(absl::string_view s) {
    const size_t idx = size_;
    const uint32_t loc = StoreString(idx, s);
    const size_t block_idx = idx >> kLocBlockShift;
    const size_t slot = idx & kLocBlockMask;
    if (ABSL_PREDICT_FALSE(block_idx == 0 ? slot == block0_cap_ : slot == 0)) {
      GrowLocBlocks(block_idx);
    }
    loc_blocks_[block_idx][slot] = loc;
    ++size_;
  }

  absl::string_view Get(size_t idx) const {
    const uint32_t loc =
        loc_blocks_.data()[idx >> kLocBlockShift][idx & kLocBlockMask];
    if (ABSL_PREDICT_FALSE(loc - 1u >= kOverflowLoc - 1u)) {
      return GetSlow(idx, loc);
    }
    const char* const data = chunks_.data()[loc >> 16].get() + (loc & 0xFFFFu);
    const uint32_t len = static_cast<unsigned char>(data[-1]);
    if (ABSL_PREDICT_TRUE(len < 128)) {
      return absl::string_view(data, len);
    }
    return DecodeLong(data);
  }

 private:
  static constexpr uint32_t kEmptyLoc = 0;
  static constexpr uint32_t kOverflowLoc = 0xFFFFFFFFu;
  // Valid compact chunk indices are [0, 65534], ensuring
  // `(chunk_idx << 16) | offset` never collides with kEmptyLoc or kOverflowLoc.
  static constexpr size_t kMaxCompactChunks = 65535;
  static constexpr uint32_t kMidChunkSize = 4096;
  static constexpr size_t kMaxMidChunkShift = 4;  // 4096 << 4 == 65536
  static constexpr size_t kLocBlockShift = 12;
  static constexpr uint32_t kLocBlockSize = uint32_t{1} << kLocBlockShift;
  static constexpr size_t kLocBlockMask = kLocBlockSize - 1;

  struct OverflowEntry {
    std::unique_ptr<char[]> data;
    size_t size;
  };
  using OverflowMap = absl::flat_hash_map<size_t, OverflowEntry>;

  uint32_t StoreString(size_t idx, absl::string_view s) {
    if (ABSL_PREDICT_FALSE(s.empty())) {
      return kEmptyLoc;
    }
    if (ABSL_PREDICT_TRUE(s.size() < max_chunk_size_)) {
      const uint32_t enc_size =
          static_cast<uint32_t>(ArenaString::EncSize(s.size()));
      if (ABSL_PREDICT_TRUE(enc_size <= max_chunk_size_)) {
        if (ABSL_PREDICT_FALSE(enc_size > chunk_cap_ - chunk_used_)) {
          if (ABSL_PREDICT_FALSE(chunks_.size() >= kMaxCompactChunks)) {
            return AppendOverflow(idx, s);
          }
          AllocateChunk(enc_size);
        }
        char* const chunk = chunks_.back().get();
        char* const data = ArenaString::Encode(s, chunk + chunk_used_);
        chunk_used_ += enc_size;
        const uint32_t chunk_idx = static_cast<uint32_t>(chunks_.size() - 1);
        const uint32_t offset = static_cast<uint32_t>(data - chunk);
        return (chunk_idx << 16) | offset;
      }
    }
    return AppendOverflow(idx, s);
  }

  ABSL_ATTRIBUTE_NOINLINE void AllocateChunk(uint32_t min_size) {
    const size_t n = chunks_.size();
    uint32_t next_cap;
    if (n < 4) {
      next_cap = kMinChunkSize << n;
    } else {
      const size_t shift = std::min((n - 4) / 8, kMaxMidChunkShift);
      next_cap = kMidChunkSize << shift;
    }
    next_cap = std::min(next_cap, max_chunk_size_);
    if (ABSL_PREDICT_FALSE(next_cap < min_size)) {
      next_cap = std::min(absl::bit_ceil(min_size), max_chunk_size_);
    }
    chunks_.push_back(absl::make_unique_for_overwrite<char[]>(next_cap));
    chunk_used_ = 0;
    chunk_cap_ = next_cap;
    bytes_allocated_.fetch_add(next_cap, std::memory_order_relaxed);
  }

  ABSL_ATTRIBUTE_NOINLINE void GrowLocBlocks(size_t block_idx) {
    if (block_idx == 0) {
      const uint32_t new_cap =
          block0_cap_ == 0 ? 16 : std::min(block0_cap_ * 4, kLocBlockSize);
      auto new_block = absl::make_unique_for_overwrite<uint32_t[]>(new_cap);
      if (block0_cap_ == 0) {
        loc_blocks_.push_back(std::move(new_block));
      } else {
        std::memcpy(new_block.get(), loc_blocks_[0].get(),
                    block0_cap_ * sizeof(uint32_t));
        loc_blocks_[0] = std::move(new_block);
      }
      block0_cap_ = new_cap;
      return;
    }
    loc_blocks_.push_back(
        absl::make_unique_for_overwrite<uint32_t[]>(kLocBlockSize));
  }

  ABSL_ATTRIBUTE_NOINLINE uint32_t AppendOverflow(size_t idx,
                                                  absl::string_view s) {
    if (!overflow_) {
      overflow_ = std::make_unique<OverflowMap>();
    }
    auto buf = absl::make_unique_for_overwrite<char[]>(s.size());
    std::memcpy(buf.get(), s.data(), s.size());
    overflow_->emplace(idx, OverflowEntry{std::move(buf), s.size()});
    bytes_allocated_.fetch_add(s.size(), std::memory_order_relaxed);
    return kOverflowLoc;
  }

  ABSL_ATTRIBUTE_NOINLINE absl::string_view GetSlow(size_t idx,
                                                    uint32_t loc) const {
    if (loc == kEmptyLoc) {
      return absl::string_view();
    }
    const auto it = overflow_->find(idx);
    return absl::string_view(it->second.data.get(), it->second.size);
  }

  ABSL_ATTRIBUTE_NOINLINE static absl::string_view DecodeLong(
      const char* data) {
    return ArenaString::Decode(data);
  }

  std::vector<std::unique_ptr<char[]>> chunks_;
  std::vector<std::unique_ptr<uint32_t[]>> loc_blocks_;
  std::unique_ptr<OverflowMap> overflow_;
  std::atomic<size_t> bytes_allocated_{0};
  size_t size_ = 0;
  uint32_t max_chunk_size_;
  uint32_t chunk_used_ = 0;
  uint32_t chunk_cap_ = 0;
  uint32_t block0_cap_ = 0;
};

}  // namespace keyed_intern_table_internal

// Provides a string intern table, using values of type Int as the key. This may
// be preferable to using InternTable as absl::string_view is two pointers
// whereas Int can be sized to fit the domain.
//
// Another advantage of holding an integer is that comparisons and hashing are
// simple integer operations, whereas the default behaviour of absl::string_view
// is string operations.
//
// The downside is that converting Int back to an absl::string_view takes a call
// to ToString, but this is a relatively cheap index into an array (unless the
// KeyedInternTable may be concurrently mutated, in which case a read-lock is
// required).
//
// Therefore given a choice between using InternTable and KeyedInternTable one
// should weigh up the cost of converting the Int back to an absl::string_view
// with the benefit of a key representation perhaps 1/4 the size.
//
// Int must be integer-like, convertible to/from size_t. Negative values are
// never used, so using an unsigned type may be preferable.  A type-safe example
// that is usable as Int, but prevents accidental arithmetic is:
//
//    enum class FooId : uint32 {};
//
// Indexes are allocated contiguously, with the next unique string being mapped
// to KeyedInternTable::size() (i.e. it starts at Int(0)).
//
// The class is thread-compatible.
template <typename Int>
class KeyedInternTable {
 public:
  explicit KeyedInternTable(size_t block_size) : storage_(block_size) {}
  KeyedInternTable()
      : KeyedInternTable(
            keyed_intern_table_internal::StringStorage::kMaxChunkSize) {}
  KeyedInternTable(const KeyedInternTable&) = delete;
  KeyedInternTable& operator=(const KeyedInternTable&) = delete;

  // Inserts (or finds, if it already exists) the given string_view into the
  // table.
  Int Insert(absl::string_view s) {
    return *keys_.lazy_emplace(
        s, [s, this](const typename KeySet::constructor& ctor) {
          keyed_intern_table_internal::AssertWithinRange<Int>(storage_.size());
          const Int allocated_int = static_cast<Int>(storage_.size());
          storage_.Append(s);
          ctor(allocated_int);
        });
  }

  // Attempts to find the given string within the intern table.
  std::optional<Int> ToKey(absl::string_view s) const {
    auto iter = keys_.find(s);
    if (iter == keys_.end()) return std::nullopt;
    return *iter;
  }

  // Finds the string relating to the given identifier.
  // It is undefined behavior unless i was returned by a previous call to Insert
  // or ToKey on *this.
  absl::string_view ToStringView(Int i) const {
    return storage_.Get(static_cast<size_t>(i));
  }

  // Returns the number of distinct strings stored, which also happens to be the
  // number allocated when the next unique string is inserted (when wrapped in
  // Int).
  size_t size() const { return storage_.size(); }

  // Reserves space for the given number of strings.
  void Reserve(size_t count) {
    keyed_intern_table_internal::AssertWithinRange<Int>(count);
    storage_.Reserve(count);
    keys_.reserve(count);
  }

  // Returns the number of bytes allocated for string storage. This method
  // is thread safe. Useful for debugging or tuning the chunk block size.
  size_t ArenaBytesAllocated() const { return storage_.BytesAllocated(); }

 private:
  struct Hash {
    using is_transparent = void;
    const keyed_intern_table_internal::StringStorage& storage;
    size_t operator()(absl::string_view x) const {
      return absl::Hash<absl::string_view>()(x);
    }
    size_t operator()(Int i) const {
      return (*this)(storage.Get(static_cast<size_t>(i)));
    }
  };

  struct Eq {
    using is_transparent = void;
    const keyed_intern_table_internal::StringStorage& storage;
    bool operator()(Int a, Int b) const { return a == b; }
    bool operator()(Int a, absl::string_view b) const {
      return storage.Get(static_cast<size_t>(a)) == b;
    }
  };
  using KeySet = absl::flat_hash_set<Int, Hash, Eq>;

  keyed_intern_table_internal::StringStorage storage_;
  KeySet keys_{0, Hash{storage_}, Eq{storage_}};
};

}  // namespace strings

#endif  // THIRD_PARTY_GLOOP_STRINGS_KEYED_INTERN_TABLE_H_
