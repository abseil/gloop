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

#include "gloop/util/gtl/flat_internal.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/strings/cord.h"
#include "gloop/util/gtl/requires.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace gtl {
namespace internal_flat {
namespace {

using ::testing::ElementsAre;
using ::testing::Pair;

TEST(FlatInternalTest, VerifyHintForEmptyArray) {
  const std::vector<int> rep;
  const std::less<int> cmp;
  // Any hint in an empty array is perfect.
  EXPECT_THAT(verify_hint(rep, rep.end(), 1, cmp),
              Pair(VerifyHintResult::kPerfectHint, rep.end()));
}

TEST(FlatInternalTest, VerifyPerfectHint) {
  const std::vector<int> rep = {2, 4, 6};
  const std::less<int> cmp;
  // Trying perfect begin/end hints.
  EXPECT_THAT(verify_hint(rep, rep.begin(), 1, cmp),
              Pair(VerifyHintResult::kPerfectHint, rep.begin()));
  EXPECT_THAT(verify_hint(rep, rep.end(), 7, cmp),
              Pair(VerifyHintResult::kPerfectHint, rep.end()));
  // Trying perfect non-begin/end hints.
  EXPECT_THAT(verify_hint(rep, rep.begin() + 1, 3, cmp),
              Pair(VerifyHintResult::kPerfectHint, rep.begin() + 1));
  EXPECT_THAT(verify_hint(rep, rep.begin() + 2, 5, cmp),
              Pair(VerifyHintResult::kPerfectHint, rep.begin() + 2));
  // Not testing duplicates here, as there could be no perfect hint for them.
}

TEST(FlatInternalTest, VerifyBadHint) {
  const std::vector<int> rep = {2, 4, 6};
  const std::less<int> cmp;
  // Trying bad begin/end hints for non-duplicates.
  EXPECT_THAT(verify_hint(rep, rep.begin(), 3, cmp).first,
              VerifyHintResult::kBadHint);
  EXPECT_THAT(verify_hint(rep, rep.end(), 1, cmp).first,
              VerifyHintResult::kBadHint);
  // Trying bad begin/end hints for duplicates.
  EXPECT_THAT(verify_hint(rep, rep.begin(), 2, cmp),
              Pair(VerifyHintResult::kKeyExists, rep.begin()));
  EXPECT_THAT(verify_hint(rep, rep.end(), 6, cmp),
              Pair(VerifyHintResult::kKeyExists, rep.end() - 1));
  // Trying bad non-begin/end hints for non-duplicates.
  EXPECT_THAT(verify_hint(rep, rep.begin() + 1, 5, cmp).first,
              VerifyHintResult::kBadHint);
  EXPECT_THAT(verify_hint(rep, rep.begin() + 1, 1, cmp).first,
              VerifyHintResult::kBadHint);
  // Trying bad non-begin/end hints for duplicates.
  EXPECT_THAT(verify_hint(rep, rep.begin() + 1, 6, cmp).first,
              VerifyHintResult::kBadHint);
  EXPECT_THAT(verify_hint(rep, rep.begin() + 1, 4, cmp),
              Pair(VerifyHintResult::kKeyExists, rep.begin() + 1));
  EXPECT_THAT(verify_hint(rep, rep.begin() + 1, 2, cmp),
              Pair(VerifyHintResult::kKeyExists, rep.begin()));
}

TEST(FlatInternalTest, MultiInsertUniqueWithPerfectHint) {
  const value_compare<std::less<int>> cmp;
  std::vector<std::pair<int, int>> rep;
  // Any hint in an empty array is perfect.
  multi_insert_hint(&rep, rep.end(), std::make_pair(1, 1), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(1, 1)));
  // Insert unique item with hint.
  multi_insert_hint(&rep, rep.end(), std::make_pair(2, 2), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(1, 1), Pair(2, 2)));
  // Insert unique item with hint.
  multi_insert_hint(&rep, rep.begin(), std::make_pair(0, 0), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(0, 0), Pair(1, 1), Pair(2, 2)));
}

TEST(FlatInternalTest, MultiInsertDuplicatesWithPerfectHint) {
  const value_compare<std::less<int>> cmp;
  std::vector<std::pair<int, int>> rep = {{1, 1}};
  // Insert a duplicate before.
  multi_insert_hint(&rep, rep.begin(), std::make_pair(1, 2), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(1, 2), Pair(1, 1)));
  // Insert a duplicate after.
  multi_insert_hint(&rep, rep.end(), std::make_pair(1, 3), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(1, 2), Pair(1, 1), Pair(1, 3)));
  // Insert a duplicate in the middle.
  multi_insert_hint(&rep, rep.begin() + 1, std::make_pair(1, 4), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(1, 2), Pair(1, 4), Pair(1, 1), Pair(1, 3)));
}

