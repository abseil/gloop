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

// Verifies stack-trace symbolization loads only needed mappings without
// eagerly initializing the process-wide SymbolMap::GetCached().

#include <setjmp.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/no_destructor.h"
#include "absl/cleanup/cleanup.h"
#include "absl/debugging/stacktrace.h"
#include "absl/strings/match.h"
#include "absl/synchronization/barrier.h"
#include "gloop/thread/thread.h"
#include "gloop/thread/thread_options.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#if defined(__ELF__)
#include "gloop/util/symbolize/elf_reader.h"
#endif
#include "gloop/util/symbolize/symbolize.h"
#include "gloop/util/symbolize/symbolized_stacktrace.h"

namespace {

using ::testing::AllOf;
using ::testing::HasSubstr;

absl::NoDestructor<std::string> g_noreturn_trace;
jmp_buf g_noreturn_jmp_buf;

[[noreturn]] void OnDemandNoReturnFunc() {
  *g_noreturn_trace = util::GetSymbolizedStackTraceAsString(64);
  longjmp(g_noreturn_jmp_buf, 1);
}

ABSL_ATTRIBUTE_NOINLINE void OnDemandCallNoReturnFunc() {
  OnDemandNoReturnFunc();
}

ABSL_ATTRIBUTE_NOINLINE
ABSL_ATTRIBUTE_NO_TAIL_CALL std::string OnDemandConcurrentWorkerFrame() {
  std::string trace = util::CurrentStackTrace(/*with_url=*/false);
  return trace;
}

TEST(SymbolizedStackTraceOnDemandTest,
     ResolvesWithoutInitializingGlobalCacheAndMatchesSymbolMap) {
#if defined(__ELF__)
  if (!util::ElfReader::IsNonStrippedELFBinary("/proc/self/exe")) {
    GTEST_SKIP() << "Cannot verify symbol names on stripped binary.";
  }

  // Force on-demand loading even in statically linked build configurations.
  const size_t prev_min_mappings =
      util::internal::SetOnDemandMinMappingsForTesting(0);
  const absl::Cleanup restore_min_mappings = [prev_min_mappings] {
    util::internal::SetOnDemandMinMappingsForTesting(prev_min_mappings);
  };

  ASSERT_FALSE(util::SymbolMap::IsCacheInitialized());

  EXPECT_THAT(util::GetSymbolizedStackTraceAsString(100),
              AllOf(HasSubstr("ResolvesWithoutInitializingGlobalCache"),
                    HasSubstr("testing::")));

  EXPECT_THAT(util::GetSymbolizedStackTraceAsString(100, /*skip_count=*/0,
                                                    /*demangle=*/false),
              HasSubstr("_ZN7testing"));

  if (setjmp(g_noreturn_jmp_buf) == 0) {
    OnDemandCallNoReturnFunc();
  } else {
    EXPECT_THAT(*g_noreturn_trace, HasSubstr("OnDemandCallNoReturnFunc"));
    g_noreturn_trace->clear();
  }

  // Verify unmapped addresses (nullptr) and non-r-xp VMA addresses (stack)
  // resolve to (unknown) and are negative-cached without rescanning
  // /proc/self/maps on subsequent calls.
  int stack_var1 = 0;
  int stack_var2 = 0;
  const auto unmapped_pcs = std::to_array<void*>({nullptr, &stack_var1});
  EXPECT_THAT(util::SymbolizeStackTraceAsString(unmapped_pcs.data(),
                                                unmapped_pcs.size()),
              HasSubstr("(unknown)"));
  const size_t loads_after_negative_miss =
      util::internal::OnDemandLoadCountForTesting();
  const auto cached_negative_pcs = std::to_array<void*>({nullptr, &stack_var2});
  for (int i = 0; i < 5; ++i) {
    EXPECT_THAT(util::SymbolizeStackTraceAsString(cached_negative_pcs.data(),
                                                  cached_negative_pcs.size()),
                HasSubstr("(unknown)"));
  }
  EXPECT_EQ(util::internal::OnDemandLoadCountForTesting(),
            loads_after_negative_miss);

  // Exercise concurrent warm reader-lock lookups before global initialization.
  constexpr int kNumThreads = 8;
  constexpr int kIterations = 10;
  std::atomic<int> success_count{0};
  absl::Barrier warm_barrier(kNumThreads);
  thread::Options options;
  options.set_joinable(true);
  std::vector<std::unique_ptr<ClosureThread>> threads;
  threads.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back(std::make_unique<ClosureThread>(
        options, "OnDemandWorker", [&success_count, &warm_barrier] {
          warm_barrier.Block();
          for (int i = 0; i < kIterations; ++i) {
            if (absl::StrContains(OnDemandConcurrentWorkerFrame(),
                                  "OnDemandConcurrentWorkerFrame")) {
              success_count.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }));
    threads.back()->Start();
  }
  for (std::unique_ptr<ClosureThread>& t : threads) {
    t->Join();
  }
  EXPECT_EQ(success_count.load(std::memory_order_relaxed),
            kNumThreads * kIterations);

  // Capture a stack before initializing SymbolMap::GetCached() to assert exact
  // parity while confirming the global cache stayed uninitialized.
  std::array<void*, 64> raw_stack{};
  const int depth =
      absl::GetStackTrace(raw_stack.data(), raw_stack.size(), /*skip_count=*/0);
  ASSERT_GT(depth, 0);

  const std::string on_demand_demangled = util::SymbolizeStackTraceAsString(
      raw_stack.data(), depth, /*demangle=*/true);
  const std::string on_demand_mangled = util::SymbolizeStackTraceAsString(
      raw_stack.data(), depth, /*demangle=*/false);
  EXPECT_FALSE(util::SymbolMap::IsCacheInitialized());

  // Exercise concurrent on-demand symbolization (both warm hits and cold
  // unmapped probes) racing with SymbolMap::GetCached() / OnceInit() teardown.
  absl::Barrier handoff_barrier(kNumThreads + 1);
  std::atomic<bool> init_done{false};
  std::atomic<int> handoff_failures{0};
  std::vector<std::unique_ptr<ClosureThread>> handoff_threads;
  handoff_threads.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    handoff_threads.emplace_back(std::make_unique<ClosureThread>(
        options, "OnDemandHandoff",
        [t, &handoff_barrier, &init_done, &handoff_failures, &raw_stack, depth,
         &on_demand_demangled] {
          handoff_barrier.Block();
          for (int i = 0;
               i < kIterations || !init_done.load(std::memory_order_acquire);
               ++i) {
            if (!absl::StrContains(OnDemandConcurrentWorkerFrame(),
                                   "OnDemandConcurrentWorkerFrame")) {
              handoff_failures.fetch_add(1, std::memory_order_relaxed);
            }
            if (util::SymbolizeStackTraceAsString(raw_stack.data(), depth,
                                                  /*demangle=*/true) !=
                on_demand_demangled) {
              handoff_failures.fetch_add(1, std::memory_order_relaxed);
            }
            if (t % 2 == 0) {
              // Exercise the cold-miss path concurrently with OnceInit().
              void* const probe_pc = reinterpret_cast<void*>(
                  static_cast<uintptr_t>(0x1000 + (t * 64 + (i % 64)) * 16));
              if (!absl::StrContains(
                      util::SymbolizeStackTraceAsString(&probe_pc, 1),
                      "(unknown)")) {
                handoff_failures.fetch_add(1, std::memory_order_relaxed);
              }
            }
          }
        }));
    handoff_threads.back()->Start();
  }
  handoff_barrier.Block();
  (void)util::SymbolMap::GetCached();
  init_done.store(true, std::memory_order_release);
  for (std::unique_ptr<ClosureThread>& t : handoff_threads) {
    t->Join();
  }
  ASSERT_TRUE(util::SymbolMap::IsCacheInitialized());
  EXPECT_EQ(handoff_failures.load(std::memory_order_relaxed), 0);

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
