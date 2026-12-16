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

#include "gloop/util/coding/elias_fano/nthbit.h"

#include <cstdint>
#include <vector>

#include "absl/numeric/bits.h"
#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "benchmark/benchmark.h"
#include "gtest/gtest.h"

namespace elias_fano {
namespace {

TEST(Nthbit, Simple) {
  for (int i = 0; i != 64; ++i) {
    EXPECT_EQ(i, Nthbit(uint64_t{1} << i, 0)) << i;
  }
  for (int i = 0; i != 32; ++i) {
    EXPECT_EQ(i + 32, Nthbit(0xFFFFFFFF00000000, i)) << i;
  }
  for (int i = 0; i != 32; ++i) {
    EXPECT_EQ(i * 2, Nthbit(0x5555555555555555, i)) << i;
  }
  for (int i = 0; i != 32; ++i) {
    EXPECT_EQ(i * 2 + 1, Nthbit(0xAAAAAAAAAAAAAAAA, i)) << i;
  }
}

// Nthbit() dispatches to a hardware bit-deposit path (BMI2 pdep on x86-64,
// SVE2-BitPerm bdep on AArch64) when available, so on those machines the case
// above never reaches NthbitSlow. Exercise the fallback directly so it is
// covered everywhere rather than only on cores without fast hardware deposit.
TEST(NthbitSlow, Simple) {
  for (int i = 0; i != 64; ++i) {
    EXPECT_EQ(i, nthbit_internal::NthbitSlow(uint64_t{1} << i, 0)) << i;
  }
  for (int i = 0; i != 32; ++i) {
    EXPECT_EQ(i + 32, nthbit_internal::NthbitSlow(0xFFFFFFFF00000000, i)) << i;
  }
  for (int i = 0; i != 32; ++i) {
    EXPECT_EQ(i * 2, nthbit_internal::NthbitSlow(0x5555555555555555, i)) << i;
  }
  for (int i = 0; i != 32; ++i) {
    EXPECT_EQ(i * 2 + 1, nthbit_internal::NthbitSlow(0xAAAAAAAAAAAAAAAA, i))
        << i;
  }
}

uint64_t ReferenceNthbit(uint64_t x, uint64_t n) {
  for (; n > 0; --n) x &= x - 1;
  return absl::countr_zero(x);
}

// Pins the implementations against an independent oracle across the input
// space, so that a change to any path cannot silently break agreement.
TEST(Nthbit, MatchesReferenceAndTryDeposit) {
#if defined(ELIAS_FANO_INTERNAL_HAVE_ARM_SVE2_BDEP)
  const bool expect_try_deposit = nthbit_internal::kUseFastPath;
#else
  constexpr bool expect_try_deposit = false;
#endif
  auto check = [&](uint64_t x, int n) {
    const uint64_t expected = ReferenceNthbit(x, n);
    EXPECT_EQ(nthbit_internal::NthbitSlow(x, n), expected)
        << "x=" << x << " n=" << n;
    EXPECT_EQ(Nthbit(x, n), expected) << "x=" << x << " n=" << n;
    EXPECT_EQ(nthbit_internal::TryDepositNthbit(x, n),
              expect_try_deposit ? (uint64_t{1} << expected) : 0u)
        << "x=" << x << " n=" << n;
  };
  // Deterministic sparse/dense masks covering every 32/16/8-bit split boundary
  // (including c == 0 in the low 32 bits) and max intra-byte nibble shift (28).
  constexpr uint64_t kBoundaryMasks[] = {
      ~uint64_t{0},        ~uint64_t{1},        uint64_t{1} << 63,
      0x0101010101010101u, 0x8080808080808080u, 0x8000000000000001u,
      0x0000000180000000u,
  };
  for (uint64_t x : kBoundaryMasks) {
    const int cnt = absl::popcount(x);
    for (int n = 0; n < cnt; ++n) check(x, n);
    EXPECT_EQ(nthbit_internal::TryDepositNthbit(x, cnt), 0u)
        << "x=" << x << " cnt=" << cnt;
  }
  absl::InsecureBitGen rng;
  for (int trial = 0; trial != 20000; ++trial) {
    const uint64_t x = absl::Uniform<uint64_t>(rng);
    if (x == 0) continue;
    const int cnt = absl::popcount(x);
    const int n = absl::Uniform(rng, 0, cnt);
    check(x, n);
    EXPECT_EQ(nthbit_internal::TryDepositNthbit(x, cnt), 0u)
        << "x=" << x << " cnt=" << cnt;
  }
  // Extra boundary cases for TryDepositNthbit: empty mask, 0 < popcount < n,
  // and n >= 64 (including 1 << 32 to catch 32-bit truncation of n).
  EXPECT_EQ(nthbit_internal::TryDepositNthbit(0, 0), 0u);
  EXPECT_EQ(nthbit_internal::TryDepositNthbit(0, 63), 0u);
  EXPECT_EQ(nthbit_internal::TryDepositNthbit(1, 63), 0u);
  EXPECT_EQ(nthbit_internal::TryDepositNthbit(~uint64_t{0}, uint64_t{1} << 32),
            0u);
  EXPECT_EQ(nthbit_internal::TryDepositNthbit(~uint64_t{0}, ~uint64_t{0}), 0u);
}

void BM_Nthbit(benchmark::State& state) {
  const int size = 1 << 20;
  std::vector<uint64_t> xx(size);
  std::vector<int> nn(size);
  absl::InsecureBitGen rng;
  for (int i = 0; i < size; ++i) {
    xx[i] = absl::Uniform<uint64_t>(rng);
    nn[i] = absl::Uniform(rng, 0, absl::popcount(xx[i]));
  }

  while (state.KeepRunningBatch(size)) {
    for (int i = 0; i < size; ++i) {
      benchmark::DoNotOptimize(Nthbit(xx[i], nn[i]));
    }
  }
}
BENCHMARK(BM_Nthbit);

}  // namespace
}  // namespace elias_fano
