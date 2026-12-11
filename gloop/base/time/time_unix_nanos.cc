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

#include "gloop/base/time/time_unix_nanos.h"

#include <stdint.h>

#include <limits>
#include <ostream>

#include "absl/log/check.h"
#include "absl/time/time.h"

namespace base {

TimeUnixNanos TimeUnixNanos::FromTime(absl::Time time) {
  DCHECK_GE(time, absl::FromUnixNanos(std::numeric_limits<int64_t>::min()));
  DCHECK_LE(time, absl::FromUnixNanos(std::numeric_limits<int64_t>::max()));
  return TimeUnixNanos(absl::ToUnixNanos(time));
}

std::ostream& operator<<(std::ostream& os, TimeUnixNanos time) {
  os << time.AsTime();
  return os;
}

}  // namespace base
