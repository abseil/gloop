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

#include "gloop/util/random/internal/small_prime_distribution.h"

#include <stddef.h>
#include <stdint.h>

#include <type_traits>

#include "absl/log/log.h"
#include "absl/numeric/int128.h"

namespace util_random {
namespace small_prime_distribution_internal {
namespace {

// Helper template for Miller-Rabin primality test.
// Only supports uint32_t and uint64_t.
template <typename T, size_t N>
bool MillerRabinIsPrime(T n, const T (&bases)[N]) {
  using WideT =
      std::conditional_t<std::is_same_v<T, uint64_t>, absl::uint128, uint64_t>;

  if (n < 2) return false;
  if (n == 2 || n == 3) return true;
  if (n % 2 == 0) return false;

  T d = n - 1;
  int s = 0;
  while (d % 2 == 0) {
    d /= 2;
    s++;
  }

  for (T a : bases) {
    if (a % n == 0) continue;

    // Modular exponentiation using the wider integer type WideT to avoid
    // multiplication overflow.
    uint64_t base = a % n;
    uint64_t exp = d;
    uint64_t x = 1;
    while (exp > 0) {
      if (exp % 2 == 1) {
        x = static_cast<uint64_t>(static_cast<WideT>(x) * base % n);
      }
      base = static_cast<uint64_t>(static_cast<WideT>(base) * base % n);
      exp /= 2;
    }

    if (x == 1 || x == n - 1) continue;

    bool composite = true;
    for (int r = 1; r < s; r++) {
      x = static_cast<uint64_t>(static_cast<WideT>(x) * x % n);
      if (x == n - 1) {
        composite = false;
        break;
      }
    }
    if (composite) return false;
  }
  return true;
}

}  // namespace

bool IsPrime(uint64_t n) {
  if (n >> 32) {
    // 64-bit integers (7 bases).
    static constexpr uint64_t kBases64[] = {
        2, 325, 9375, 28178, 450775, 9780504, 1795265022,
    };
    return MillerRabinIsPrime(n, kBases64);
  }
  // 32-bit integers (3 bases).
  static constexpr uint32_t kBases32[] = {2, 7, 61};
  return MillerRabinIsPrime(static_cast<uint32_t>(n), kBases32);
}

[[noreturn]] void NoPrimesInRangeFatal(uint64_t min_val, uint64_t max_val) {
  LOG(FATAL) << "No primes in the specified range [" << min_val << ", "
             << max_val << "]";
}

}  // namespace small_prime_distribution_internal
}  // namespace util_random
