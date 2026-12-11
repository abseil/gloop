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

#include "gloop/util/refcount/reference_counted.h"

#include <stdint.h>

#include <atomic>
#include <string>

#include "absl/base/dynamic_annotations.h"
#include "absl/log/check.h"
#include "absl/strings/str_format.h"
#include "gloop/util/refcount/reftracker.h"

namespace util {

struct ReferenceCounted::TrackedState {
  explicit TrackedState(ReferenceCountedType t) : type(t) {}
  const ReferenceCountedType type;
  RefTracker owners;
};

ReferenceCounted::ReferenceCounted() : tracked_(nullptr), ref_(1) {}

ReferenceCounted::ReferenceCounted(ReferenceCountedType type, const void* owner)
    : tracked_((type != UNTRACKED) ? new TrackedState(type) : nullptr),
      ref_(1) {
  if (tracked_ != nullptr) {
    tracked_->owners.Add(owner);
  }
}

ReferenceCounted::~ReferenceCounted() {
  DCHECK_EQ(ref_.load(std::memory_order_relaxed), 0);
  delete tracked_;
}

void ReferenceCounted::Ref() const {
  DCHECK_GE(ref_.load(std::memory_order_relaxed), 1);
  ref_.fetch_add(1, std::memory_order_relaxed);
  DCHECK(type() != TRACKED_STRICT) << "owner required for strict tracking";
}

bool ReferenceCounted::Unref() const {
  DCHECK_GT(ref_.load(std::memory_order_relaxed), 0);
  DCHECK(type() != TRACKED_STRICT) << "owner required for strict tracking";
  // If ref_==1, this object is owned only by the caller. Bypass a locked op
  // in that case.
  if (ref_.load(std::memory_order_acquire) == 1 ||
      ref_.fetch_sub(1, std::memory_order_acq_rel) - 1 == 0) {
    // Make DCHECK in ~ReferenceCounted happy
    DCHECK((ref_.store(0, std::memory_order_relaxed), true));
    delete this;
    return true;
  } else {
    return false;
  }
}

void ReferenceCounted::RefFor(const void* owner) const {
  DCHECK_GE(ref_.load(std::memory_order_relaxed), 1);
  ref_.fetch_add(1, std::memory_order_relaxed);
  if (tracked_ != nullptr) {
    tracked_->owners.Add(owner);
  }
}

bool ReferenceCounted::UnrefFor(const void* owner) const {
  DCHECK_GT(ref_.load(std::memory_order_relaxed), 0);
  if (tracked_ != nullptr) {
    tracked_->owners.Remove(owner);
  }
  // If ref_==1, this object is owned only by the caller. Bypass a locked op
  // in that case.
  if (ref_.load(std::memory_order_acquire) == 1 ||
      ref_.fetch_sub(1, std::memory_order_acq_rel) - 1 == 0) {
    // Make DCHECK in ~ReferenceCounted happy
    DCHECK((ref_.store(0, std::memory_order_relaxed), true));
    delete this;
    return true;
  } else {
    return false;
  }
}

std::string ReferenceCounted::ListOwners() const {
  std::string result;
  int reported = 0;
  int total = ref_.load(std::memory_order_relaxed);
  if (tracked_ != nullptr) {
    result = tracked_->owners.ListOwners(&reported);
  }
  if (total != reported) {
    absl::StrAppendFormat(&result, "held %d times by untracked owners",
                          total - reported);
  }
  return result;
}

bool ReferenceCounted::RefIsUnique() const {
  return ref_.load(std::memory_order_acquire) == 1;
}

int32_t ReferenceCounted::Test_GetReferenceCount() const {
  ABSL_ANNOTATE_IGNORE_READS_BEGIN();
  int32_t value = ref_.load(std::memory_order_relaxed);
  ABSL_ANNOTATE_IGNORE_READS_END();
  return value;
}

ReferenceCountedType ReferenceCounted::type() const {
  return (tracked_ == nullptr) ? UNTRACKED : tracked_->type;
}

}  // namespace util
