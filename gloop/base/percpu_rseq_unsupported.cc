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

//
// Provides skeleton RSEQ functions which raise a hard error in the case of
// being erroneously called on an unsupported platform.

#include <stdint.h>

#include <atomic>
#include <type_traits>

#include "absl/base/attributes.h"
#include "absl/base/call_once.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/internal/sysinfo.h"
#include "absl/base/optimization.h"
#include "gloop/base/percpu.h"
#include "gloop/base/percpu_types.h"
#include "gloop/base/scoped_sigmask.h"
#include "gloop/util/atomic_danger/atomic_danger.h"
#include "tcmalloc/internal/linux_syscall_support.h"

namespace base {
namespace subtle {
namespace percpu {

namespace {

// Storage for the slow-mode lock, properly aligned.
std::aligned_storage<sizeof(PerCpuSpinLock), alignof(PerCpuSpinLock)>::type
    cas_lock_storage_;

// Pointers to the slow-mode lock. Must not be used until constructed.
PerCpuSpinLock* cas_lock_ =
    reinterpret_cast<PerCpuSpinLock*>(&cas_lock_storage_);

}  // namespace

// ----------------------------------------------------------------------------
// Initialization
// ----------------------------------------------------------------------------

static void EnsureSlowModeInitialized() {
  ABSL_CONST_INIT static std::atomic<bool> initialized(false);
  if (ABSL_PREDICT_TRUE(initialized.load(std::memory_order_acquire))) {
    return;
  }

  ScopedSigmask mask;
  ABSL_CONST_INIT static absl::once_flag once;
  absl::base_internal::LowLevelCallOnce(&once, [] {
    new (&cas_lock_storage_) PerCpuSpinLock;
    initialized.store(true, std::memory_order_release);
  });
}

// ----------------------------------------------------------------------------
// Implementation of unaccelerated (no RSEQ) per-cpu operations
// ----------------------------------------------------------------------------

// Lock-based slow paths, out of line so the rseq paths below need no frame.
ABSL_ATTRIBUTE_NOINLINE static FetchAddResult AtomicFetchAddLocked(
    Handle percpu_data, int64_t delta) {
  ScopedSigmask mask;
  EnsureSlowModeInitialized();
  FetchAddResult r;
  r.cpu = cas_lock_->Lock();
  r.previous =
      GetPointerAtomic(percpu_data, r.cpu)->load(std::memory_order_relaxed);
  GetPointerAtomic(percpu_data, r.cpu)
      ->store(r.previous + delta, std::memory_order_relaxed);
  cas_lock_->Unlock(r.cpu);

  return r;
}

ABSL_ATTRIBUTE_NOINLINE static int CompareAndSwapCheckLocked(
    int target_cpu, std::atomic<int64_t>* p, int64_t old_val, int64_t new_val,
    std::atomic<int64_t>* check_ptr, int64_t check_val) {
  ScopedSigmask mask;
  EnsureSlowModeInitialized();
  int ret, cpu;

  cpu = cas_lock_->Lock();
  if (cpu != target_cpu) {
    ret = cpu;
  } else if (check_ptr != nullptr &&
             check_ptr->load(std::memory_order_acquire) != check_val) {
    ret = -1;
  } else if (p->load(std::memory_order_acquire) != old_val) {
    ret = -1;
  } else {
    p->store(new_val, std::memory_order_release);
    ret = target_cpu;
  }
  cas_lock_->Unlock(cpu);

  return ret;
}

FetchAddResult AtomicFetchAddSlow(Handle percpu_data, int64_t delta) {
#if PERCPU_USE_RSEQ
  // Same restartable sequence as AtomicFetchAddUnsafe(), on glibc's area.
  if (volatile kernel_rseq* const rseq_abi = percpu_internal::LibcRseqAbi()) {
    return RseqFunction_PerCpuAtomicFetchAdd(rseq_abi, percpu_data, delta);
  }
#endif  // PERCPU_USE_RSEQ
  return AtomicFetchAddLocked(percpu_data, delta);
}

int CompareAndSwapCheckSlow(int target_cpu, std::atomic<int64_t>* p,
                            int64_t old_val, int64_t new_val,
                            std::atomic<int64_t>* check_ptr,
                            int64_t check_val) {
#if PERCPU_USE_RSEQ
  // Same restartable sequences as CompareAndSwap[Check]Unsafe(), on glibc's
  // area.
  if (volatile kernel_rseq* const rseq_abi = percpu_internal::LibcRseqAbi()) {
    TSANMemoryBarrierOn(p);
    if (check_ptr == nullptr) {
      return RseqFunction_PerCpuCmpxchg64(rseq_abi, target_cpu,
                                          atomic_danger::CastToIntegral(p),
                                          old_val, new_val);
    }
    return RseqFunction_PerCpuCmpxchgCheck64(
        rseq_abi, target_cpu, atomic_danger::CastToIntegral(p), old_val,
        new_val, atomic_danger::CastToIntegral(check_ptr), check_val);
  }
#endif  // PERCPU_USE_RSEQ
  return CompareAndSwapCheckLocked(target_cpu, p, old_val, new_val, check_ptr,
                                   check_val);
}

// ----------------------------------------------------------------------------
// Slow fence operations
// ----------------------------------------------------------------------------

static void FenceTakeSpinlocks(int cpu) {
  ABSL_RAW_CHECK(
      !IsFast(),
      "should never call this in Fast mode, we can't do cross cpu locks "
      "with RSEQ");
  EnsureSlowModeInitialized();
  cas_lock_->LockOn(cpu);
  cas_lock_->UnlockOn(cpu);
}

namespace percpu_internal {

void FenceFallback() {
  CompilerBarrier();

#if PERCPU_USE_RSEQ
  // Per-CPU operations are restartable sequences on glibc's registered rseq
  // area: fence them like FenceUnsafe() does.
  if (UsingLibcRseq()) {
    UpstreamRseqFenceCpu(-1);
    return;
  }
#endif  // PERCPU_USE_RSEQ

  // If we're not using RSEQ, percpu operations are just under
  // various spinlocks.  Take all of them at least once (on each
  // CPU) to make sure we aren't racing with any such operation.
  int num_cpus = absl::base_internal::NumCPUs();
  ScopedSigmask mask;
  for (int i = 0; i < num_cpus; ++i) {
    FenceTakeSpinlocks(i);
  }
}

void FenceCpuFallback(int cpu) {
#if PERCPU_USE_RSEQ
  // As in FenceFallback(), but like FenceCpuUnsafe().
  if (UsingLibcRseq()) {
    UpstreamRseqFenceCpu(cpu);
    return;
  }
#endif  // PERCPU_USE_RSEQ

  ScopedSigmask mask;
  FenceTakeSpinlocks(cpu);
}

}  // namespace percpu_internal

#if !PERCPU_USE_RSEQ

extern "C" {

// Avoid link errors: assembly code may reference this symbol
ABSL_CONST_INIT std::atomic<size_t> __rseq_virtual_flat_cpu_id_offset = 0;

}  // extern "C"

static void Unsupported() {
  ABSL_RAW_LOG(FATAL, "RSEQ function called on unsupported platform.");
}

ABSL_ATTRIBUTE_NOINLINE bool InitThreadCpuId() { return false; }

extern "C" {

int RseqFunction_PerCpuTryLock(volatile kernel_rseq*, Handle, int64_t) {
  Unsupported();
  return -1;
}

FetchAddResult RseqFunction_PerCpuAtomicFetchAdd(volatile kernel_rseq*, Handle,
                                                 int64_t) {
  Unsupported();
  return {-1, 0};
}

int RseqFunction_PerCpuCmpxchg64(volatile kernel_rseq*, int, int64_t*, int64_t,
                                 int64_t) {
  Unsupported();
  return -1;
}

int RseqFunction_PerCpuCmpxchgCheck64(volatile kernel_rseq*, int, int64_t*,
                                      int64_t, int64_t, int64_t*, int64_t) {
  Unsupported();
  return -1;
}

RseqCycleCounterResult RseqFunction_PerCpuReadCycleCounter(
    volatile kernel_rseq*) {
  Unsupported();
  return RseqCycleCounterResult();
}

}  // extern "C"

#endif  // !PERCPU_USE_RSEQ

}  // namespace percpu
}  // namespace subtle
}  // namespace base