TEST(FlatInternalTest, MultiInsertUniqueWithBadHint) {
  const value_compare<std::less<int>> cmp;
  std::vector<std::pair<int, int>> rep = {{1, 1}, {2, 2}};
  multi_insert_hint(&rep, rep.begin(), std::make_pair(3, 3), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(1, 1), Pair(2, 2), Pair(3, 3)));
  multi_insert_hint(&rep, rep.end(), std::make_pair(0, 0), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(0, 0), Pair(1, 1), Pair(2, 2), Pair(3, 3)));
}

TEST(FlatInternalTest, MultiInsertDuplicatesWithBadHint) {
  const value_compare<std::less<int>> cmp;
  std::vector<std::pair<int, int>> rep = {{0, 0}, {1, 1}, {2, 2}};
  // Insert a duplicate with a hint before a correct one. Insert at lower bound.
  multi_insert_hint(&rep, rep.begin(), std::make_pair(1, 2), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(0, 0), Pair(1, 2), Pair(1, 1), Pair(2, 2)));
  // Insert a duplicate with a hint after a correct one. Insert at upper bound.
  multi_insert_hint(&rep, rep.end(), std::make_pair(1, 0), cmp);
  EXPECT_THAT(rep, ElementsAre(Pair(0, 0), Pair(1, 2), Pair(1, 1), Pair(1, 0),
                               Pair(2, 2)));
}

struct EmptyRep {
  using const_pointer = const char*;
  using pointer = char*;
};

struct RepWithData {
  using const_pointer = const char*;
  using pointer = char*;
  const_pointer data() const noexcept { return nullptr; }
  pointer data() noexcept { return nullptr; }
};

template <typename Rep>
class SampleFlatContainer
    : public FlatContainersMaybeExportData<Rep, SampleFlatContainer<Rep>> {
  friend const Rep& internal_flat::GetInternalRepresentation<>(
      const SampleFlatContainer& container);

  Rep& rep() { return rep_; }
  const Rep& rep() const { return rep_; }

  Rep rep_;
};

template <typename T>
inline constexpr bool kHasData =
    gtl::Requires<T>([](auto&& t) -> decltype(t.data()) {});

TEST(FlatInternalTest, FlatContainersMaybeExportDataWithoutData) {
  static_assert(!kHasData<SampleFlatContainer<EmptyRep>>,
                "FlatContainer shouldn't have data() if the rep doesn't");
  // Make sure instantiating such flat container doesn't lead to an error.
  (void)SampleFlatContainer<EmptyRep>{};
}

TEST(FlatInternalTest, FlatContainersMaybeExportDataWithData) {
  SampleFlatContainer<RepWithData> cont{};
  EXPECT_TRUE(cont.data() == nullptr);
  static_assert(!std::is_assignable<decltype(*cont.data()), char>());
  const SampleFlatContainer<RepWithData> const_cont{};
  EXPECT_TRUE(const_cont.data() == nullptr);
  static_assert(!std::is_assignable<decltype(*const_cont.data()), char>());
}

TEST(FlatInternalTest, ConstexprAssigmentWorks) {
  std::tuple<std::pair<int, int>, int> array[] = {
      std::make_tuple(std::make_pair(0, 1), 2),
      std::make_tuple(std::make_pair(3, 4), 5)};
  EXPECT_NE(array[0], array[1]);
  ConstexprHelper<std::tuple<std::pair<int, int>, int>>::Assign(&array[0],
                                                                &array[1]);
  EXPECT_EQ(array[0], array[1]);
}

TEST(FlatInternalTest, DefaultStringLess) {
  auto less = DefaultLess<std::string>{};

  EXPECT_TRUE(less(std::string("abc"), absl::Cord("def")));
  EXPECT_TRUE(less(std::string("abc"), absl::Cord("abcdef")));
  EXPECT_FALSE(less(std::string("abc"), absl::Cord("abc")));
  EXPECT_FALSE(less(std::string("abcdef"), absl::Cord("abc")));
  EXPECT_FALSE(less(std::string("def"), absl::Cord("abc")));
}

