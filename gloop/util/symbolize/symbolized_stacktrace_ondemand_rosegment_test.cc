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

// Verifies on-demand stack-trace symbolization matches SymbolMap::GetCached()
// when linked with -Wl,--rosegment (non-zero-offset r-xp mappings whose ELF
// header sits in a separate r--p segment at file offset 0).

#include <array>
#include <cstddef>
#include <string>

#include "absl/cleanup/cleanup.h"
#include "absl/debugging/stacktrace.h"
#include "gloop/util/symbolize/symbolize.h"
#include "gloop/util/symbolize/symbolized_stacktrace.h"
#include "gtest/gtest.h"

namespace {

TEST(SymbolizedStackTraceOnDemandRosegmentTest, MatchesGlobalSymbolMap) {
#if defined(__ELF__)
  const size_t prev_min_mappings =
      util::internal::SetOnDemandMinMappingsForTesting(0);
  const absl::Cleanup restore_min_mappings = [prev_min_mappings] {
    util::internal::SetOnDemandMinMappingsForTesting(prev_min_mappings);
  };

  ASSERT_FALSE(util::SymbolMap::IsCacheInitialized());

  std::array<void*, 64> raw_stack{};
  const int depth =
      absl::GetStackTrace(raw_stack.data(), raw_stack.size(), /*skip_count=*/0);
  ASSERT_GT(depth, 0);

  const std::string on_demand_demangled = util::SymbolizeStackTraceAsString(
      raw_stack.data(), depth, /*demangle=*/true);
  const std::string on_demand_mangled = util::SymbolizeStackTraceAsString(
      raw_stack.data(), depth, /*demangle=*/false);
  EXPECT_FALSE(util::SymbolMap::IsCacheInitialized());

  (void)util::SymbolMap::GetCached();
  ASSERT_TRUE(util::SymbolMap::IsCacheInitialized());

  EXPECT_EQ(on_demand_demangled,
            util::SymbolizeStackTraceAsString(raw_stack.data(), depth,
                                              /*demangle=*/true));
  EXPECT_EQ(on_demand_mangled,
            util::SymbolizeStackTraceAsString(raw_stack.data(), depth,
                                              /*demangle=*/false));
#else
  GTEST_SKIP() << "On-demand ELF symbolization requires ELF.";
#endif
}

}  // namespace
