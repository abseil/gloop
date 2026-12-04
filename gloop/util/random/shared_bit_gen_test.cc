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

#include "gloop/util/random/shared_bit_gen.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "benchmark/benchmark.h"
#include "gloop/thread/thread.h"
#include "gloop/thread/thread_options.h"
#include "gtest/gtest.h"

namespace util_random {
namespace {

using SharedInsecureBitGen = SharedBitGenT<absl::InsecureBitGen>;

TEST(SharedBitGenTest, CompatibleWithDistributionUtils) {
  SharedBitGen bitgen;

  absl::Uniform(bitgen, 0, 100);
  absl::Uniform(bitgen, 0.5, 0.7);
  absl::Poisson<uint32_t>(bitgen);
  absl::Exponential<float>(bitgen);
}

TEST(SharedBitGenTest, CompatibleWithStdDistributions) {
  SharedBitGen bitgen;

  // Cast to void to suppress [[nodiscard]] warnings
  static_cast<void>(std::uniform_int_distribution<uint32_t>(0, 100)(bitgen));
  static_cast<void>(std::uniform_real_distribution<float>()(bitgen));
  static_cast<void>(std::bernoulli_distribution(0.2)(bitgen));
}

TEST(SharedBitGenTest, InsecureBitGen) {
  SharedInsecureBitGen bitgen;

  absl::Uniform(bitgen, 0, 100);
  absl::Uniform(bitgen, 0.5, 0.7);
  absl::Poisson<uint32_t>(bitgen);
  absl::Exponential<float>(bitgen);
}

TEST(SharedBitGenTest, ConcurrentGeneration) {
  constexpr int kNumThreads = 8;
  constexpr int kIterations = 1000;
  thread::Options options;
  options.set_joinable(true);
  std::vector<std::unique_ptr<::ClosureThread>> threads;
  threads.reserve(kNumThreads);
  std::atomic<uint64_t> checksum{0};
  for (int t = 0; t < kNumThreads; ++t) {
    threads.push_back(std::make_unique<::ClosureThread>(
        options, "shared_bit_gen_worker", [&checksum] {
          SharedBitGen bitgen;
          SharedInsecureBitGen insecure_bitgen;
          uint64_t local = 0;
          for (int i = 0; i < kIterations; ++i) {
            local ^= bitgen();
            local ^= insecure_bitgen();
          }
          checksum.fetch_xor(local, std::memory_order_relaxed);
        }));
    threads.back()->Start();
  }
  for (std::unique_ptr<::ClosureThread>& thread : threads) {
    thread->Join();
  }
  EXPECT_NE(checksum.load(std::memory_order_relaxed), 0u);
}

template <typename Engine, typename Dist, typename... Args>
void BM_Distribution(benchmark::State& state, Args&&... args) {
  using value_type = typename Dist::result_type;
  Engine rng;
  Dist dis{std::forward<Args>(args)...};
  // Compare the following loop performance:
  for (auto _ : state) {
    auto x = dis(rng);
    benchmark::DoNotOptimize(x);
  }
  state.SetBytesProcessed(sizeof(value_type) * state.iterations());
}

template <typename Engine, typename... Args>
void BM_ConstructGenerate(benchmark::State& state, Args&&... args) {
  // Compare the following loop performance:
  for (auto _ : state) {
    Engine rng;
    benchmark::DoNotOptimize(rng());
  }
}

// ************ Benchmarks for distributions using SharedBitGen ************
BENCHMARK_TEMPLATE(BM_Distribution, SharedBitGen,
                   absl::uniform_real_distribution<double>)
    ->ThreadRange(1, 32);
BENCHMARK_TEMPLATE(BM_Distribution, SharedBitGen,
                   absl::uniform_real_distribution<float>)
    ->ThreadRange(1, 32);
BENCHMARK_TEMPLATE(BM_Distribution, SharedBitGen,
                   absl::uniform_int_distribution<uint64_t>)
    ->ThreadRange(1, 32);

// absl::BitGen is not thread-safe, so we don't use ThreadRange here.
BENCHMARK_TEMPLATE(BM_Distribution, absl::BitGen,
                   absl::uniform_real_distribution<double>);
BENCHMARK_TEMPLATE(BM_Distribution, absl::BitGen,
                   absl::uniform_real_distribution<float>);
BENCHMARK_TEMPLATE(BM_Distribution, absl::BitGen,
                   absl::uniform_int_distribution<uint64_t>);

BENCHMARK_TEMPLATE(BM_Distribution, SharedInsecureBitGen,
                   absl::uniform_real_distribution<double>)
    ->ThreadRange(1, 32);
BENCHMARK_TEMPLATE(BM_Distribution, SharedInsecureBitGen,
                   absl::uniform_real_distribution<float>)
    ->ThreadRange(1, 32);
BENCHMARK_TEMPLATE(BM_Distribution, SharedInsecureBitGen,
                   absl::uniform_int_distribution<uint64_t>)
    ->ThreadRange(1, 32);

// absl::InsecureBitGen is not thread-safe, so we don't use ThreadRange here.
BENCHMARK_TEMPLATE(BM_Distribution, absl::InsecureBitGen,
                   absl::uniform_real_distribution<double>);
BENCHMARK_TEMPLATE(BM_Distribution, absl::InsecureBitGen,
                   absl::uniform_real_distribution<float>);
BENCHMARK_TEMPLATE(BM_Distribution, absl::InsecureBitGen,
                   absl::uniform_int_distribution<uint64_t>);

// ************ Benchmarks for the constructors of bitgens ************
BENCHMARK_TEMPLATE(BM_ConstructGenerate, SharedBitGen)->ThreadRange(1, 32);
BENCHMARK_TEMPLATE(BM_ConstructGenerate, absl::BitGen)->ThreadRange(1, 32);
BENCHMARK_TEMPLATE(BM_ConstructGenerate, SharedInsecureBitGen)
    ->ThreadRange(1, 32);
BENCHMARK_TEMPLATE(BM_ConstructGenerate, absl::InsecureBitGen)
    ->ThreadRange(1, 32);

}  // namespace
}  // namespace util_random
