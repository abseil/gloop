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

#ifndef THIRD_PARTY_GLOOP_BASE_TRACE_MASK_H_
#define THIRD_PARTY_GLOOP_BASE_TRACE_MASK_H_

#include <cstdint>

class TraceContext;

namespace perftools::tracing {
class SkeletalTracingAccess;
}  // namespace perftools::tracing

namespace base {

class Tracer;

// Access token (passkey) gating skeletal tracing APIs.
//
// Skeletal tracing is a low-overhead mode intended to remain invisible to
// application code, so only trusted tracing internals may construct this token.
class SkeletalTracingAccess {
 private:
  constexpr SkeletalTracingAccess() = default;

  friend class ::perftools::tracing::SkeletalTracingAccess;
  friend class ::TraceContext;
  friend class Tracer;
};

// Trivially copyable wrapper around a 32-bit trace mask word.
//
// Defines the trace mask bit constants and provides `constexpr` predicates for
// querying tracing modes without depending on `TraceContext` or `Tracer`.
class TraceMask {
 public:
  using value_type = uint32_t;

  // RPC tracing is enabled for this context.
  static constexpr value_type kRPCTracingOn = 0x1;

  // Tracing was enabled through a non-uniform sampling process, so simple
  // statistical assumptions about similar traces do not hold.
  static constexpr value_type kNonUniform = 0x2;

  // Selected using layer-local sampling. Presence or absence controls whether
  // downstream layers perform layer-local sampling.
  static constexpr value_type kLayerLocalSamplingOn = 0x4;

  // Verbose trace messages are enabled.
  static constexpr value_type kVerboseTrace = 0x8;

  // Sampled for skeletal tracing, a low-overhead mode invisible to
  // applications that rejects non-privileged annotations.
  static constexpr value_type kSkeletalTracingOn = 0x10;

  // Trace is rooted on a machine outside of Google.
  static constexpr value_type kClientRootedTrace = 0x40;

  // Transient tracing is enabled.
  static constexpr value_type kTransientTracingOn = 0x800;
  static constexpr value_type kTransientTracingOffset = 11;

  // Bit `0x1000` is reserved for `MASK_NOT_PROPAGATED_SAMPLING_PROBABILITY`.

  // Enables fault injection for the session.
  static constexpr value_type kGoogleWideFaultInjection = 0x2000;

  // Sherlog privacy-aware tracing is enabled.
  static constexpr value_type kSherlogTracingOn = 0x4000;

  // Speculative collecting is enabled. Trace data is sent to Dapper but may
  // not be persisted. Independent of `kRPCTracingOn`.
  static constexpr value_type kSpeculativeCollectingOn = 0x8000;

  // Tracing modes that are detectable by applications.
  static constexpr value_type kUserVisibleTracing =
      kRPCTracingOn | kSpeculativeCollectingOn | kTransientTracingOn |
      kSherlogTracingOn;

  // Tracing modes that send data to Dapper.
  static constexpr value_type kDapperTracing =
      kRPCTracingOn | kSpeculativeCollectingOn | kSkeletalTracingOn;

  // Available trace mask bits: `0x00ff0000`.

  // The top 8 bits of the trace mask are reserved for a trace tag.
  static constexpr value_type kTagWidth = 8;
  static constexpr value_type kTagOffset = 32 - kTagWidth;

  constexpr TraceMask() = default;
  explicit constexpr TraceMask(value_type value) : value_(value) {}

  constexpr value_type value() const { return value_; }

  friend constexpr bool operator==(TraceMask, TraceMask) = default;

  // Returns `true` if RPC tracing is on, meaning annotations are recorded and
  // sent to Dapper.
  constexpr bool is_traced() const { return (value_ & kRPCTracingOn) != 0; }

  // Returns `true` if RPC tracing or speculative collecting is enabled.
  constexpr bool is_traced_or_speculatively_traced() const {
    return (value_ & (kRPCTracingOn | kSpeculativeCollectingOn)) != 0;
  }

  // Returns `true` if layer-local sampling selected this context.
  constexpr bool is_layer_local_sampled() const {
    return (value_ & kLayerLocalSamplingOn) != 0;
  }

  // Returns `true` if fault injection is enabled for the session.
  constexpr bool has_gwfi_enabled() const {
    return (value_ & kGoogleWideFaultInjection) != 0;
  }

  // Returns `true` if skeletal tracing is enabled.
  constexpr bool is_skeletally_traced(SkeletalTracingAccess) const {
    return (value_ & kSkeletalTracingOn) != 0;
  }

  // Returns `true` if skeletal tracing is enabled and no user-visible tracing
  // mode is enabled.
  constexpr bool is_only_skeletally_traced(SkeletalTracingAccess) const {
    return (value_ & (kUserVisibleTracing | kSkeletalTracingOn)) ==
           kSkeletalTracingOn;
  }

  // Returns `true` if any Dapper tracing mode (RPC, speculative, or skeletal)
  // is enabled.
  constexpr bool is_traced_any_kind(SkeletalTracingAccess) const {
    return (value_ & kDapperTracing) != 0;
  }

 private:
  value_type value_ = 0;
};

}  // namespace base

#endif  // THIRD_PARTY_GLOOP_BASE_TRACE_MASK_H_
