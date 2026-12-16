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

#include "gloop/base/trace_mask.h"

#include <atomic>
#include <type_traits>

#include "gtest/gtest.h"

namespace {

using ::base::TraceMask;

static_assert(std::is_trivially_copyable_v<TraceMask>);
static_assert(std::atomic<TraceMask>::is_always_lock_free);
static_assert(TraceMask().value() == 0);

TEST(TraceMaskTest, IsTracedDependsOnlyOnRpcTracingBit) {
  EXPECT_TRUE(TraceMask(TraceMask::kRPCTracingOn).is_traced());
  EXPECT_FALSE(TraceMask(~TraceMask::kRPCTracingOn).is_traced());
}

TEST(TraceMaskTest, IsTracedOrSpeculativelyTracedDependsOnlyOnItsBits) {
  constexpr TraceMask::value_type kBits[] = {
      TraceMask::kRPCTracingOn,
      TraceMask::kSpeculativeCollectingOn,
  };
  TraceMask::value_type all_bits = 0;
  for (TraceMask::value_type bit : kBits) {
    EXPECT_TRUE(TraceMask(bit).is_traced_or_speculatively_traced()) << bit;
    all_bits |= bit;
  }
  EXPECT_TRUE(TraceMask(all_bits).is_traced_or_speculatively_traced());
  EXPECT_FALSE(TraceMask(~all_bits).is_traced_or_speculatively_traced());
}

TEST(TraceMaskTest, IsLayerLocalSampledDependsOnlyOnLayerLocalSamplingBit) {
  EXPECT_TRUE(
      TraceMask(TraceMask::kLayerLocalSamplingOn).is_layer_local_sampled());
  EXPECT_FALSE(
      TraceMask(~TraceMask::kLayerLocalSamplingOn).is_layer_local_sampled());
}

TEST(TraceMaskTest, HasGwfiEnabledDependsOnlyOnFaultInjectionBit) {
  EXPECT_TRUE(
      TraceMask(TraceMask::kGoogleWideFaultInjection).has_gwfi_enabled());
  EXPECT_FALSE(
      TraceMask(~TraceMask::kGoogleWideFaultInjection).has_gwfi_enabled());
}

}  // namespace
