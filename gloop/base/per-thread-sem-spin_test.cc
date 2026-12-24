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

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>  // NOLINT(build/c++11)
#include <vector>

#include "absl/flags/commandlineflag.h"
#include "absl/flags/reflection.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "gtest/gtest.h"

namespace {

class ScopedSpinFlag {
 public:
  ScopedSpinFlag(bool enable, int64_t max_spin_ns)
      : enable_flag_(
            absl::FindCommandLineFlag("gloop_switchto_waiter_adaptive_spin")),
        max_ns_flag_(
            absl::FindCommandLineFlag("gloop_switchto_waiter_max_spin_ns")) {
    if (enable_flag_ != nullptr) {
      prev_enable_ = enable_flag_->CurrentValue();
      std::string err;
      EXPECT_TRUE(enable_flag_->ParseFrom(enable ? "true" : "false", &err))
          << err;
    }
    if (max_ns_flag_ != nullptr) {
      prev_max_ns_ = max_ns_flag_->CurrentValue();
      std::string err;
      EXPECT_TRUE(max_ns_flag_->ParseFrom(absl::StrCat(max_spin_ns), &err))
          << err;
    }
  }
  ~ScopedSpinFlag() {
    if (enable_flag_ != nullptr) {
      std::string err;
      EXPECT_TRUE(enable_flag_->ParseFrom(prev_enable_, &err)) << err;
    }
    if (max_ns_flag_ != nullptr) {
      std::string err;
      EXPECT_TRUE(max_ns_flag_->ParseFrom(prev_max_ns_, &err)) << err;
    }
  }

 private:
  absl::CommandLineFlag* enable_flag_;
  absl::CommandLineFlag* max_ns_flag_;
  std::string prev_enable_;
  std::string prev_max_ns_;
};

TEST(PerThreadSemSpinTest, FastWakeupAndHandoff) {
  ScopedSpinFlag guard(/*enable=*/true, /*max_spin_ns=*/2000);
  absl::Mutex mu;
  absl::CondVar cv;
  int seq = 0;
  constexpr int kIters = 1000;
  std::atomic<bool> waiting{false};

  std::thread waker([&] {
    for (int i = 1; i <= kIters; ++i) {
      while (!waiting.load(std::memory_order_acquire)) {
      }
      waiting.store(false, std::memory_order_relaxed);
      mu.lock();
      seq = i;
      cv.Signal();
      mu.unlock();
    }
  });

  for (int i = 1; i <= kIters; ++i) {
    mu.lock();
    waiting.store(true, std::memory_order_release);
    while (seq < i) cv.Wait(&mu);
    mu.unlock();
  }
  waker.join();
  EXPECT_EQ(seq, kIters);
}

TEST(PerThreadSemSpinTest, ShortAndLongTimeoutsAccurate) {
  ScopedSpinFlag guard(/*enable=*/true, /*max_spin_ns=*/2000);
  absl::Mutex mu;
  absl::CondVar cv;
  mu.lock();
  // Sub-microsecond timeout must return promptly without blocking indefinitely.
  EXPECT_TRUE(cv.WaitWithTimeout(&mu, absl::Nanoseconds(500)));
  // Millisecond timeout returns true on expiration.
  const absl::Time start = absl::Now();
  EXPECT_TRUE(cv.WaitWithTimeout(&mu, absl::Milliseconds(10)));
  EXPECT_GE(absl::Now() - start, absl::Milliseconds(5));
  mu.unlock();
}

TEST(PerThreadSemSpinTest, ContendedMutexStressWithAdaptiveSpin) {
  ScopedSpinFlag guard(/*enable=*/true, /*max_spin_ns=*/2000);
  constexpr int kThreads = 8;
  constexpr int kIters = 2000;
  absl::Mutex mu;
  int counter = 0;
  absl::Notification start;

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&] {
      start.WaitForNotification();
      for (int i = 0; i < kIters; ++i) {
        mu.lock();
        ++counter;
        mu.unlock();
      }
    });
  }
  start.Notify();
  for (auto& t : threads) t.join();
  EXPECT_EQ(counter, kThreads * kIters);
}

}  // namespace