TEST(FlatInternalTest, OrderedBinarySearchBoundaries) {
  std::vector<int> sizes;
  for (int n = 0; n <= 33; ++n) sizes.push_back(n);
  for (int n : {63, 64, 65, 127, 128, 129, 255, 256, 257}) sizes.push_back(n);

  for (int n : sizes) {
    // Ascending unique integers with std::less.
    std::vector<int> asc;
    asc.reserve(n);
    for (int i = 0; i < n; ++i) asc.push_back(i * 2 + 1);

    for (int q = 0; q <= n * 2 + 1; ++q) {
      auto exp_lb = std::lower_bound(asc.begin(), asc.end(), q, std::less<>{});
      auto exp_ub = std::upper_bound(asc.begin(), asc.end(), q, std::less<>{});
      EXPECT_EQ(ordered_lower_bound(asc.begin(), asc.end(), q, std::less<>{}),
                exp_lb)
          << "n=" << n << " q=" << q;
      EXPECT_EQ(ordered_upper_bound(asc.begin(), asc.end(), q, std::less<>{}),
                exp_ub)
          << "n=" << n << " q=" << q;
      auto exp_find =
          (exp_lb != asc.end() && *exp_lb == q) ? exp_lb : asc.end();
      EXPECT_EQ(ordered_find_unique(asc.begin(), asc.end(), q, std::less<>{}),
                exp_find);
      EXPECT_EQ(ordered_find(asc.begin(), asc.end(), q, std::less<>{}),
                exp_find);
      EXPECT_EQ(
          ordered_equal_range_unique(asc.begin(), asc.end(), q, std::less<>{}),
          std::make_pair(exp_lb, exp_ub));
    }

    // Descending unique integers with std::greater.
    std::vector<int> desc(asc.rbegin(), asc.rend());
    for (int q = 0; q <= n * 2 + 1; ++q) {
      auto exp_lb =
          std::lower_bound(desc.begin(), desc.end(), q, std::greater<>{});
      auto exp_ub =
          std::upper_bound(desc.begin(), desc.end(), q, std::greater<>{});
      EXPECT_EQ(
          ordered_lower_bound(desc.begin(), desc.end(), q, std::greater<>{}),
          exp_lb);
      EXPECT_EQ(
          ordered_upper_bound(desc.begin(), desc.end(), q, std::greater<>{}),
          exp_ub);
      auto exp_find =
          (exp_lb != desc.end() && *exp_lb == q) ? exp_lb : desc.end();
      EXPECT_EQ(
          ordered_find_unique(desc.begin(), desc.end(), q, std::greater<>{}),
          exp_find);
      EXPECT_EQ(ordered_equal_range_unique(desc.begin(), desc.end(), q,
                                           std::greater<>{}),
                std::make_pair(exp_lb, exp_ub));
    }
  }

  // Duplicates in lower_bound/upper_bound/ordered_find.
  const std::vector<int> dups = {1, 2, 2, 2, 5, 5, 9};
  for (int q = 0; q <= 10; ++q) {
    auto exp_lb = std::lower_bound(dups.begin(), dups.end(), q, std::less<>{});
    auto exp_ub = std::upper_bound(dups.begin(), dups.end(), q, std::less<>{});
    EXPECT_EQ(ordered_lower_bound(dups.begin(), dups.end(), q, std::less<>{}),
              exp_lb);
    EXPECT_EQ(ordered_upper_bound(dups.begin(), dups.end(), q, std::less<>{}),
              exp_ub);
    auto exp_find =
        (exp_lb != dups.end() && *exp_lb == q) ? exp_lb : dups.end();
    EXPECT_EQ(ordered_find(dups.begin(), dups.end(), q, std::less<>{}),
              exp_find);
  }

  // Non-random-access iterator fallback.
  const std::list<int> lst = {1, 3, 5, 7, 9};
  for (int q = 0; q <= 10; ++q) {
    EXPECT_EQ(ordered_lower_bound(lst.begin(), lst.end(), q, std::less<>{}),
              std::lower_bound(lst.begin(), lst.end(), q, std::less<>{}));
    EXPECT_EQ(ordered_upper_bound(lst.begin(), lst.end(), q, std::less<>{}),
              std::upper_bound(lst.begin(), lst.end(), q, std::less<>{}));
  }
}

