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

#include "gloop/util/intervaltree/intervaltree.h"

#include "absl/log/die_if_null.h"
#include "absl/log/log.h"
#include "gloop/base/arena.h"

namespace util_intervaltree_internal {

UnsafeArena* DieIfNullArena(UnsafeArena* arena) {
  return ABSL_DIE_IF_NULL(arena);
}

void LogIteratorAlreadyEnded() { LOG(ERROR) << "The iterator already ended!"; }

}  // namespace util_intervaltree_internal
