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

#include "gloop/base/tracer.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/call_once.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/flags/flag.h"
#include "absl/numeric/bits.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/source_location.h"
#include "gloop/base/internal/effective_user_id.h"
#include "gloop/base/reference_tracker.h"  // IWYU pragma: keep
#include "gloop/base/time/time_unix_nanos.h"
#include "gloop/base/tracecontext.h"
#include "gloop/base/tracing_types.h"
#include "gloop/base/xray/tracing_annotations.h"
#include "gloop/perftools/tracing/tracing.h"

ABSL_FLAG(bool, tracer_debug_refcounts, false,
          "With this flag on and when compiled with "
          "`--copt=-DENABLE_TRACER_REF_TRACKING`, each Tracer will keep track "
          "of how each of its outstanding references was acquired "
          "(that is, the call stack of each copy of its parent TraceContext). "
          "You can then consult /requestz to get this information.  Used to "
          "debug cases where a tracer has been copied to too many trace "
          "contexts and is living too long.");

namespace {

// A functionality-free implementation of the Tracer interface.  This is used
// when a more meaningful implementation isn't available in
// TraceContext::tracer().
class NoopTracer : public base::Tracer {
 public:
  // Create a NoopTracer. Hystorically, the global NoopTracer does 'not' have a
  // start time, and some tests assert this, so we keep this default behavior.
  explicit NoopTracer(bool start_tracer = false) {
    DisableGlobalNotifications();
    if (start_tracer) {
      SetStartTimeNow();
    }
  }
  ~NoopTracer() override = default;

  void Attach(base::TraceEntrySource* source) override {}
  void Detach(base::TraceEntrySource* source, bool save_clone) override {}
  void EmitTraceEntrySources(base::TraceEntrySink* /*sink*/,
                             bool /*skip_unowned_sources*/) const override {}
  void SetMaxBytesToKeep(int n) override {}
  void SetMaxBytesToKeepPerEntry(int n) override {}
  std::string ToString() const override { return std::string(); }
  std::string name() const override { return std::string(); }
  void AttachTraceConsumer(base::TraceConsumer* c) override {}

 protected:
  void ChannelPrintFormattedStringImpl(
      perftools::tracing::channels::ChannelID channel_id,
      base::TraceStringFormatter, absl::SourceLocation) override {}
  void ChannelPrintLiteralImpl(perftools::tracing::channels::ChannelID,
                               const char*, absl::SourceLocation) override {}
  void ChannelPrintStringViewImpl(perftools::tracing::channels::ChannelID,
                                  absl::string_view,
                                  absl::SourceLocation) override {}

  perftools::tracing::TraceBuffer* GetAnnotationMap() override {
    return nullptr;
  }
  void NotifyTraceConsumers() override {}

 private:
  NoopTracer(const NoopTracer&) = delete;
  NoopTracer& operator=(const NoopTracer&) = delete;
};

static absl::once_flag nooptracer_init;

}  // namespace

