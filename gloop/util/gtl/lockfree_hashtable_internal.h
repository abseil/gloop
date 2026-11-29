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

#ifndef THIRD_PARTY_GLOOP_UTIL_GTL_LOCKFREE_HASHTABLE_INTERNAL_H_
#define THIRD_PARTY_GLOOP_UTIL_GTL_LOCKFREE_HASHTABLE_INTERNAL_H_

// IWYU pragma: private
// IWYU pragma: friend util/gtl/lockfree_hashmap.h
// IWYU pragma: friend util/gtl/lockfree_hashset.h

#if defined(__x86_64__) && defined(__SSE2__)
// NOLINTNEXTLINE(google3-runtime-non-portable-simd): b/590435219
#include <emmintrin.h>
#endif

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/base/macros.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/check.h"
#include "absl/synchronization/mutex.h"
#include "gloop/util/bits/bits.h"
#include "gloop/util/gtl/compressed_tuple.h"
#include "gloop/util/gtl/hashtable_common.h"  // for sh_is_transparent

namespace gtl {
namespace internal_lockfree_hashtable {

template <typename PolicyType, typename Hasher, typename EqualTo>
class alignas(ABSL_CACHELINE_SIZE) LockFreeHashTable {
  using ExtractKey = typename PolicyType::SelectKey;

 public:
  using value_type = typename PolicyType::value_type;
  using key_type = typename PolicyType::key_type;
  using reference = value_type&;
  using const_reference = const value_type&;
  using pointer = value_type*;
  using const_pointer = const value_type*;
  using hasher = Hasher;
  using key_equal = EqualTo;
  using size_type = size_t;
  using difference_type = ptrdiff_t;

 private:
  // Implementation strategy:
  //
  // LockFreeHashTable is an open-addressed hash table with an internal mutex.
  // Mutating operations, such as insert() and erase(), are serialized using the
  // mutex, just like a normal hash table. find() and iteration run without a
  // lock, synchronizing with background mutations using atomic operations.
  //
  // Each Array consists of a power-of-two number of 64-byte cache-line-aligned
  // Buckets. Each Bucket stores an 8-byte atomic control word (`ctrl`) and 7
  // atomic `ValueNode*` slot pointers (`slots[0..6]`):
  //
  //   - Full slot:    control byte in [0x00, 0x7F] (7-bit H2 fingerprint).
  //   - Empty slot:   control byte == 0x80 (never occupied in this Array).
  //   - Deleted slot: control byte == 0xFE (erased tombstone).
  //   - Byte 7:       always 0xFF (sentinel; never matched as Full or Empty).
  //
  // Within any single Array, each slot's lifecycle is strictly monotonic:
  //   kCtrlEmpty -> Full(H2) -> kCtrlDeleted
  // `slots[s]` is written at most once (relaxed store before the release store
  // of `ctrl`), and `kCtrlDeleted` slots are never reused in-place. This
  // eliminates ABA races, lets readers load `slots[s]` with relaxed ordering
  // after acquiring `ctrl`, and guarantees linearizable probing across
  // concurrent inserts and erases.
  //
  // When `array->occupied >= array->max_load` (5/7 = ~71.4% load, counting live
  // entries plus tombstones), Resize() allocates a new Array (doubling bucket
  // count if live load >= half of max_load, or keeping the same bucket count to
  // clear tombstones) and copies live `ValueNode*` pointers directly into the
  // new Array without ForwardingNodes or per-node reference counting:
  //
  //   - Each ValueNode has a single logical owner: it is either live in the
  //     current Array, queued in `old_nodes_`, or transferred to a CreateGC()
  //     callback. Old Arrays in `old_arrays_` never own ValueNodes.
  //   - The address of a `<key, value>` pair remains constant once inserted
  //     until the entry is erased and garbage-collected.
  static constexpr size_t kSlotsPerBucket = 7;
  // Max load per bucket = 5/7 (~71.4%), matching the prior 0.70 load factor
  // while guaranteeing at least 2 empty slots per bucket on average so probing
  // always terminates cleanly.
  static constexpr size_t kMaxLoadPerBucket = 5;
  static constexpr uint8_t kCtrlEmpty = 0x80;
  static constexpr uint8_t kCtrlDeleted = 0xFE;
  static constexpr uint8_t kCtrlSentinel = 0xFF;
  static constexpr uint8_t kSlotMask7 = 0x7F;
  // Sentinel value for iterator::remaining_mask_ indicating the bucket's full
  // mask has not been materialized yet (used by find() to avoid extra work).
  static constexpr uint8_t kUnloadedMask = 0x80;
  // Byte 7 is always kCtrlSentinel; bytes 0..6 are kCtrlEmpty.
  static constexpr uint64_t kAllEmptyCtrl = uint64_t{0xFF80808080808080};
  static constexpr uint64_t kSlotMsbMask = uint64_t{0x0080808080808080};
  static constexpr uint64_t kAllLsbs = uint64_t{0x0101010101010101};
  static constexpr uint64_t kLow7Mask = uint64_t{0x7F7F7F7F7F7F7F7F};

