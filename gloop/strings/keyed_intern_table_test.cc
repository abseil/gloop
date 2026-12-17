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

#include "gloop/strings/keyed_intern_table.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <thread>  // NOLINT(build/c++11)
#include <vector>

#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "benchmark/benchmark.h"
#include "gloop/strings/interntable_benchmark.h"
#include "gloop/util/gtl/stl_util.h"
#include "gloop/util/intops/safe_int.h"
#include "gloop/util/intops/strong_int.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace strings {
namespace {

using ::testing::Eq;
using ::testing::Ge;
using ::testing::Gt;
using ::testing::Le;
using ::testing::Lt;
using ::testing::Ne;
using ::testing::SizeIs;
using ::testing::Test;
using ::testing::Types;

constexpr std::array<absl::string_view, 4> kNonEmptyStrings = {
    {"a", "this is a long string",
     absl::string_view("string with embedded\0null", 25),
     absl::string_view("string with null at end\0", 23)}};

constexpr std::array<absl::string_view, 3> kEmptyStrings = {
    {"", absl::string_view(), absl::string_view(nullptr, 0)}};

DEFINE_SAFE_INT_TYPE(SafeTestInt, uint8_t, util_intops::LogFatalOnError);
DEFINE_STRONG_INT_TYPE(StrongTestInt, uint8_t);
enum class EnumClassStrictInt : uint8_t {};

template <typename T>
class KeyedInternTableInsertTest : public Test {};

TYPED_TEST_SUITE_P(KeyedInternTableInsertTest);

TYPED_TEST_P(KeyedInternTableInsertTest, InsertLookupNonEmpty) {
  KeyedInternTable<TypeParam> x;
  size_t expected_size = 0;
  for (absl::string_view s : kNonEmptyStrings) {
    SCOPED_TRACE(s);
    EXPECT_THAT(x, SizeIs(expected_size));
    // Value not in table.
    EXPECT_THAT(x.ToKey(s), Eq(std::nullopt));
    const TypeParam result = x.Insert(s);
    EXPECT_THAT(result, Eq(static_cast<TypeParam>(expected_size)));
    ++expected_size;
    // Double insertion results in consistent identifier.
    EXPECT_THAT(x.Insert(s), Eq(result));
    // Check the stored value is consistent.
    EXPECT_THAT(x.ToStringView(result), Eq(s));
    // Value now in table; check identifier is consistent.
    EXPECT_THAT(x.ToKey(s), Eq(result));
    EXPECT_THAT(x, SizeIs(expected_size));
    // Check that string data was copied into the table, i.e. the pointed-to
    // data are in different memory locations.
    // Cast the pointers to void* to prevent gTest from trying to print them as
    // C-strings. They are not null terminated.
    EXPECT_THAT(static_cast<const void*>(x.ToStringView(result).data()),
                Ne(static_cast<const void*>(s.data())));
  }
}

TYPED_TEST_P(KeyedInternTableInsertTest, InsertLookupEmpty) {
  KeyedInternTable<TypeParam> x;
  EXPECT_THAT(x, SizeIs(0));
  // Value not initially in table.
  EXPECT_THAT(x.ToKey(kEmptyStrings[0]), Eq(std::nullopt));

  for (absl::string_view s : kEmptyStrings) {
    SCOPED_TRACE(s);
    const TypeParam result = x.Insert(s);
    // Double insertion results in consistent identifier.
    EXPECT_THAT(x.Insert(s), Eq(result));
    // Check the stored value is consistent.
    EXPECT_THAT(x.ToStringView(result), Eq(s));
    // Value now in table; check identifier is consistent.
    EXPECT_THAT(x.ToKey(s), Eq(result));
    EXPECT_THAT(x, SizeIs(1));
  }
}

// Verifies that Reserve() executes without crashing for valid sizes.
TYPED_TEST_P(KeyedInternTableInsertTest, ReservePositive) {
  KeyedInternTable<TypeParam> x;
  x.Reserve(0);
  x.Reserve(10);
  x.Reserve(0);
  EXPECT_THAT(x, SizeIs(0));
}

REGISTER_TYPED_TEST_SUITE_P(KeyedInternTableInsertTest, InsertLookupNonEmpty,
                            InsertLookupEmpty, ReservePositive);

using IntegralTypes =
    Types<uint8_t, int8_t, uint16_t, int16_t, uint32_t, int32_t, uint64_t,
          int64_t, SafeTestInt, StrongTestInt, EnumClassStrictInt>;
INSTANTIATE_TYPED_TEST_SUITE_P(KeyedInternTableInsertTestInstantiation,
                               KeyedInternTableInsertTest, IntegralTypes);

template <typename T>
class KeyedInternTableOverflowDeathTest : public Test {};

TYPED_TEST_SUITE_P(KeyedInternTableOverflowDeathTest);

TYPED_TEST_P(KeyedInternTableOverflowDeathTest, Overflow) {
  // Can not use std::numeric_limits<TypeParam> since
  // std::is_integral_v<TypeParam> might be false.  However all the TypeParam
  // have an effective range of uint8.
  constexpr uint8_t kUint8Max = std::numeric_limits<uint8_t>::max();
  static_assert(sizeof(TypeParam) == 1, "TypeParam too large");
  static_assert(static_cast<int>(static_cast<TypeParam>(kUint8Max)) ==
                    static_cast<int>(kUint8Max),
                "Round-trip to a larger signed int should be lossless");

  KeyedInternTable<TypeParam> x;
  for (int i = 0; i <= kUint8Max; ++i) {
    x.Insert(absl::StrCat(i));
  }
  EXPECT_THAT(x, SizeIs(static_cast<size_t>(kUint8Max) + 1));
  EXPECT_DEATH(x.Insert("abc123"), "256");
}

TYPED_TEST_P(KeyedInternTableOverflowDeathTest, ReserveNegative) {
  KeyedInternTable<TypeParam> x;
  EXPECT_DEATH(x.Reserve(-1), "Reserve()");
}

TYPED_TEST_P(KeyedInternTableOverflowDeathTest, ReserveOverflow) {
  KeyedInternTable<TypeParam> x;
  constexpr size_t kLimit = std::numeric_limits<uint8_t>::max();
  EXPECT_DEATH(x.Reserve(kLimit + 1), "Reserve()");
}

REGISTER_TYPED_TEST_SUITE_P(KeyedInternTableOverflowDeathTest, Overflow,
                            ReserveNegative, ReserveOverflow);

using OverflowIntegralTypes = Types<uint8_t, SafeTestInt, EnumClassStrictInt>;
INSTANTIATE_TYPED_TEST_SUITE_P(KeyedInternTableOverflowDeathTestInstantiation,
                               KeyedInternTableOverflowDeathTest,
                               OverflowIntegralTypes);

template <typename RNG>
std::string RandomString(RNG* rng) {
  std::string str;
  str.resize(std::uniform_int_distribution<size_t>(0, 20)(*rng));
  std::generate(str.begin(), str.end(), [rng] {
    return static_cast<char>(std::uniform_int_distribution<int>(0, 255)(*rng));
  });
  return str;
}

TEST(KeyedInternTableTest, StressTest) {
  std::mt19937 rng(GTEST_FLAG_GET(random_seed));
  std::vector<std::string> random_strings;
  constexpr size_t kBufferLength = 4096;
  for (size_t i = 0; i < kBufferLength; ++i) {
    random_strings.push_back(RandomString(&rng));
  }
  // Check that the total length of strings stored is greater than the length
  // of the initial Arena buffer.
  const size_t total_length = std::accumulate(
      random_strings.begin(), random_strings.end(), size_t{0},
      [](size_t length, absl::string_view s) { return length + s.size(); });
  ASSERT_THAT(total_length, Gt(kBufferLength));
  using MappedInt = int32_t;
  std::vector<MappedInt> mapped_values;
  KeyedInternTable<MappedInt> x(kBufferLength);
  for (absl::string_view s : random_strings) {
    mapped_values.push_back(x.Insert(s));
  }
  const size_t number_of_unique_strings = [&random_strings] {
    auto tmp = random_strings;
    gtl::STLSortAndRemoveDuplicates(&tmp);
    return tmp.size();
  }();
  EXPECT_THAT(x, SizeIs(number_of_unique_strings));
  for (size_t i = 0; i < mapped_values.size(); ++i) {
    SCOPED_TRACE(absl::StrCat("i=", i));
    EXPECT_THAT(x.ToStringView(mapped_values[i]), Eq(random_strings[i]));
  }
}

TEST(KeyedInternTableTest, PointerStabilityAcrossGrowth) {
  constexpr size_t kNumStrings = 12000;
  KeyedInternTable<uint32_t> table;
  std::vector<std::string> expected;
  std::vector<uint32_t> keys;
  std::vector<absl::string_view> views;
  expected.reserve(kNumStrings);
  keys.reserve(kNumStrings);
  views.reserve(kNumStrings);

  for (size_t i = 0; i < kNumStrings; ++i) {
    // Mix short (<128 B) and medium (>=128 B) strings across chunk and block
    // boundaries.
    std::string s = (i % 97 == 0)
                        ? absl::StrCat("medium_", i, "_", std::string(140, 'm'))
                        : absl::StrCat("key_", i, "_payload");
    uint32_t key = table.Insert(s);
    EXPECT_THAT(key, Eq(static_cast<uint32_t>(i)));
    views.push_back(table.ToStringView(key));
    keys.push_back(key);
    expected.push_back(std::move(s));
  }

  ASSERT_THAT(table, SizeIs(kNumStrings));
  for (size_t i = 0; i < kNumStrings; ++i) {
    absl::string_view current = table.ToStringView(keys[i]);
    EXPECT_THAT(views[i], Eq(expected[i]));
    EXPECT_THAT(current, Eq(expected[i]));
    EXPECT_THAT(static_cast<const void*>(views[i].data()),
                Eq(static_cast<const void*>(current.data())));
    EXPECT_THAT(table.ToKey(expected[i]), Eq(keys[i]));
  }
}

TEST(KeyedInternTableTest, OversizedStringsAndBoundaryLengths) {
  KeyedInternTable<uint32_t> table;
  // Boundary lengths: 127/128 (ArenaString 1B vs 4B prefix), 65532/65533
  // (compact 64 KiB chunk vs overflow), and large overflow strings.
  std::vector<std::string> inputs = {
      std::string(127, 'a'),   std::string(128, 'b'),
      std::string(65532, 'c'), std::string(65533, 'd'),
      std::string(70000, 'e'), std::string(200000, 'f'),
  };
  // Include oversized string with embedded NUL bytes.
  std::string nul_large(80000, 'g');
  nul_large[0] = '\0';
  nul_large[40000] = '\0';
  nul_large[79999] = '\0';
  inputs.push_back(std::move(nul_large));
  // Add many distinct overflow strings to force OverflowMap rehashing and
  // verify pointer stability across overflow rehashes.
  for (int i = 0; i < 64; ++i) {
    inputs.push_back(
        absl::StrCat("overflow_", i, "_", std::string(66000, 'z')));
  }

  std::vector<uint32_t> keys;
  std::vector<absl::string_view> saved_views;
  keys.reserve(inputs.size());
  saved_views.reserve(inputs.size());
  for (const std::string& s : inputs) {
    uint32_t key = table.Insert(s);
    keys.push_back(key);
    saved_views.push_back(table.ToStringView(key));
  }

  ASSERT_THAT(table, SizeIs(inputs.size()));
  for (size_t i = 0; i < inputs.size(); ++i) {
    EXPECT_THAT(table.Insert(inputs[i]), Eq(keys[i]));
    EXPECT_THAT(table.ToKey(inputs[i]), Eq(keys[i]));
    absl::string_view current = table.ToStringView(keys[i]);
    EXPECT_THAT(saved_views[i], Eq(inputs[i]));
    EXPECT_THAT(current, Eq(inputs[i]));
    EXPECT_THAT(static_cast<const void*>(saved_views[i].data()),
                Eq(static_cast<const void*>(current.data())));
  }
}

TEST(KeyedInternTableTest, EmptyStringMixedWithNonEmptyAndOverflow) {
  KeyedInternTable<uint32_t> table;
  EXPECT_THAT(table.ArenaBytesAllocated(), Eq(0));

  uint32_t k0 = table.Insert("first");
  uint32_t k_empty = table.Insert("");
  uint32_t k_large = table.Insert(std::string(70000, 'x'));
  uint32_t k_last = table.Insert("last");

  EXPECT_THAT(k0, Eq(0u));
  EXPECT_THAT(k_empty, Eq(1u));
  EXPECT_THAT(k_large, Eq(2u));
  EXPECT_THAT(k_last, Eq(3u));
  EXPECT_THAT(table.Insert(absl::string_view()), Eq(k_empty));
  EXPECT_THAT(table.Insert(absl::string_view(nullptr, 0)), Eq(k_empty));
  EXPECT_THAT(table.ToKey(""), Eq(k_empty));
  EXPECT_THAT(table.ToStringView(k_empty), Eq(""));
  EXPECT_THAT(table.ToStringView(k0), Eq("first"));
  EXPECT_THAT(table.ToStringView(k_large).size(), Eq(70000));
  EXPECT_THAT(table.ToStringView(k_last), Eq("last"));
  EXPECT_THAT(table, SizeIs(4));
}

TEST(KeyedInternTableTest, CustomBlockSizesAndMaxChunkOffset) {
  // Block sizes below min and above max are clamped cleanly.
  KeyedInternTable<uint32_t> tiny_block(0);
  KeyedInternTable<uint32_t> huge_block(size_t{1} << 20);
  const std::string medium(300, 'q');
  EXPECT_THAT(tiny_block.ToStringView(tiny_block.Insert(medium)), Eq(medium));
  EXPECT_THAT(huge_block.ToStringView(huge_block.Insert(medium)), Eq(medium));

  // Fill a full 64 KiB chunk down to the final byte (offset 65535 = 0xFFFF).
  KeyedInternTable<uint32_t> table;
  std::vector<uint32_t> keys;
  for (int i = 0; i < 40000; ++i) {
    // 1-byte and 2-byte strings pack tightly up to offset 65535.
    std::string s;
    s.push_back(static_cast<char>((i >> 8) & 0xFF));
    s.push_back(static_cast<char>(i & 0xFF));
    keys.push_back(table.Insert(s));
  }
  for (int i = 0; i < 40000; ++i) {
    std::string s;
    s.push_back(static_cast<char>((i >> 8) & 0xFF));
    s.push_back(static_cast<char>(i & 0xFF));
    EXPECT_THAT(table.ToStringView(keys[i]), Eq(s));
  }
}

TEST(KeyedInternTableTest, ReserveLargeAndPopulate) {
  constexpr size_t kCount = 10000;
  KeyedInternTable<uint32_t> table;
  table.Reserve(kCount * 2);
  EXPECT_THAT(table, SizeIs(0));
  for (size_t i = 0; i < kCount; ++i) {
    EXPECT_THAT(table.Insert(absl::StrCat("reserved_", i)),
                Eq(static_cast<uint32_t>(i)));
  }
  EXPECT_THAT(table, SizeIs(kCount));
  for (size_t i = 0; i < kCount; ++i) {
    EXPECT_THAT(table.ToStringView(static_cast<uint32_t>(i)),
                Eq(absl::StrCat("reserved_", i)));
  }
}

TEST(KeyedInternTableTest, ArenaBytesAllocatedThreadSafeAndMonotonic) {
  KeyedInternTable<uint32_t> table;
  EXPECT_THAT(table.ArenaBytesAllocated(), Eq(0));
  table.Insert("");
  EXPECT_THAT(table.ArenaBytesAllocated(), Eq(0));

  std::atomic<bool> done{false};
  std::atomic<bool> monotonic{true};
  std::thread reader([&] {
    size_t prev = 0;
    while (!done.load(std::memory_order_acquire)) {
      size_t cur = table.ArenaBytesAllocated();
      if (cur < prev) {
        monotonic.store(false, std::memory_order_relaxed);
      }
      prev = cur;
    }
  });

  size_t writer_prev = 0;
  for (int i = 0; i < 10000; ++i) {
    if (i == 5000) {
      table.Insert(std::string(70000, 'o'));
    } else {
      table.Insert(absl::StrCat("tsan_entry_", i));
    }
    size_t cur = table.ArenaBytesAllocated();
    EXPECT_THAT(cur, Ge(writer_prev));
    writer_prev = cur;
  }
  done.store(true, std::memory_order_release);
  reader.join();

  EXPECT_TRUE(monotonic.load(std::memory_order_relaxed));
  EXPECT_THAT(table.ArenaBytesAllocated(), Gt(size_t{70000}));
}

TEST(KeyedInternTableTest, CompactFootprint) {
  // Small table uses progressive initial chunk instead of a 4 KiB block.
  KeyedInternTable<uint32_t> small_table;
  for (int i = 0; i < 10; ++i) {
    small_table.Insert(absl::StrCat("user_00000000", i));
  }
  EXPECT_THAT(small_table.ArenaBytesAllocated(), Le(size_t{512}));

  // 50k 18-byte strings (~950 KB encoded) stay tightly packed without huge
  // chunk overshoot.
  KeyedInternTable<uint32_t> large_table;
  for (int i = 0; i < 50000; ++i) {
    large_table.Insert(absl::StrCat("mdb/user_", 100000000 + i));
  }
  EXPECT_THAT(large_table.ArenaBytesAllocated(), Ge(size_t{950000}));
  EXPECT_THAT(large_table.ArenaBytesAllocated(), Lt(size_t{1100000}));
}

// A benchmark, with XX% of the strings getting (100 - XX)% of the activity.
void InternWithKeyedInternTable(benchmark::State& state, int num_strings,
                                double hot_fraction) {
  const int kMeanInternsPerString = 10;
  InternTableBenchmark bench(testing::UnitTest::GetInstance()->random_seed(),
                             num_strings, kMeanInternsPerString * num_strings,
                             hot_fraction);
  for (auto s : state) {
    strings::KeyedInternTable<uint64_t> intbl;
    for (int index : bench.indices) {
      intbl.Insert(bench.strings[index]);
    }
    CHECK_LE(intbl.size(), num_strings);
  }
}

// A benchmark, with XX% of the strings getting (100 - XX)% of the activity.
// Iters * num_strings is always == kMaxForManyTableSizes for benchmarking.
void InternWithKeyedInternTableManyTableSizes(benchmark::State& state,
                                              int iters, int num_strings,
                                              double hot_fraction) {
  state.PauseTiming();
  const int kMeanInternsPerString = 10;
  InternTableBenchmark bench(testing::UnitTest::GetInstance()->random_seed(),
                             num_strings, kMeanInternsPerString * num_strings,
                             hot_fraction);
  state.ResumeTiming();
  while (iters-- > 0) {
    strings::KeyedInternTable<uint64_t> intbl;
    for (int index : bench.indices) {
      intbl.Insert(bench.strings[index]);
    }
    CHECK_LE(intbl.size(), num_strings);
  }
}

void BM_KeyedInternTableInsertString_90_10(benchmark::State& state) {
  const int n = state.range(0);

  InternWithKeyedInternTable(state, n, 0.9);
}
BENCHMARK(BM_KeyedInternTableInsertString_90_10)->Range(1 << 8, 1 << 18);

void BM_KeyedInternTableInsertString_80_20(benchmark::State& state) {
  const int n = state.range(0);

  InternWithKeyedInternTable(state, n, 0.8);
}
BENCHMARK(BM_KeyedInternTableInsertString_80_20)->Range(1 << 8, 1 << 18);

void BM_KeyedInternTableInsertString_80_20_ManyTableSizes(
    benchmark::State& state) {
  for (auto s : state) {
    for (int n = kMinForManyTableSizes; n < kMaxForManyTableSizes;
         n *= kMultiplierForManyTableSizes) {
      InternWithKeyedInternTableManyTableSizes(state, kMaxForManyTableSizes / n,
                                               n, 0.8);
    }
  }
}
BENCHMARK(BM_KeyedInternTableInsertString_80_20_ManyTableSizes);

}  // namespace
}  // namespace strings