namespace base {

namespace {

constexpr uint64_t kNotificationSlotMask =
    (uint64_t{1} << Tracer::kMaxNotifications) - 1;

struct NotificationRegistry {
  // Monotonically increasing index of the next free slot in
  // [0, Tracer::kMaxNotifications). Never decremented in production so slot
  // indices are never recycled (eliminating slot-reuse ABA).
  std::atomic<int> next_slot{0};
  // Bitmask of globally registered notifications in
  // [0, Tracer::kMaxNotifications).
  std::atomic<uint64_t> global_mask{0};
  // Active TracerNotification pointers indexed by slot.
  std::array<std::atomic<TracerNotification*>, Tracer::kMaxNotifications>
      slots{};
};

ABSL_CONST_INIT NotificationRegistry g_notification_registry;

}  // namespace

TracerNotification::TracerNotification() {
  int idx = g_notification_registry.next_slot.load(std::memory_order_relaxed);
  while (idx < static_cast<int>(Tracer::kMaxNotifications)) {
    if (g_notification_registry.next_slot.compare_exchange_weak(
            idx, idx + 1, std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
      g_notification_registry.slots[idx].store(this, std::memory_order_release);
      slot_index_ = idx;
      return;
    }
  }
  slot_index_ = kInvalidSlot;
}

TracerNotification::~TracerNotification() {
  if (slot_index_ == kInvalidSlot) {
    return;
  }
  const uint64_t bit = uint64_t{1} << slot_index_;
  g_notification_registry.global_mask.fetch_and(~bit,
                                                std::memory_order_acq_rel);
  g_notification_registry.slots[slot_index_].store(nullptr,
                                                   std::memory_order_release);
  // Intentionally do not reclaim `slot_index_` so slot indices are never
  // recycled in production.
}

std::atomic<Tracer*> Tracer::noop_tracer_instance_{nullptr};

Tracer* GetNoopTracer() {
  absl::call_once(nooptracer_init, []() {
    Tracer::noop_tracer_instance_.store(new NoopTracer,
                                        std::memory_order_relaxed);
  });
  return Tracer::noop_tracer_instance_.load(std::memory_order_relaxed);
}

std::unique_ptr<Tracer> GetNoopTracerForTesting() {
  return std::make_unique<NoopTracer>(/*start_tracer=*/true);
}

Tracer::Tracer(const TraceContext& tc) {
  span_id_ = tc.rpc_id();
  parent_span_id_ = tc.parent_rpc_id();
  trace_id_ = tc.global_id();
  trace_mask_ = tc.mask();
  if (is_traced_or_speculatively_traced()) {
    // Since initiator ID is stored in Tracer and not in TraceContext, it will
    // not be available in the scenarios when an already sampled TraceContext
    // comes without a Tracer attached. The code using this path is expected to
    // immediately update this Tracer's initiator ID. A special "initiator not
    // set by parent" value is propagated otherwise, so that such code could be
    // identified and fixed.
    uint64_t initiator_id = tc.CanRecordAnnotations()
                                ? tc.tracer()->initiator_id()
                                : kInitiatorNotSetByParent;
    initiator_id_.store(initiator_id, std::memory_order_relaxed);
  }
}

Tracer::~Tracer() {
  ABSL_RAW_CHECK(0 == ref_count_.load(std::memory_order_relaxed),
                 "Deleting a Tracer with a non-zero refcount");
}

std::unique_ptr<Tracer> Tracer::UnrefSlow() {
  // If the request previously had its unref_time set, assume it was
  // already logged and entered into the history.
  if (has_unref_time()) {
    return std::unique_ptr<Tracer>(this);
  }

  // Checking has_stop_time() first avoids needlessly reading the clock when we
  // already have a stop time.
  if (has_start_time() && !has_stop_time()) {
    SetStopTimeNow();
  }

  // Disable causality aware trace events from tracer tear-down code.
  perftools::tracing::ScopedDisableTraceEvents scoped;

  // Pop pending per-Tracer notifications and mark global notifications as
  // evaluated once for this Tracer.
  uint64_t to_invoke = 0;
  {
    const uint64_t prev_mask = notification_mask_.exchange(
        kGlobalNotificationsInvokedBit, std::memory_order_acq_rel);
    to_invoke = prev_mask & kNotificationSlotMask;
    if ((prev_mask & (kGlobalNotificationsInvokedBit |
                      kDisableGlobalNotificationsBit)) == 0) {
      to_invoke |=
          g_notification_registry.global_mask.load(std::memory_order_acquire);
    }
  }

  while (to_invoke != 0) {
    // Hold a single guard reference across all notification callbacks (and any
    // follow-up notifications registered while `ref_count_` remains 1) so an
    // earlier callback handing WrappedTracer to another thread cannot delete
    // `this` before remaining callbacks finish.
    Ref(this);
    while (true) {
      while (to_invoke != 0) {
        const int idx = absl::countr_zero(to_invoke);
        to_invoke &= (to_invoke - 1);
        TracerNotification* notify =
            g_notification_registry.slots[idx].load(std::memory_order_acquire);
        if (notify != nullptr) {
          notify->TakeOwnershipBeforeDestroy(this);
        }
      }
      // If a callback revived `this` and still holds a reference, stop
      // draining so notifications registered for the revived lifetime wait
      // until that owner releases its reference.
      if (ref_count_.load(std::memory_order_acquire) > 1) {
        break;
      }
      // Fast read-only check avoids a second atomic exchange when no new
      // per-Tracer notifications were registered during callbacks.
      if ((notification_mask_.load(std::memory_order_acquire) &
           kNotificationSlotMask) == 0) {
        break;
      }
      to_invoke = notification_mask_.exchange(kGlobalNotificationsInvokedBit,
                                              std::memory_order_acq_rel) &
                  kNotificationSlotMask;
      if (to_invoke == 0) {
        break;
      }
    }

    tracker_.Unref(this);
    if (ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1 > 0) {
      // At least one receiver still owns a reference to the Tracer, so it may
      // be deleted at any moment. It is no longer safe to access this Tracer.
      return nullptr;
    }

    // Rare race: a reviver released its reference and registered another
    // notification between our ref_count_ load and fetch_sub(1). Re-check
    // before proceeding to OnRefCountZero().
    if ((notification_mask_.load(std::memory_order_acquire) &
         kNotificationSlotMask) == 0) {
      break;
    }
    to_invoke = notification_mask_.exchange(kGlobalNotificationsInvokedBit,
                                            std::memory_order_acq_rel) &
                kNotificationSlotMask;
  }

  // This is the finish of a referenced Tracer's "ordinary" life span.
  // The implementation is permitted to create new references to the
  // object during OnRefCountZero(), but the unref time must be set
  // so that the next time the reference count falls to zero, the
  // object will be deleted in the branch above.
  OnRefCountZero();
  return nullptr;
}

bool Tracer::NotifyBeforeDestroy(TracerNotification* new_notify,
                                 NotificationAccess) {
  if (new_notify == nullptr || IsNoopSingleton()) {
    return false;
  }
  const uint64_t bit = new_notify->slot_bit();
  if (bit == 0) {
    return false;
  }
  notification_mask_.fetch_or(bit, std::memory_order_acq_rel);
  return true;
}

bool Tracer::RegisterGlobalNotification(TracerNotification* new_notify,
                                        NotificationAccess) {
  if (new_notify == nullptr) {
    return false;
  }
  const uint64_t bit = new_notify->slot_bit();
  if (bit == 0) {
    return false;
  }
  g_notification_registry.global_mask.fetch_or(bit, std::memory_order_acq_rel);
  return true;
}

void Tracer::UnregisterGlobalNotificationForTesting(TracerNotification* notify,
                                                    NotificationAccess) {
  if (notify == nullptr) {
    return;
  }
  const uint64_t bit = notify->slot_bit();
  if (bit == 0) {
    return;
  }
  g_notification_registry.global_mask.fetch_and(~bit,
                                                std::memory_order_acq_rel);
}

void Tracer::ResetNotificationsForTesting(NotificationAccess) {
  int new_next =
      g_notification_registry.next_slot.load(std::memory_order_acquire);
  while (new_next > 0 && g_notification_registry.slots[new_next - 1].load(
                             std::memory_order_acquire) == nullptr) {
    --new_next;
  }
  g_notification_registry.next_slot.store(new_next, std::memory_order_release);
}

void Tracer::UpdateMask(uint32_t add, uint32_t remove) {
  if (IsNoopSingleton()) return;
  // The tracer may be shared between trace contexts, so we must update its mask
  // atomically.
  uint32_t old_mask = trace_mask_.load(std::memory_order_relaxed);
  uint32_t new_mask;
  do {
    new_mask = (old_mask & ~remove) | add;
  } while (!trace_mask_.compare_exchange_weak(old_mask, new_mask,
                                              std::memory_order_relaxed,
                                              std::memory_order_relaxed));
}

void Tracer::SetStartTime(absl::Time time) {
  if (IsNoopSingleton()) return;
  start_time_ = time;
  unref_time_.store(base::TimeUnixNanos(), std::memory_order_relaxed);
  stop_time_.store(base::TimeUnixNanos(), std::memory_order_relaxed);
  ABSL_RAW_DCHECK(has_start_time(), "Invalid start time was set");
  XRAY_CAPTURE_RPC_START(this);  // should be after setting start_time_
}

void Tracer::set_inherited_initiator_id(uint64_t value) {
  if (IsNoopSingleton()) return;
  // Reset root-only bits that must not propagate to downstream child spans.
  value &= ~(kTraceInitiatingSpan | kSpeculativeRoot);
  initiator_id_.store(value, std::memory_order_relaxed);
}

void Tracer::GetTraceContextStackTraces(
    std::vector<ReferenceTracker::StackTrace>* traces) const {
  tracker_.GetReferenceTraces(traces);
}

void Tracer::set_initiator_id_on_child_trace(uint64_t value) {
  if (IsNoopSingleton()) return;
  // Add the bits indicating this is a linked trace and the span is its root
  // (the decision to sample was propagated from the parent at this span), while
  // clearing span-local kSpeculativeRoot.
  value &= ~kSpeculativeRoot;
  value |= kInitiatedByLinkContexts;
  value |= kTraceInitiatingSpan;
  initiator_id_.store(value, std::memory_order_relaxed);
}

static std::atomic<base::TracingEffectiveUserIdProvider>
    g_tracing_effective_user_id_provider{nullptr};

void SetTracingEffectiveUserIdProvider(
    TracingEffectiveUserIdProvider provider) {
  g_tracing_effective_user_id_provider.store(provider,
                                             std::memory_order_relaxed);
}

// Returns the effective user ID for tracing initiator attribution. Checks the
// registered provider (TraceParameters::GetProdUidOverride) first, falling back
// to base::internal::GetEffectiveUserId() if no override is set.
static std::optional<uint64_t> GetTracingEffectiveUserId() {
  base::TracingEffectiveUserIdProvider provider =
      g_tracing_effective_user_id_provider.load(std::memory_order_relaxed);
  if (provider != nullptr) {
    if (std::optional<uint32_t> override_uid = provider();
        override_uid.has_value()) {
      return *override_uid;
    }
  }
  return internal::GetEffectiveUserId();
}

std::optional<uint64_t> Tracer::CurrentProcessInitiatorId() {
  std::optional<uint64_t> effective_uid = GetTracingEffectiveUserId();
  if (!effective_uid.has_value()) {
    return std::nullopt;
  }
  return (*effective_uid & kInitiatorValueMask) | kInitiatorTypeProdUid;
}

void Tracer::set_invalid_inherited_initiator_id() {
  if (IsNoopSingleton()) return;
  // The initiator id has been lost. Introduce a new initiator id based on prod
  // UID if available, tagged with a marker that remembers that we synthesized
  // an initiator. See <link> for details. If prod UID is
  // not available, use kInitiatorNotSetByParent as a fallback.
  if (std::optional<uint64_t> id = CurrentProcessInitiatorId();
      id.has_value()) {
    initiator_id_.store(*id | kAdoptedInitiatorId, std::memory_order_relaxed);
  } else {
    initiator_id_.store(kInitiatorNotSetByParent, std::memory_order_relaxed);
  }
}

void Tracer::set_initiator_id(std::optional<uint64_t> initiate_as_prod_uid) {
  if (IsNoopSingleton()) return;
  uint64_t initiator_id = initiate_as_prod_uid.has_value()
                              ? ((*initiate_as_prod_uid & kInitiatorValueMask) |
                                 kInitiatorTypeProdUid)
                              : CurrentProcessInitiatorId().value_or(0);
  initiator_id_.store(initiator_id | kTraceInitiatingSpan,
                      std::memory_order_relaxed);
}

void Tracer::set_initiated_by_batch_sampling() {
  if (IsNoopSingleton()) return;
  initiator_id_.fetch_or(kBatchSampling, std::memory_order_relaxed);
}

void Tracer::set_initiator_id_string(uint32_t hash) {
  if (IsNoopSingleton()) return;
  // There may be other unrelated bits already set in the initiator ID metadata,
  // which we don't want to change.
  constexpr uint64_t kUpdateBits =
      kInitiatorTypeMask | kTraceInitiatingSpan | kInitiatorValueMask;
  const uint64_t new_initiator_id =
      uint64_t{hash} | kTraceInitiatingSpan | kInitiatorTypeStringHash;
  initiator_id_.store(
      (initiator_id() & ~kUpdateBits) | (new_initiator_id & kUpdateBits),
      std::memory_order_relaxed);
}

absl::Duration Tracer::Elapsed() const {
  ABSL_RAW_DCHECK(IsStarted(), "Tracer is not started.");
  absl::Time stop = has_stop_time() ? get_stop_time() : absl::Now();
  return stop - get_start_time();
}

void Tracer::enable_query_cost_tracing() {
  if (IsNoopSingleton()) return;
  initiator_id_.fetch_or(kQueryCostTracingEnabled, std::memory_order_relaxed);
}

void Tracer::internal_enable_shared_fate() {
  if (IsNoopSingleton()) return;
  initiator_id_.fetch_or(kSharedFate, std::memory_order_relaxed);
}

void Tracer::set_high_value_trace() {
  if (IsNoopSingleton()) return;
  initiator_id_.fetch_or(kHighValueTrace, std::memory_order_relaxed);
}

void Tracer::set_speculative_root() {
  if (IsNoopSingleton()) return;
  initiator_id_.fetch_or(kSpeculativeRoot, std::memory_order_relaxed);
}

void Tracer::set_initiated_by_tracing_cookie() {
  if (IsNoopSingleton()) return;
  initiator_id_.fetch_or(kTracingCookie | kTraceInitiatingSpan,
                         std::memory_order_relaxed);
}

void Tracer::set_initiated_by_bucketed_sampling() {
  if (IsNoopSingleton()) return;
  initiator_id_.fetch_or(kBucketedSampling, std::memory_order_relaxed);
}

ABSL_XRAY_ALWAYS_INSTRUMENT void Tracer::SetStopTime(absl::Time time) {
  if (IsNoopSingleton()) return;
  ABSL_RAW_DCHECK(IsAlive(), "Tracer is not alive.");
  if (!has_stop_time()) {
    auto stop_time = base::TimeUnixNanos::FromTime(time);
    stop_time_.store(stop_time, std::memory_order_relaxed);
    XRAY_CAPTURE_RPC_STOP(this);  // should be after setting stop_time_
  }
}

void Tracer::set_status(absl::Status status) {
  if (!status.ok()) {
    SetErrorStatus();  // NOLINT
  }
}

absl::Status Tracer::status() const {
  if (GetErrorStatus()) {  // NOLINT
    return absl::UnknownError("unknown");
  }
  return absl::OkStatus();
}

void Tracer::EmitPreformattedHTML(IOBuffer* output) const {}

void Tracer::SetErrorStatus() {}

bool Tracer::GetErrorStatus() const { return false; }

// We keep the vtable and empty destructors out of any/every .o that includes
// tracer.h by declaring these empty destructors in the .cc file)
TraceConsumer::~TraceConsumer() = default;
TraceEntrySink::~TraceEntrySink() = default;
TraceEntrySource::~TraceEntrySource() = default;

void TraceEntrySink::EmitLazy(
    perftools::tracing::channels::ChannelID channel_id, absl::Time time,
    void (*function_ptr)(void* arg, std::string* out), void* arg) {
  std::string data;
  (*function_ptr)(arg, &data);
  Emit(channel_id, time, data.data(), data.size());
}

}  // namespace base