  // Extracts the top 7 bits of `hash` as the H2 control fingerprint (matching
  // SwissTable's H2 extraction; independent of low bucket-index bits).
  static constexpr uint8_t H2(size_t hash) {
    return static_cast<uint8_t>(hash >> (sizeof(size_t) * 8 - 7));
  }

  static constexpr uint64_t SetCtrlByte(uint64_t ctrl, size_t slot,
                                        uint8_t byte) {
    const unsigned shift = static_cast<unsigned>(slot * 8);
    return (ctrl & ~(uint64_t{0xFF} << shift)) |
           (static_cast<uint64_t>(byte) << shift);
  }

  // Compacts the 7 per-byte MSB bits (bits 7,15,23,31,39,47,55) into bits 0..6.
  static constexpr uint8_t CompactSlotMsbs(uint64_t msb_mask) {
    return static_cast<uint8_t>(
               ((msb_mask >> 7) * uint64_t{0x0102040810204000}) >> 56) &
           kSlotMask7;
  }
  static_assert(CompactSlotMsbs(uint64_t{0x0080808080808080}) == 0x7F);
  static_assert(CompactSlotMsbs(uint64_t{0x0000000000000080}) == 0x01);
  static_assert(CompactSlotMsbs(uint64_t{0x0080000000000000}) == 0x40);

  // Portable 64-bit SWAR matcher over the 7 control bytes in a Bucket.
  // Used directly on non-SSE2 platforms (e.g. ARM64) and for constexpr checks
  // and MatchFullBits() (avoids GP->XMM domain crossings during iteration).
  struct SwarCtrlGroup {
    explicit constexpr SwarCtrlGroup(uint64_t ctrl) : c(ctrl) {}

    // Carry-free zero-byte check across bytes 0..6 for all inputs.
    constexpr uint64_t MatchH2(uint64_t h2_broadcast) const {
      const uint64_t x = c ^ h2_broadcast;
      return ~(((x & kLow7Mask) + kLow7Mask) | x) & kSlotMsbMask;
    }

    // kCtrlEmpty (0x80) is the unique control byte with bit 7 == 1, bit 6 == 0.
    constexpr uint64_t MatchEmpty() const {
      return c & ~(c << 1) & kSlotMsbMask;
    }

    constexpr uint8_t MatchFull() const {
      return CompactSlotMsbs((~c) & kSlotMsbMask);
    }

    static constexpr uint64_t BroadcastH2(uint8_t h2) { return kAllLsbs * h2; }

    static size_t LowestSlot(uint64_t mask) {
      return static_cast<size_t>(Bits::FindLSBSetNonZero64(mask)) >> 3;
    }

    uint64_t c;
  };
  static_assert(SwarCtrlGroup(kAllEmptyCtrl).MatchEmpty() == kSlotMsbMask);
  static_assert(SwarCtrlGroup(kAllEmptyCtrl).MatchFull() == 0);
  static_assert(
      SwarCtrlGroup(kAllEmptyCtrl).MatchH2(SwarCtrlGroup::BroadcastH2(0)) == 0);
  static_assert(SwarCtrlGroup(uint64_t{0xFFFE800504050080})
                    .MatchH2(SwarCtrlGroup::BroadcastH2(0x05)) ==
                uint64_t{0x0000008000800000});
  static_assert(SwarCtrlGroup(uint64_t{0xFFFE800504050080})
                    .MatchH2(SwarCtrlGroup::BroadcastH2(0x04)) ==
                uint64_t{0x0000000080000000});
  static_assert(SwarCtrlGroup(uint64_t{0xFFFE800504050080}).MatchEmpty() ==
                uint64_t{0x0000800000000080});
  static_assert(SwarCtrlGroup(uint64_t{0xFFFE800504050080}).MatchFull() ==
                0x1E);

#if defined(__x86_64__) && defined(__SSE2__)
  // NOLINTBEGIN(google3-runtime-non-portable-simd): b/590435219
  struct CtrlGroup {
    explicit CtrlGroup(uint64_t ctrl)
        : v(_mm_cvtsi64_si128(static_cast<int64_t>(ctrl))) {}

    uint32_t MatchH2(__m128i vh2) const {
      return static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vh2))) &
             kSlotMask7;
    }