TEST(FlatInternalTest, OrderedThreeWayStringSearchEdgeCases) {
  // Empty container with const char* / string_view / string queries.
  const std::vector<std::string> empty;
  EXPECT_EQ(
      ordered_find_unique(empty.begin(), empty.end(), "abc", std::less<>{}),
      empty.end());
  EXPECT_EQ(ordered_equal_range_unique(empty.begin(), empty.end(), "abc",
                                       std::less<>{}),
            std::make_pair(empty.end(), empty.end()));

  // Includes empty string and embedded NUL bytes.
  const std::vector<std::string> strs = {
      "", "a", std::string("a\0b", 3), std::string("a\0c", 3), "aa", "b"};
  for (size_t i = 0; i < strs.size(); ++i) {
    EXPECT_EQ(
        ordered_find_unique(strs.begin(), strs.end(), strs[i], std::less<>{}),
        strs.begin() + i);
    EXPECT_EQ(ordered_find_unique(strs.begin(), strs.end(),
                                  std::string_view(strs[i]), std::less<>{}),
              strs.begin() + i);
    EXPECT_EQ(
        ordered_equal_range_unique(strs.begin(), strs.end(),
                                   std::string_view(strs[i]), std::less<>{}),
        std::make_pair(strs.begin() + i, strs.begin() + i + 1));
  }
  EXPECT_EQ(ordered_find_unique(strs.begin(), strs.end(), "a", std::less<>{}),
            strs.begin() + 1);
  EXPECT_EQ(ordered_find_unique(strs.begin(), strs.end(), "ab", std::less<>{}),
            strs.end());
  EXPECT_EQ(
      ordered_equal_range_unique(strs.begin(), strs.end(), "ab", std::less<>{}),
      std::make_pair(strs.begin() + 5, strs.begin() + 5));
}

TEST(FlatInternalTest, PrepareContainerPreservesOrderAndStability) {
  const value_compare<std::less<int>> vcmp;

  // Strictly sorted unique.
  {
    std::vector<std::pair<int, int>> v = {{1, 10}, {2, 20}, {3, 30}};
    prepare_container</*allow_duplicates=*/false>(&v, vcmp);
    EXPECT_THAT(v, ElementsAre(Pair(1, 10), Pair(2, 20), Pair(3, 30)));
  }
  // Sorted with duplicates: unique keeps FIRST, multi keeps relative order.
  {
    std::vector<std::pair<int, int>> v = {{1, 1}, {1, 2}, {2, 1},
                                          {3, 1}, {3, 2}, {3, 3}};
    auto multi = v;
    prepare_container</*allow_duplicates=*/false>(&v, vcmp);
    EXPECT_THAT(v, ElementsAre(Pair(1, 1), Pair(2, 1), Pair(3, 1)));
    prepare_container</*allow_duplicates=*/true>(&multi, vcmp);
    EXPECT_THAT(multi, ElementsAre(Pair(1, 1), Pair(1, 2), Pair(2, 1),
                                   Pair(3, 1), Pair(3, 2), Pair(3, 3)));
  }
  // Unsorted with duplicates across small/medium/large sizes.
  for (int n : {0, 1, 2, 7, 8, 9, 16, 24, 25, 64, 128, 256, 1050}) {
    std::vector<int> ints;
    ints.reserve(n);
    for (int i = 0; i < n; ++i) ints.push_back((n - i) % std::max(1, n / 2));
    prepare_container</*allow_duplicates=*/false>(&ints, std::less<int>{});
    EXPECT_TRUE(std::is_sorted(ints.begin(), ints.end()));
    EXPECT_EQ(std::adjacent_find(ints.begin(), ints.end()), ints.end());
  }
  // Non-trivially-copy-assignable strings across insertion-sort boundary.
  for (int n : {0, 1, 4, 8, 9, 16, 32}) {
    std::vector<std::string> strs;
    for (int i = n - 1; i >= 0; --i) {
      strs.push_back("k" + std::to_string(i / 2));
    }
    prepare_container</*allow_duplicates=*/false>(&strs, std::less<>{});
    EXPECT_TRUE(std::is_sorted(strs.begin(), strs.end()));
    EXPECT_EQ(std::adjacent_find(strs.begin(), strs.end()), strs.end());
  }
  // Non-trivially-copy-assignable key-value pairs verify relative order
  // preservation across both len <= 8 (stable_insertion_sort) and len > 8.
  {
    std::vector<std::pair<int, std::string>> small = {
        {3, "c1"}, {1, "a1"}, {2, "b1"}, {1, "a2"}, {3, "c2"}, {2, "b2"}};
    auto multi = small;
    prepare_container</*allow_duplicates=*/false>(&small, vcmp);
    EXPECT_THAT(small,
                ElementsAre(Pair(1, "a1"), Pair(2, "b1"), Pair(3, "c1")));
    prepare_container</*allow_duplicates=*/true>(&multi, vcmp);
    EXPECT_THAT(multi,
                ElementsAre(Pair(1, "a1"), Pair(1, "a2"), Pair(2, "b1"),
                            Pair(2, "b2"), Pair(3, "c1"), Pair(3, "c2")));
  }
  {
    std::vector<std::pair<int, std::string>> medium = {
        {3, "c1"}, {1, "a1"}, {4, "d1"}, {2, "b1"}, {1, "a2"},
        {3, "c2"}, {2, "b2"}, {4, "d2"}, {1, "a3"}, {3, "c3"}};
    auto multi = medium;
    prepare_container</*allow_duplicates=*/false>(&medium, vcmp);
    EXPECT_THAT(medium, ElementsAre(Pair(1, "a1"), Pair(2, "b1"), Pair(3, "c1"),
                                    Pair(4, "d1")));
    prepare_container</*allow_duplicates=*/true>(&multi, vcmp);
    EXPECT_THAT(multi, ElementsAre(Pair(1, "a1"), Pair(1, "a2"), Pair(1, "a3"),
                                   Pair(2, "b1"), Pair(2, "b2"), Pair(3, "c1"),
                                   Pair(3, "c2"), Pair(3, "c3"), Pair(4, "d1"),
                                   Pair(4, "d2")));
  }
  // Proxy-reference container (std::vector<bool>) across insertion-sort and
  // std::sort boundaries.
  for (int n : {2, 4, 8, 24, 30}) {
    std::vector<bool> bits;
    for (int i = 0; i < n; ++i) bits.push_back((i % 2) == 0);
    auto multi = bits;
    prepare_container</*allow_duplicates=*/false>(&bits, std::less<bool>{});
    EXPECT_THAT(bits, ElementsAre(false, true));
    prepare_container</*allow_duplicates=*/true>(&multi, std::less<bool>{});
    EXPECT_EQ(multi.size(), static_cast<size_t>(n));
    EXPECT_TRUE(std::is_sorted(multi.begin(), multi.end()));
    EXPECT_FALSE(multi.front());
    EXPECT_TRUE(multi.back());
  }
}

