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

// Tests and benchmarks per-CPU operations when glibc >= 2.35 owns the rseq
// registration. On older glibc, a stand-in registers an area per thread and
// defines __rseq_offset/__rseq_size.

#include <stddef.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <thread>  // NOLINT(build/c++11)
#include <vector>

#include "absl/base/attributes.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "benchmark/benchmark.h"
#include "gloop/base/percpu.h"
#include "gloop/thread/thread_control.h"
#include "gtest/gtest.h"
#include "tcmalloc/internal/linux_syscall_support.h"

#if PERCPU_USE_RSEQ

#if defined(__GLIBC__) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 35))
// glibc >= 2.35 registers rseq for every thread and defines these itself.
#define PERCPU_TEST_LIBC_REGISTERS_RSEQ 1
extern "C" const ptrdiff_t __rseq_offset;
extern "C" const unsigned int __rseq_size;
#else
#define PERCPU_TEST_LIBC_REGISTERS_RSEQ 0
// Like glibc, define the symbols (const for users) through writable aliases.
ptrdiff_t fake_libc_rseq_offset __asm__("__rseq_offset") = 0;
unsigned int fake_libc_rseq_size __asm__("__rseq_size") = 0;
#endif

namespace base {
namespace subtle {
namespace percpu {
namespace {

#if PERCPU_TEST_LIBC_REGISTERS_RSEQ

// glibc >= 2.35 registers each thread before running any of its code.
bool RegisterLibcRseqForThisThread() { return true; }
void EnsureLibcRseqForThisThread() {}
bool LibcRegisteredRseq() { return __rseq_size != 0; }

volatile kernel_rseq* ThisThreadLibcRseqAbi() {
  return reinterpret_cast<volatile kernel_rseq*>(
      static_cast<char*>(__builtin_thread_pointer()) + __rseq_offset);
}

#else  // !PERCPU_TEST_LIBC_REGISTERS_RSEQ

// The area our stand-in glibc registers for each thread.
ABSL_CONST_INIT thread_local volatile kernel_rseq fake_libc_rseq_abi = {
    0, static_cast<unsigned>(kCpuIdUninitialized),   0, 0, 0,
    0, {{kCpuIdUninitialized, kCpuIdUninitialized}},
};
bool fake_libc_registered_rseq = false;

// Registers this thread's area, as glibc does for each thread it starts.
bool RegisterLibcRseqForThisThread() {
  return syscall(__NR_rseq, &fake_libc_rseq_abi, sizeof(fake_libc_rseq_abi), 0,
                 PERCPU_RSEQ_SIGNATURE) == 0;
}

// Registers a thread we didn't start (e.g. a benchmark thread) if needed.
void EnsureLibcRseqForThisThread() {
  if (fake_libc_registered_rseq &&
      static_cast<int>(fake_libc_rseq_abi.cpu_id) < kCpuIdInitialized) {
    RegisterLibcRseqForThisThread();
  }
}

bool LibcRegisteredRseq() { return fake_libc_registered_rseq; }

volatile kernel_rseq* ThisThreadLibcRseqAbi() { return &fake_libc_rseq_abi; }

// Runs before static constructors, like glibc's startup. The area is in static
// TLS, so it is at the same offset from the thread pointer in every thread.
// PERCPU_TEST_NO_LIBC_RSEQ=1 skips it (getenv() isn't ready yet: scan `envp`).
void FakeLibcStartup(int /*argc*/, char** /*argv*/, char** envp) {
  for (char** env = envp; env != nullptr && *env != nullptr; ++env) {
    if (absl::string_view(*env) == "PERCPU_TEST_NO_LIBC_RSEQ=1") return;
  }
  if (!RegisterLibcRseqForThisThread()) return;
  fake_libc_rseq_offset = static_cast<ptrdiff_t>(
      reinterpret_cast<uintptr_t>(&fake_libc_rseq_abi) -
      reinterpret_cast<uintptr_t>(__builtin_thread_pointer()));
  fake_libc_rseq_size = sizeof(kernel_rseq);
  fake_libc_registered_rseq = true;
}

__attribute__((section(".preinit_array"),
               used)) void (*fake_libc_startup)(int, char**,
                                                char**) = FakeLibcStartup;

#endif  // PERCPU_TEST_LIBC_REGISTERS_RSEQ

// Whether percpu should reuse glibc's area: it registered one, rseq isn't
// disabled, and the kernel has the membarrier rseq fence.
bool ExpectLibcRseq() {
  if (!LibcRegisteredRseq() || percpu_internal::disable_rseq()) {
    return false;
  }
  constexpr int kMembarrierCmdQuery = 0;
  constexpr int kMembarrierCmdPrivateExpeditedRseq = 1 << 7;
  const int64_t supported_cmds =
      syscall(SYS_membarrier, kMembarrierCmdQuery, 0, 0);
  return supported_cmds > 0 &&
         (supported_cmds & kMembarrierCmdPrivateExpeditedRseq) != 0;
}

int64_t SumOverCpus(const Handle handle) {
  int64_t sum = 0;
  for (int cpu = 0; cpu < NumCPUs(); ++cpu) {
    sum += GetPointerAtomic(handle, cpu)->load(std::memory_order_relaxed);
  }
  return sum;
}

// Increments `handle`'s word for the current CPU with `cas`, retrying when the
// thread moved to another CPU or another update got there first.
template <typename Cas>
void IncrementWith(const Handle handle, Cas cas) {
  while (true) {
    const int cpu = GetCurrentCpu();
    std::atomic<int64_t>* const word = GetPointerAtomic(handle, cpu);
    const int64_t old_value = word->load(std::memory_order_relaxed);
    if (cas(cpu, word, old_value) == cpu) return;
  }
}

// Shares glibc's area without claiming fast mode, which TCMalloc reads as
// "__rseq_abi is registered".
TEST(PerCpuLibcRseqTest, SharesLibcRseqRegistration) {
  if (!ExpectLibcRseq()) {
    GTEST_SKIP() << "rseq is unavailable or disabled in this environment";
  }

  EXPECT_FALSE(IsFast());
  EXPECT_FALSE(InitThreadCpuId());
  ASSERT_TRUE(percpu_internal::UsingLibcRseq());
  EXPECT_TRUE(percpu_internal::LibcRseqAbi() == ThisThreadLibcRseqAbi());
  EXPECT_TRUE(percpu_internal::UsingUpstreamRseqFenceCpu());
  EXPECT_EQ(RseqCpuId(), kCpuIdUnsupported);
  EXPECT_EQ(GetRseqVcpuMode(), RseqVcpuMode::kNone);

  const int cpu = GetCurrentCpu();
  EXPECT_GE(cpu, 0);
  EXPECT_LT(cpu, NumCPUs());
}

// AtomicFetchAdd() runs as a restartable sequence on glibc's area (no locks or
// signal masks) and updates the word of the CPU it reports.
TEST(PerCpuLibcRseqTest, AtomicFetchAddRunsOnLibcRseqArea) {
  if (!ExpectLibcRseq()) {
    GTEST_SKIP() << "rseq is unavailable or disabled in this environment";
  }

  // Setup
  ASSERT_FALSE(IsFast());
  volatile kernel_rseq* const libc_rseq_abi = ThisThreadLibcRseqAbi();
  const Handle handle = AllocHandle();

  // Execution: the kernel clears rseq_cs on preemption, so retry until it
  // stays set between the operation and the check.
  bool armed_libc_rseq_abi = false;
  int64_t num_adds = 0;
  for (int i = 0; i < 1000 && !armed_libc_rseq_abi; ++i) {
    libc_rseq_abi->rseq_cs = 0;
    const FetchAddResult result = AtomicFetchAdd(handle, 1);
    armed_libc_rseq_abi = libc_rseq_abi->rseq_cs != 0;
    ++num_adds;
    ASSERT_GE(result.cpu, 0);
    ASSERT_LT(result.cpu, NumCPUs());
  }

  // Verification
  EXPECT_TRUE(armed_libc_rseq_abi);
  EXPECT_EQ(SumOverCpus(handle), num_adds);
  FreeHandle(handle);
}

// Sequences are atomic only if the kernel restarts them on preemption,
// migration and fences: more threads than CPUs, plus a fencing thread, must
// neither lose nor duplicate an update.
TEST(PerCpuLibcRseqTest, ConcurrentOperationsAreExact) {
  if (!ExpectLibcRseq()) {
    GTEST_SKIP() << "rseq is unavailable or disabled in this environment";
  }

  // Setup
  ASSERT_FALSE(IsFast());
  constexpr int kNumThreads = 16;
  constexpr int kIterations = 100000;
  const Handle add_handle = AllocHandle();
  const Handle cas_handle = AllocHandle();
  std::atomic<int64_t> check{1};
  std::atomic<bool> done{false};

  // Execution
  std::thread fencer([&] {
    ASSERT_TRUE(RegisterLibcRseqForThisThread());
    for (int cpu = 0; !done.load(std::memory_order_relaxed);
         cpu = (cpu + 1) % NumCPUs()) {
      Fence();
      FenceCpu(cpu);
      absl::SleepFor(absl::Microseconds(50));
    }
  });
  std::vector<std::thread> workers;
  workers.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    workers.emplace_back([&] {
      ASSERT_TRUE(RegisterLibcRseqForThisThread());
      for (int i = 0; i < kIterations; ++i) {
        AtomicFetchAdd(add_handle, 1);
        IncrementWith(
            cas_handle, [](const int cpu, std::atomic<int64_t>* const word,
                           const int64_t old_value) {
              return CompareAndSwap(cpu, word, old_value, old_value + 1);
            });
        IncrementWith(cas_handle,
                      [&](const int cpu, std::atomic<int64_t>* const word,
                          const int64_t old_value) {
                        return CompareAndSwapCheck(cpu, word, old_value,
                                                   old_value + 1, &check, 1);
                      });
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  done.store(true, std::memory_order_relaxed);
  fencer.join();

  // Verification
  EXPECT_EQ(SumOverCpus(add_handle), int64_t{kNumThreads} * kIterations);
  EXPECT_EQ(SumOverCpus(cas_handle), int64_t{2} * kNumThreads * kIterations);
  FreeHandle(add_handle);
  FreeHandle(cas_handle);
}

// RCU readers rely on CompareAndSwapCheck() not committing once *check_ptr
// changed: with a stale check value it returns -1 and writes nothing.
TEST(PerCpuLibcRseqTest, CompareAndSwapCheckHonorsCheck) {
  if (!ExpectLibcRseq()) {
    GTEST_SKIP() << "rseq is unavailable or disabled in this environment";
  }

  ASSERT_FALSE(IsFast());
  const Handle handle = AllocHandle();
  std::atomic<int64_t> check{2};
  int result = 0;
  do {
    const int cpu = GetCurrentCpu();
    result = CompareAndSwapCheck(cpu, GetPointerAtomic(handle, cpu), 0, 1,
                                 &check, 1);
    ASSERT_NE(result, cpu);
  } while (result != -1);  // Retry if the thread moved to another CPU.
  EXPECT_EQ(SumOverCpus(handle), 0);
  FreeHandle(handle);
}

// A thread without a registered glibc area must crash clearly: its sequences
// would never restart, and locks on it alone would race the other threads.
TEST(PerCpuLibcRseqDeathTest, ThreadWithoutLibcRseqAreaDies) {
  if (!ExpectLibcRseq() || PERCPU_TEST_LIBC_REGISTERS_RSEQ) {
    GTEST_SKIP() << "needs our stand-in glibc, which can skip a thread";
  }

  ASSERT_FALSE(IsFast());
  const Handle handle = AllocHandle();
  EXPECT_DEATH(std::thread([&] { AtomicFetchAdd(handle, 1); }).join(),
               "did not register an rseq area for this thread");
  FreeHandle(handle);
}

// Benchmark modes: glibc's area (default), own area with
// PERCPU_TEST_NO_LIBC_RSEQ=1, and slow mode when rseq is disabled.
void BM_AtomicFetchAdd(benchmark::State& state) {
  EnsureLibcRseqForThisThread();
  static const Handle handle = AllocHandle();
  for (auto _ : state) {
    FetchAddResult result = AtomicFetchAdd(handle, 1);
    benchmark::DoNotOptimize(result);
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_AtomicFetchAdd)->ThreadRange(1, 64)->UseRealTime();

void BM_CompareAndSwap(benchmark::State& state) {
  EnsureLibcRseqForThisThread();
  static const Handle handle = AllocHandle();
  for (auto _ : state) {
    IncrementWith(handle, [](const int cpu, std::atomic<int64_t>* const word,
                             const int64_t old_value) {
      return CompareAndSwap(cpu, word, old_value, old_value + 1);
    });
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_CompareAndSwap)->ThreadRange(1, 64)->UseRealTime();

void BM_CompareAndSwapCheck(benchmark::State& state) {
  EnsureLibcRseqForThisThread();
  static const Handle handle = AllocHandle();
  static std::atomic<int64_t> check{1};
  for (auto _ : state) {
    IncrementWith(handle, [](const int cpu, std::atomic<int64_t>* const word,
                             const int64_t old_value) {
      return CompareAndSwapCheck(cpu, word, old_value, old_value + 1, &check,
                                 1);
    });
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_CompareAndSwapCheck)->ThreadRange(1, 64)->UseRealTime();

void BM_Fence(benchmark::State& state) {
  EnsureLibcRseqForThisThread();
  for (auto _ : state) {
    Fence();
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Fence);

}  // namespace
}  // namespace percpu
}  // namespace subtle
}  // namespace base

#else  // !PERCPU_USE_RSEQ

TEST(PerCpuLibcRseqTest, Unsupported) {
  GTEST_SKIP() << "rseq is not supported on this platform";
}

#endif  // PERCPU_USE_RSEQ

int main(int argc, char** argv) {
  thread::DeprecatedThreadControl::AvoidBackgroundThreads();
  testing::InitGoogleTest(&argc, argv);
  // --benchmark_filter runs the benchmarks instead of the tests.
  if (!benchmark::GetBenchmarkFilter().empty()) {
    benchmark::RunSpecifiedBenchmarks();
    return 0;
  }
  return RUN_ALL_TESTS();
}
