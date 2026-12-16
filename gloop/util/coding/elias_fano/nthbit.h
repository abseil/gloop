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

#ifndef THIRD_PARTY_GLOOP_UTIL_CODING_ELIAS_FANO_NTHBIT_H_
#define THIRD_PARTY_GLOOP_UTIL_CODING_ELIAS_FANO_NTHBIT_H_

#include <cstdint>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/numeric/bits.h"

// Exclude Android: Armv9 LITTLE cores with HWCAP2_SVEBITPERM microcode 64-bit
// `bdep z.d` non-pipelined (unfilterable at static init on big.LITTLE).
// Require `__ARM_NEON` so `-mgeneral-regs-only` / `-march=armv8-a+nofp` builds
// stay green (the inline asm uses `"w"` FP/SIMD register constraints).
#if defined(__aarch64__) && defined(__linux__) && !defined(__ANDROID__) && \
    defined(__ARM_NEON)
#define ELIAS_FANO_INTERNAL_HAVE_ARM_SVE2_BDEP 1
#endif

namespace elias_fano {

namespace nthbit_internal {

// Portable fallback. Prefer Nthbit(); this is declared here only so that the
// inline fast path below can fall back to it.
uint64_t NthbitSlow(uint64_t x, uint64_t n);

#if defined(__x86_64__) || defined(ELIAS_FANO_INTERNAL_HAVE_ARM_SVE2_BDEP)
// Whether this CPU has a fast hardware bit-deposit instruction (BMI2 `pdep` on
// x86-64, SVE2-BitPerm / FEAT_SVE_BitPerm `bdep` on AArch64). Decided once,
// during static initialization.
//
// Reading this before its initializer has run yields false, which selects
// NthbitSlow (and makes TryDepositNthbit() return 0, so callers take the
// popcount + Nthbit() loop): correct, merely slower. Nthbit() and
// TryDepositNthbit() are therefore safe to call from another translation
// unit's static initializer regardless of ordering.
extern const bool kUseFastPath;
#endif

#if defined(ELIAS_FANO_INTERNAL_HAVE_ARM_SVE2_BDEP)
// Scatters contiguous low bits of `src` into set-bit positions of `mask` using
// SVE2-BitPerm `bdep z.d`. Uses `__builtin_elementwise_pdep` when available and
// compiled with SVE2-BitPerm; otherwise emits inline assembly toggling
// `.arch_extension` symmetrically so baseline Armv8-A builds remain portable
// across CPUs lacking SVE2-BitPerm without leaking SVE extensions under `-S`.
// Bits of `src` at index >= popcount(`mask`) are dropped (returning 0 when no
// set bit of `src` fits).
// REQUIRES: kUseFastPath is true and PSTATE.SM == 0 (non-streaming mode).
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t ArmSve2Bdep64(uint64_t src,
                                                           uint64_t mask) {
#if defined(__ARM_FEATURE_SVE2_BITPERM) && \
    ABSL_HAVE_BUILTIN(__builtin_elementwise_pdep)
  return __builtin_elementwise_pdep(src, mask);
#else
  uint64_t out;
  asm(
#if !defined(__ARM_FEATURE_SVE)
      ".arch_extension sve\n\t"
#endif
#if !defined(__ARM_FEATURE_SVE2_BITPERM)
      ".arch_extension sve-bitperm\n\t"
#endif
      "bdep %z[out].d, %z[src].d, %z[m].d"
#if !defined(__ARM_FEATURE_SVE2_BITPERM)
      "\n\t.arch_extension nosve-bitperm"
#endif
#if !defined(__ARM_FEATURE_SVE)
      "\n\t.arch_extension nosve"
#endif
      : [out] "=w"(out)
      : [src] "w"(src), [m] "w"(mask));
  return out;
#endif
}
#endif

// Speculatively computes `uint64_t{1} << Nthbit(x, n)` on AArch64 CPUs with
// SVE2-BitPerm without a prior `popcount(x)` check. Returns 0 when unavailable,
// `n >= 64`, or `popcount(x) <= n`.
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t TryDepositNthbit(
    [[maybe_unused]] uint64_t x, [[maybe_unused]] uint64_t n) {
#if defined(ELIAS_FANO_INTERNAL_HAVE_ARM_SVE2_BDEP)
  if (ABSL_PREDICT_TRUE(kUseFastPath && n < 64)) {
    return ArmSve2Bdep64(uint64_t{1} << n, x);
  }
#endif
  return 0;
}

}  // namespace nthbit_internal

// Nthbit(x, n)
//
// Returns the index of the n'th 1 in x. UB if x does not contain n+1 1 bits.
//
// Defined inline because the body is a handful of instructions: an
// out-of-line call costs more than the work it performs.
inline uint64_t Nthbit(uint64_t x, uint64_t n) {
#if defined(__x86_64__) || defined(ELIAS_FANO_INTERNAL_HAVE_ARM_SVE2_BDEP)
  if (ABSL_PREDICT_TRUE(nthbit_internal::kUseFastPath)) {
    DCHECK_LT(n, 64);
    DCHECK_GT(absl::popcount(x), n);

    uint64_t p;
#if defined(__x86_64__)
    // shlx and pdep are emitted as a single asm block so that the shift count
    // does not have to be routed through %cl, as a plain `uint64_t{1} << n`
    // would require.
    asm("shlx %[n], %[one], %[p]\n\tpdep %[x], %[p], %[p]"
        : [p] "=&r"(p)
        : [one] "r"(uint64_t{1}), [n] "r"(n), [x] "r"(x));
#else
    p = nthbit_internal::ArmSve2Bdep64(uint64_t{1} << n, x);
#endif

    // x is required to hold at least n+1 set bits, so the deposited bit exists.
    ABSL_ASSUME(p != 0);
    return absl::countr_zero(p);
  }
#endif
  return nthbit_internal::NthbitSlow(x, n);
}

}  // namespace elias_fano

#endif  // THIRD_PARTY_GLOOP_UTIL_CODING_ELIAS_FANO_NTHBIT_H_