namespace {
enum class BucketedEnum : int {};

// Orders distinct enumerators into equivalence classes of size 4.
bool operator<(BucketedEnum a, BucketedEnum b) {
  return (static_cast<int>(a) / 4) < (static_cast<int>(b) / 4);
}
}  // namespace

TEST(FlatInternalTest, PrepareContainerPreservesStabilityForCustomEnumOrder) {
  // Exercise len > 24 with interleaved equivalent enumerators so an enum must
  // not be dispatched to unstable std::sort.
  std::vector<BucketedEnum> input;
  for (int sub = 0; sub < 4; ++sub) {
    for (int bucket = 9; bucket >= 0; --bucket) {
      input.push_back(static_cast<BucketedEnum>(bucket * 4 + sub));
    }
  }
  std::vector<BucketedEnum> unique_vec = input;
  prepare_container</*allow_duplicates=*/false>(&unique_vec,
                                                std::less<BucketedEnum>{});
  ASSERT_EQ(unique_vec.size(), 10u);
  for (int bucket = 0; bucket < 10; ++bucket) {
    EXPECT_EQ(static_cast<int>(unique_vec[bucket]), bucket * 4);
  }

  std::vector<BucketedEnum> multi_vec = input;
  prepare_container</*allow_duplicates=*/true>(&multi_vec,
                                               std::less<BucketedEnum>{});
  ASSERT_EQ(multi_vec.size(), 40u);
  for (int bucket = 0; bucket < 10; ++bucket) {
    for (int sub = 0; sub < 4; ++sub) {
      EXPECT_EQ(static_cast<int>(multi_vec[bucket * 4 + sub]),
                bucket * 4 + sub);
    }
  }
}

