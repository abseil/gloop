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

#ifndef THIRD_PARTY_GLOOP_BASE_TRACER_IDENTITY_H_
#define THIRD_PARTY_GLOOP_BASE_TRACER_IDENTITY_H_

#include <cstdint>

namespace base {

// The identity of a `Tracer` or `TraceContext` (its span id, parent span id,
// trace id and initiator ID), plus its trace mask.
//
// On 64-bit targets, the four 64-bit ids are at the same offsets as the
// matching fields in `Tracer`, and `trace_mask` sits at offset 0, across from
// `Tracer`'s vptr. This lets the stores made by an out-of-line function that
// returns a `TracerIdentity` be forwarded to the caller's 16-byte load. With an
// earlier field order, the function wrote the struct in two pieces and the
// caller read it back with one 16-byte load across both, so the store could not
// be forwarded and traced construction was 15% slower.
struct TracerIdentity {
  // The initiator ID when the context is not traced or speculatively traced.
  static constexpr uint64_t kNotSampled = 0;
  // The initiator ID when the context is traced or speculatively traced but the
  // parent did not set an initiator ID. The initiator ID is stored in `Tracer`,
  // not in `TraceContext`, so a sampled `TraceContext` without an attached
  // `Tracer` has none to pass on. Code that gets this value is expected to set
  // the initiator ID right away; this value marks code that does not, so it
  // can be identified and fixed.
  static constexpr uint64_t kInitiatorNotSetByParent = 1;

  uint32_t trace_mask = 0;
  uint64_t span_id = 0;
  uint64_t parent_span_id = 0;
  uint64_t trace_id = 0;
  uint64_t initiator_id = kNotSampled;
};

}  // namespace base

#endif  // THIRD_PARTY_GLOOP_BASE_TRACER_IDENTITY_H_