    uint32_t MatchEmpty() const {
      // Byte 7 is kCtrlSentinel (0xFF) and upper 8 bytes are 0x00, so neither
      // ever equals kCtrlEmpty (0x80).
      const __m128i vempty = _mm_set1_epi8(static_cast<char>(kCtrlEmpty));
      return static_cast<uint32_t>(
          _mm_movemask_epi8(_mm_cmpeq_epi8(v, vempty)));
    }

    static __m128i BroadcastH2(uint8_t h2) {
      return _mm_set1_epi8(static_cast<char>(h2));
    }

    static size_t LowestSlot(uint32_t mask) {
      return static_cast<size_t>(Bits::FindLSBSetNonZero(mask));
    }

    __m128i v;
  };
  // NOLINTEND(google3-runtime-non-portable-simd)
#else
  using CtrlGroup = SwarCtrlGroup;
#endif

  static constexpr uint8_t MatchFullBits(uint64_t ctrl) {
    return SwarCtrlGroup(ctrl).MatchFull();
  }

  struct ValueNode {
    template <typename... Args>
    explicit ValueNode(Args&&... args) : value(std::forward<Args>(args)...) {}

    value_type value;
  };

  struct alignas(64) Bucket {
    std::atomic<uint64_t> ctrl{kAllEmptyCtrl};
    std::atomic<ValueNode*> slots[kSlotsPerBucket] = {
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  };
  static_assert(std::is_trivially_destructible_v<Bucket>);

  struct alignas(64) Array {
    size_t num_buckets = 1;  // Always a power of two >= 1.
    size_t bucket_mask = 0;  // num_buckets - 1.
    size_t max_load = 0;     // 0 for EmptyArray(); num_buckets * 5 otherwise.
    size_t occupied = 0;     // Live + tombstones; mutated only under lock_.
    Bucket buckets[1];       // Variable-size array of num_buckets Buckets.
  };
  static_assert(std::is_trivially_destructible_v<Array>);

  // Advances an iterator cursor (`bucket_idx`, `slot_idx`, `remaining_mask`) to
  // the next live ValueNode in `array`, returning nullptr upon reaching end().
  static ValueNode* AdvanceIterator(const Array* array, size_t& bucket_idx,
                                    uint8_t& slot_idx,
                                    uint8_t& remaining_mask) {
    uint8_t mask = remaining_mask;
    if (ABSL_PREDICT_FALSE(mask == kUnloadedMask)) {
      const uint64_t ctrl =
          array->buckets[bucket_idx].ctrl.load(std::memory_order_acquire);
      const uint8_t full = MatchFullBits(ctrl);
      mask = (slot_idx + 1 < kSlotsPerBucket)
                 ? static_cast<uint8_t>(full & (~uint32_t{0} << (slot_idx + 1)))
                 : 0;
    }
    if (mask != 0) {
      const uint8_t s = static_cast<uint8_t>(Bits::FindLSBSetNonZero(mask));
      slot_idx = s;
      remaining_mask = static_cast<uint8_t>(mask & (mask - 1));
      return array->buckets[bucket_idx].slots[s].load(
          std::memory_order_relaxed);
    }

    const size_t num_buckets = array->num_buckets;
    for (size_t b = bucket_idx + 1; b < num_buckets; ++b) {
      const uint64_t ctrl =
          array->buckets[b].ctrl.load(std::memory_order_acquire);
      const uint8_t full = MatchFullBits(ctrl);
      if (full != 0) {
        const uint8_t s = static_cast<uint8_t>(Bits::FindLSBSetNonZero(full));
        bucket_idx = b;
        slot_idx = s;
        remaining_mask = static_cast<uint8_t>(full & (full - 1));
        return array->buckets[b].slots[s].load(std::memory_order_relaxed);
      }
    }
    remaining_mask = 0;
    return nullptr;
  }

 public:
  struct supports_heterogeneous
      : std::integral_constant<bool, sh_is_transparent<hasher>::value &&
                                         sh_is_transparent<key_equal>::value> {
  };

  class iterator {
   public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = typename LockFreeHashTable::value_type;
    using reference = std::conditional_t<PolicyType::constant_iterators::value,
                                         const value_type&, value_type&>;
    using pointer = std::remove_reference_t<reference>*;
    using difference_type = typename LockFreeHashTable::difference_type;

    friend class LockFreeHashTable;
    iterator()
        : array_(nullptr),
          bucket_idx_(0),
          node_(nullptr),
          slot_idx_(0),
          remaining_mask_(0) {}
    iterator(Array* a, size_t b, uint8_t s, uint8_t remaining, ValueNode* n)
        : array_(a),
          bucket_idx_(b),
          node_(n),
          slot_idx_(s),
          remaining_mask_(remaining) {}

    bool operator==(const iterator& iter) const { return node_ == iter.node_; }
    bool operator!=(const iterator& iter) const { return node_ != iter.node_; }

    iterator& operator++() {
      node_ = AdvanceIterator(array_, bucket_idx_, slot_idx_, remaining_mask_);
      return *this;
    }

    iterator operator++(int) {
      iterator result(*this);
      ++(*this);
      return result;
    }

    pointer operator->() const { return &node_->value; }

    reference operator*() const { return node_->value; }

   private:
    Array* array_;
    size_t bucket_idx_;
    ValueNode* node_;
    uint8_t slot_idx_;
    uint8_t remaining_mask_;
  };

  class const_iterator {
   public:
    using iterator_category = typename iterator::iterator_category;
    using value_type = typename LockFreeHashTable::value_type;
    using reference = typename LockFreeHashTable::const_reference;
    using pointer = typename LockFreeHashTable::const_pointer;
    using difference_type = typename LockFreeHashTable::difference_type;
    friend class LockFreeHashTable;
    const_iterator()
        : array_(nullptr),
          bucket_idx_(0),
          node_(nullptr),
          slot_idx_(0),
          remaining_mask_(0) {}
    const_iterator(const Array* a, size_t b, uint8_t s, uint8_t remaining,
                   const ValueNode* n)
        : array_(a),
          bucket_idx_(b),
          node_(n),
          slot_idx_(s),
          remaining_mask_(remaining) {}
    const_iterator(const typename LockFreeHashTable::iterator& src)  // NOLINT
        : array_(src.array_),
          bucket_idx_(src.bucket_idx_),
          node_(src.node_),
          slot_idx_(src.slot_idx_),
          remaining_mask_(src.remaining_mask_) {}

    bool operator==(const const_iterator& iter) const {
      return node_ == iter.node_;
    }
    bool operator!=(const const_iterator& iter) const {
      return node_ != iter.node_;
    }

    const_iterator& operator++() {
      node_ = AdvanceIterator(array_, bucket_idx_, slot_idx_, remaining_mask_);
      return *this;
    }

    const_iterator operator++(int) {
      const_iterator result(*this);
      ++(*this);
      return result;
    }

    pointer operator->() const { return &node_->value; }

    reference operator*() const { return node_->value; }

   private:
    const Array* array_;
    size_t bucket_idx_;
    const ValueNode* node_;
    uint8_t slot_idx_;
    uint8_t remaining_mask_;
  };

  LockFreeHashTable() : LockFreeHashTable(0, Hasher(), EqualTo()) {}

  explicit LockFreeHashTable(size_t initial_size)
      : LockFreeHashTable(initial_size, Hasher(), EqualTo()) {}

  LockFreeHashTable(size_t initial_array_size, const Hasher& h,
                    const EqualTo& e)
      : size_(0),
        array_hasher_equal_to_and_extract_key_(
            AllocateInitialArray(initial_array_size), h, e, ExtractKey{}) {}
  LockFreeHashTable(const LockFreeHashTable&) = delete;
  LockFreeHashTable& operator=(const LockFreeHashTable&) = delete;

  // The destructor isn't thread safe (obviously). The caller must ensure that
  // there's no other thread accessing the hash table.
  ~LockFreeHashTable() {
    Array* arr = AcquireArray();
    if (arr != EmptyArray()) {
      const size_t num_buckets = arr->num_buckets;
      for (size_t b = 0; b < num_buckets; ++b) {
        uint8_t full =
            MatchFullBits(arr->buckets[b].ctrl.load(std::memory_order_relaxed));
        while (full != 0) {
          const size_t s = static_cast<size_t>(Bits::FindLSBSetNonZero(full));
          delete arr->buckets[b].slots[s].load(std::memory_order_relaxed);
          full &= full - 1;
        }
      }
      FreeArray(arr);
    }
    for (Array* old_arr : old_arrays_) {
      FreeArray(old_arr);
    }
    for (ValueNode* old_node : old_nodes_) {
      delete old_node;
    }
  }

 protected:
  hasher hash_function() const {
    return array_hasher_equal_to_and_extract_key_.template get<1>();
  }
  key_equal key_eq() const {
    return array_hasher_equal_to_and_extract_key_.template get<2>();
  }

  iterator begin() { return Begin(AcquireArray()); }
  iterator end() { return End(); }

  const_iterator begin() const { return ConstBegin(AcquireArray()); }
  const_iterator end() const { return ConstEnd(); }

  size_t size() const { return size_.load(std::memory_order_acquire); }
  bool empty() const { return size() == 0; }

  iterator find(const key_type& key) { return FindInternal(key); }
  template <class K,
            typename = std::enable_if_t<supports_heterogeneous::value, K>>
  iterator find(const K& key) {
    return FindInternal(key);
  }

  const_iterator find(const key_type& key) const { return FindInternal(key); }
  template <class K,
            typename = std::enable_if_t<supports_heterogeneous::value, K>>
  const_iterator find(const K& key) const {
    return FindInternal(key);
  }

  template <class K = key_type>
  bool contains(const K& key) const {
    return find(key) != end();
  }

  std::pair<iterator, bool> insert(const value_type& entry) {
    return InsertInternal(GetExtractKey()(entry),
                          [&entry] { return new ValueNode(entry); });
  }
  std::pair<iterator, bool> insert(value_type&& entry) {
    return InsertInternal(GetExtractKey()(entry),
                          [&entry] { return new ValueNode(std::move(entry)); });
  }

  template <typename... Args>
  std::pair<iterator, bool> emplace(Args&&... args) {
    auto* n = new ValueNode(std::forward<Args>(args)...);
    auto ret = InsertInternal(GetExtractKey()(n->value), [n] { return n; });
    if (!ret.second) delete n;
    return ret;
  }

  template <typename... Args>
  std::pair<iterator, bool> try_emplace(const key_type& k, Args&&... args) {
    return TryEmplaceInternal(k, std::forward<Args>(args)...);
  }
  template <typename... Args>
  std::pair<iterator, bool> try_emplace(key_type&& k, Args&&... args) {
    return TryEmplaceInternal(std::move(k), std::forward<Args>(args)...);
  }
  template <typename K, typename... Args,
            typename = std::enable_if_t<supports_heterogeneous::value, K>>
  std::pair<iterator, bool> try_emplace(K&& k, Args&&... args) {
    return TryEmplaceInternal(std::forward<K>(k), std::forward<Args>(args)...);
  }

  // erase() takes non-const ref to clear iter and help debugging.
  void erase(iterator& iter) {  // NOLINT
    absl::MutexLock l(lock_);
    EraseLocked(&iter);
  }

  size_t erase(const key_type& key) { return EraseInternal(key); }
  template <class K,
            typename = std::enable_if_t<supports_heterogeneous::value, K>>
  size_t erase(const K& key) {
    return EraseInternal(key);
  }

  std::pair<iterator, iterator> equal_range(const key_type& key) {
    return EqualRangeInternal(key);
  }
  template <class K,
            typename = std::enable_if_t<supports_heterogeneous::value, K>>
  std::pair<iterator, iterator> equal_range(const K& key) {
    return EqualRangeInternal(key);
  }

  std::pair<const_iterator, const_iterator> equal_range(
      const key_type& key) const {
    return EqualRangeInternal(key);
  }
  template <class K,
            typename = std::enable_if_t<supports_heterogeneous::value, K>>
  std::pair<const_iterator, const_iterator> equal_range(const K& key) const {
    return EqualRangeInternal(key);
  }

  void clear() {
    absl::MutexLock l(lock_);
    Array* old_array = AcquireArray();
    if (old_array == EmptyArray()) return;
    const size_t num_buckets = old_array->num_buckets;
    for (size_t b = 0; b < num_buckets; ++b) {
      uint8_t full = MatchFullBits(
          old_array->buckets[b].ctrl.load(std::memory_order_relaxed));
      while (full != 0) {
        const size_t s = static_cast<size_t>(Bits::FindLSBSetNonZero(full));
        old_nodes_.push_back(
            old_array->buckets[b].slots[s].load(std::memory_order_relaxed));
        full &= full - 1;
      }
    }
    old_arrays_.push_back(old_array);
    ReleaseArray(EmptyArray());
    size_.store(0, std::memory_order_release);
  }

  absl::AnyInvocable<void() &&> CreateGC() {
    absl::MutexLock l(lock_);
    std::vector<Array*>* old_arrays = nullptr;
    if (!old_arrays_.empty()) {
      old_arrays = new std::vector<Array*>;
      old_arrays->swap(old_arrays_);
    }
    std::vector<ValueNode*>* old_nodes = nullptr;
    if (!old_nodes_.empty()) {
      old_nodes = new std::vector<ValueNode*>;
      old_nodes->swap(old_nodes_);
    }
    if (old_arrays == nullptr && old_nodes == nullptr) {
      return nullptr;
    }
    return [old_arrays, old_nodes]() { ReleaseMemory(old_arrays, old_nodes); };
  }

  void RunGC() {
    if (auto gc = CreateGC()) {
      std::move(gc)();
    }
  }

  ABSL_DEPRECATE_AND_INLINE()
  std::optional<absl::AnyInvocable<void() &&>> CreateGCIfNecessary() {
    auto gc = CreateGC();
    return gc ? std::make_optional(std::move(gc)) : std::nullopt;
  }

 private:
  static Array* EmptyArray() {
    static Array empty_array;
    return &empty_array;
  }

  std::atomic<Array*>& RefToArray() {
    return array_hasher_equal_to_and_extract_key_.template get<0>();
  }
  const std::atomic<Array*>& RefToArray() const {
    return array_hasher_equal_to_and_extract_key_.template get<0>();
  }
  Array* AcquireArray() const {
    return RefToArray().load(std::memory_order_acquire);
  }
  void ReleaseArray(Array* array) {
    RefToArray().store(array, std::memory_order_release);
  }

  const hasher& GetHashFunction() const {
    return array_hasher_equal_to_and_extract_key_.template get<1>();
  }

  const key_equal& GetKeyEq() const {
    return array_hasher_equal_to_and_extract_key_.template get<2>();
  }

  ExtractKey& GetExtractKey() {
    return array_hasher_equal_to_and_extract_key_.template get<3>();
  }

  const ExtractKey& GetExtractKey() const {
    return array_hasher_equal_to_and_extract_key_.template get<3>();
  }

  static size_t ArraySize(size_t num_buckets) {
    return sizeof(Array) + sizeof(Bucket) * (num_buckets - 1);
  }

  static void FreeArray(Array* array) {
    ::operator delete(array, ArraySize(array->num_buckets),
                      std::align_val_t{alignof(Array)});
  }

  static iterator End() { return iterator(nullptr, 0, 0, 0, nullptr); }

  static const_iterator ConstEnd() {
    return const_iterator(nullptr, 0, 0, 0, nullptr);
  }

  static iterator Begin(Array* a) {
    const size_t num_buckets = a->num_buckets;
    for (size_t b = 0; b < num_buckets; ++b) {
      const uint64_t ctrl = a->buckets[b].ctrl.load(std::memory_order_acquire);
      const uint8_t full = MatchFullBits(ctrl);
      if (full != 0) {
        const uint8_t s = static_cast<uint8_t>(Bits::FindLSBSetNonZero(full));
        return iterator(a, b, s, static_cast<uint8_t>(full & (full - 1)),
                        a->buckets[b].slots[s].load(std::memory_order_relaxed));
      }
    }
    return End();
  }

  static const_iterator ConstBegin(const Array* a) {
    return Begin(const_cast<Array*>(a));
  }

  static size_t RoundUpToPowerOfTwo(size_t size) {
    if (size == 0) {
      return 1;
    }
    const int log2_ceil = Bits::Log2Ceiling64(size);
    // Conversion to `int` suppresses a warning for some iOS builds.
    assert(log2_ceil < int{8 * sizeof(size_t)});
    return size_t{1} << log2_ceil;
  }

  static Array* AllocateInitialArray(size_t initial_size) {
    if (initial_size == 0) {
      return EmptyArray();
    }
    const size_t min_buckets = (initial_size - 1) / kMaxLoadPerBucket + 1;
    return AllocateArray(RoundUpToPowerOfTwo(min_buckets));
  }

  size_t HashKey(const key_type& key) const { return GetHashFunction()(key); }

  template <class K,
            typename = std::enable_if_t<supports_heterogeneous::value, K>>
  size_t HashKey(const K& key) const {
    return GetHashFunction()(key);
  }

  template <class K>
  iterator FindInternal(const K& key) {
    return FindInArray(AcquireArray(), HashKey(key), key);
  }

  template <class K>
  const_iterator FindInternal(const K& key) const {
    return FindInArray(AcquireArray(), HashKey(key), key);
  }

  template <typename K, typename... Args>
  std::pair<iterator, bool> TryEmplaceInternal(K&& k, Args&&... args) {
    return InsertInternal(k, [&] {
      return new ValueNode(std::piecewise_construct,
                           std::forward_as_tuple(std::forward<K>(k)),
                           std::forward_as_tuple(std::forward<Args>(args)...));
    });
  }

  template <class K>
  iterator FindInArray(Array* array, size_t hash, const K& key) const {
    const auto h2_vec = CtrlGroup::BroadcastH2(H2(hash));
    const size_t mask = array->bucket_mask;
    size_t bucket_idx = hash & mask;
    size_t step = 0;
    for (;;) {
      const Bucket& bucket = array->buckets[bucket_idx];
      // `ctrl` is published with `memory_order_release` after writing the
      // slot pointer and constructing the ValueNode. Since slots are never
      // reused in-place, acquiring `ctrl` synchronizes with the slot store and
      // ValueNode construction, allowing a relaxed load of `slots[slot]`.
      const CtrlGroup group(bucket.ctrl.load(std::memory_order_acquire));
      auto match = group.MatchH2(h2_vec);
      while (match != 0) {
        const size_t slot = CtrlGroup::LowestSlot(match);
        ValueNode* vn = bucket.slots[slot].load(std::memory_order_relaxed);
        if (ABSL_PREDICT_TRUE(GetKeyEq()(GetExtractKey()(vn->value), key))) {
          return iterator(array, bucket_idx, static_cast<uint8_t>(slot),
                          kUnloadedMask, vn);
        }
        match &= match - 1;
      }
      if (ABSL_PREDICT_TRUE(group.MatchEmpty() != 0)) {
        return End();
      }
      ++step;
      bucket_idx = (bucket_idx + step) & mask;
    }
  }

  template <bool kPublish = true>
  iterator InsertInArray(Array* array, size_t hash, ValueNode* vn) {
    const uint8_t h2 = H2(hash);
    const size_t mask = array->bucket_mask;
    size_t bucket_idx = hash & mask;
    size_t step = 0;
    for (;;) {
      Bucket& bucket = array->buckets[bucket_idx];
      const uint64_t ctrl = bucket.ctrl.load(std::memory_order_relaxed);
      const auto empty_mask = CtrlGroup(ctrl).MatchEmpty();
      if (ABSL_PREDICT_TRUE(empty_mask != 0)) {
        const size_t slot = CtrlGroup::LowestSlot(empty_mask);
        bucket.slots[slot].store(vn, std::memory_order_relaxed);
        bucket.ctrl.store(
            SetCtrlByte(ctrl, slot, h2),
            kPublish ? std::memory_order_release : std::memory_order_relaxed);
        ++array->occupied;
        return iterator(array, bucket_idx, static_cast<uint8_t>(slot),
                        kUnloadedMask, vn);
      }
      ++step;
      bucket_idx = (bucket_idx + step) & mask;
    }
  }

  // `func` is allowed to consume `k` when called.
  template <typename K, typename NodeFunc>
  std::pair<iterator, bool> InsertInternal(const K& k, NodeFunc func) {
    // Handle the case where the key is already in the map without taking the
    // lock. This will slow down the insert case, but since that case will need
    // to do expensive things like acquire the lock and allocate memory, we
    // accept the cost.
    size_t hash = HashKey(k);
    Array* array = AcquireArray();
    iterator iter = FindInArray(array, hash, k);
    if (iter.node_ != nullptr) {
      return std::make_pair(iter, false);
    }

    absl::MutexLock l(lock_);
    // We could have had a racing insert, so recheck whether the item was
    // inserted before we got the lock.
    array = AcquireArray();
    iter = FindInArray(array, hash, k);
    if (iter.node_ != nullptr) {
      return std::make_pair(iter, false);
    }

    if (array->occupied >= array->max_load) {
      Resize();
      array = AcquireArray();
    }

    // k is now potentially dead to us.
    iter = InsertInArray(array, hash, func());
    // size_ is only modified under lock_, so an atomic RMW is not needed.
    size_.store(size_.load(std::memory_order_relaxed) + 1,
                std::memory_order_release);
    return std::make_pair(iter, true);
  }

  template <class K>
  size_t EraseInternal(const K& key) {
    absl::MutexLock l(lock_);
    iterator iter = find(key);
    if (iter != end()) {
      EraseLocked(&iter);
      return 1;
    }
    return 0;
  }

  template <class K>
  std::pair<iterator, iterator> EqualRangeInternal(const K& key) {
    iterator pos = FindInternal(key);  // either an iterator or end
    if (pos == end()) {
      return std::pair<iterator, iterator>(pos, pos);
    } else {
      const iterator startpos = pos;
      ++pos;
      return std::pair<iterator, iterator>(startpos, pos);
    }
  }

  template <class K>
  std::pair<const_iterator, const_iterator> EqualRangeInternal(
      const K& key) const {
    const_iterator pos = FindInternal(key);  // either an iterator or end
    if (pos == end()) {
      return std::pair<const_iterator, const_iterator>(pos, pos);
    } else {
      const_iterator startpos = pos;
      ++pos;
      return std::pair<const_iterator, const_iterator>(startpos, pos);
    }
  }

  // Removes the item in the map for the corresponding iterator. This works
  // similarly to erase(iterator) but allows for different locking granularity.
  // lock must be held when calling this method. The passed-in iterator is
  // cleared before returning to aid debugging.
  void EraseLocked(iterator* iter) ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    DCHECK(*iter != end());
    CHECK(iter->array_ == AcquireArray()) << "Invalid iterator";
    CHECK_LT(iter->bucket_idx_, iter->array_->num_buckets)
        << "Invalid iterator";
    CHECK_LT(iter->slot_idx_, kSlotsPerBucket) << "Invalid iterator";
    Bucket& bucket = iter->array_->buckets[iter->bucket_idx_];
    const uint64_t ctrl = bucket.ctrl.load(std::memory_order_relaxed);
    CHECK(((ctrl >> (iter->slot_idx_ * 8)) & 0xFF) < kCtrlEmpty)
        << "Invalid iterator";
    CHECK_EQ(bucket.slots[iter->slot_idx_].load(std::memory_order_relaxed),
             iter->node_)
        << "Invalid iterator";
    bucket.ctrl.store(SetCtrlByte(ctrl, iter->slot_idx_, kCtrlDeleted),
                      std::memory_order_release);
    old_nodes_.push_back(iter->node_);
    size_.store(size_.load(std::memory_order_relaxed) - 1,
                std::memory_order_release);
    // Clear the iterator so that a future use will crash the program.
    *iter = end();
  }

  void Resize() ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    Array* old_array = AcquireArray();
    const size_t live = size_.load(std::memory_order_relaxed);
    size_t new_num_buckets;
    if (old_array == EmptyArray()) {
      new_num_buckets = 1;
    } else if (live >= old_array->max_load / 2) {
      CHECK_LE(old_array->num_buckets, std::numeric_limits<size_t>::max() / 2);
      new_num_buckets = old_array->num_buckets * 2;
    } else {
      // Occupied reached max_load due to tombstones; rehash in place at the
      // same bucket count to reclaim tombstones without growing capacity.
      new_num_buckets = old_array->num_buckets;
    }

    Array* new_array = AllocateArray(new_num_buckets);
    if (old_array != EmptyArray()) {
      const size_t old_buckets = old_array->num_buckets;
      for (size_t b = 0; b < old_buckets; ++b) {
        const Bucket& bucket = old_array->buckets[b];
        uint8_t full =
            MatchFullBits(bucket.ctrl.load(std::memory_order_relaxed));
        while (full != 0) {
          const size_t s = static_cast<size_t>(Bits::FindLSBSetNonZero(full));
          ValueNode* vn = bucket.slots[s].load(std::memory_order_relaxed);
          const size_t hash = HashKey(GetExtractKey()(vn->value));
          InsertInArray</*kPublish=*/false>(new_array, hash, vn);
          full &= full - 1;
        }
      }
      old_arrays_.push_back(old_array);
    }
    ReleaseArray(new_array);
  }

  // Allocate a new empty Array of num_buckets Buckets.
  static Array* AllocateArray(size_t num_buckets) {
    CHECK_GE(num_buckets, 1u);
    // Make sure that num_buckets is a power of two.
    CHECK_EQ((num_buckets - 1) & num_buckets, 0u);
    CHECK_LE(num_buckets, (std::numeric_limits<size_t>::max() - sizeof(Array)) /
                                  sizeof(Bucket) +
                              1);
    auto* p = static_cast<Array*>(::operator new(
        ArraySize(num_buckets), std::align_val_t{alignof(Array)}));  // NOLINT
    p->num_buckets = num_buckets;
    p->bucket_mask = num_buckets - 1;
    p->max_load = num_buckets * kMaxLoadPerBucket;
    p->occupied = 0;
    for (size_t i = 0; i < num_buckets; ++i) {
      new (&p->buckets[i]) Bucket();
    }
    return p;
  }

  static void ReleaseMemory(std::vector<Array*>* old_arrays,
                            std::vector<ValueNode*>* old_nodes) {
    if (old_nodes != nullptr) {
      for (ValueNode* node : *old_nodes) {
        delete node;
      }
      delete old_nodes;
    }
    if (old_arrays != nullptr) {
      for (Array* arr : *old_arrays) {
        FreeArray(arr);
      }
      delete old_arrays;
    }
  }

  //
  // Fields modified by writers
  //
  absl::Mutex lock_;
  std::vector<Array*> old_arrays_;
  std::vector<ValueNode*> old_nodes_;
  std::atomic<size_t> size_;

  //
  // Fields accessed by readers
  //
  alignas(ABSL_CACHELINE_SIZE)
      gtl::CompressedTuple<std::atomic<Array*>, Hasher, EqualTo,
                           ExtractKey> array_hasher_equal_to_and_extract_key_;
};

}  // namespace internal_lockfree_hashtable
}  // namespace gtl

#endif  // THIRD_PARTY_GLOOP_UTIL_GTL_LOCKFREE_HASHTABLE_INTERNAL_H_