TEST(FlatInternalTest, PrepareContainerNonAssignablePreservesStability) {
  const value_compare<std::less<int>> vcmp;
  using Rep = std::vector<std::pair<const int, int>>;
  using Init = std::pair<int, int>;

  // Strictly sorted.
  {
    Rep r = {{1, 10}, {2, 20}, {3, 30}};
    prepare_container_non_assignable<Init, false>(&r, vcmp);
    EXPECT_THAT(r, ElementsAre(Pair(1, 10), Pair(2, 20), Pair(3, 30)));
  }
  // Sorted with duplicates at front, middle, and back: keeps FIRST value.
  {
    Rep r = {{1, 10}, {1, 11}, {2, 20}, {2, 21}, {2, 22}, {3, 30}, {3, 31}};
    prepare_container_non_assignable<Init, false>(&r, vcmp);
    EXPECT_THAT(r, ElementsAre(Pair(1, 10), Pair(2, 20), Pair(3, 30)));
  }
  // Sorted with a strictly increasing prefix before the first duplicate.
  {
    Rep r = {{1, 10}, {2, 20}, {3, 30}, {3, 31}, {4, 40}, {4, 41}};
    prepare_container_non_assignable<Init, false>(&r, vcmp);
    EXPECT_THAT(
        r, ElementsAre(Pair(1, 10), Pair(2, 20), Pair(3, 30), Pair(4, 40)));
  }
  // All duplicates.
  {
    Rep r = {{5, 1}, {5, 2}, {5, 3}};
    prepare_container_non_assignable<Init, false>(&r, vcmp);
    EXPECT_THAT(r, ElementsAre(Pair(5, 1)));
  }
  // Unsorted with duplicates: preserves FIRST occurrence.
  {
    Rep r = {{3, 1}, {1, 1}, {2, 1}, {1, 2}, {3, 2}, {2, 2}};
    prepare_container_non_assignable<Init, false>(&r, vcmp);
    EXPECT_THAT(r, ElementsAre(Pair(1, 1), Pair(2, 1), Pair(3, 1)));
  }
  // allow_duplicates = true on sorted input.
  {
    Rep r = {{1, 10}, {1, 11}, {2, 20}};
    prepare_container_non_assignable<Init, true>(&r, vcmp);
    EXPECT_THAT(r, ElementsAre(Pair(1, 10), Pair(1, 11), Pair(2, 20)));
  }
}

TEST(FlatInternalTest, InsertRangeFastPathsAndNarrowingKeys) {
  // Disjoint append and boundary-duplicate append on insert_range.
  {
    std::vector<int> rep = {1, 3, 5};
    std::vector<int> tail_strict = {7, 9, 11};
    insert_range(&rep, tail_strict.begin(), tail_strict.end(), std::less<>{});
    EXPECT_THAT(rep, ElementsAre(1, 3, 5, 7, 9, 11));

    std::vector<int> tail_boundary_dup = {11, 11, 13};
    insert_range(&rep, tail_boundary_dup.begin(), tail_boundary_dup.end(),
                 std::less<>{});
    EXPECT_THAT(rep, ElementsAre(1, 3, 5, 7, 9, 11, 13));

    std::vector<int> tail_overlap = {4, 2, 13, 0};
    insert_range(&rep, tail_overlap.begin(), tail_overlap.end(), std::less<>{});
    EXPECT_THAT(rep, ElementsAre(0, 1, 2, 3, 4, 5, 7, 9, 11, 13));
  }

  // Narrowing keys (double -> int): 1.1 and 1.9 both truncate to 1, so the
  // non-assignable fast path must NOT skip deduplication.
  {
    using Rep = std::vector<std::pair<const int, int>>;
    Rep rep;
    const std::vector<std::pair<double, int>> narrowing = {
        {1.1, 10}, {1.9, 20}, {2.5, 30}};
    insert_range_non_assignable<std::pair<int, int>>(
        &rep, narrowing.begin(), narrowing.end(), value_compare<std::less<>>{});
    EXPECT_THAT(rep, ElementsAre(Pair(1, 10), Pair(2, 30)));
  }

  // Move-only values via std::move_iterator (sorted with duplicates).
  {
    using Rep = std::vector<std::pair<const int, std::unique_ptr<int>>>;
    std::vector<std::pair<int, std::unique_ptr<int>>> src;
    src.emplace_back(1, std::make_unique<int>(10));
    src.emplace_back(1, std::make_unique<int>(11));
    src.emplace_back(2, std::make_unique<int>(20));
    Rep rep;
    insert_range_non_assignable<std::pair<int, std::unique_ptr<int>>>(
        &rep, std::make_move_iterator(src.begin()),
        std::make_move_iterator(src.end()), value_compare<std::less<int>>{});
    ASSERT_EQ(rep.size(), 2);
    EXPECT_EQ(rep[0].first, 1);
    EXPECT_EQ(*rep[0].second, 10);
    EXPECT_EQ(rep[1].first, 2);
    EXPECT_EQ(*rep[1].second, 20);
  }
}

}  // namespace
}  // namespace internal_flat
}  // namespace gtl
