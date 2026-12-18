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

#include "gloop/util/coding/coder.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include "absl/log/check.h"
#include "gloop/util/coding/varint.h"
#include "tcmalloc/malloc_extension.h"

Encoder::Encoder(Encoder&& other)
    : buf_(std::exchange(other.buf_, nullptr)),
      limit_(std::exchange(other.limit_, nullptr)),
      underlying_buffer_(std::exchange(other.underlying_buffer_, nullptr)),
      orig_(std::exchange(other.orig_, nullptr)) {}

Encoder& Encoder::operator=(Encoder&& other) {
  if (this == &other) return *this;
  if (ensure_allowed()) DeleteBuffer(underlying_buffer_, capacity());
  buf_ = std::exchange(other.buf_, nullptr);
  limit_ = std::exchange(other.limit_, nullptr);
  underlying_buffer_ = std::exchange(other.underlying_buffer_, nullptr);
  orig_ = std::exchange(other.orig_, nullptr);
  return *this;
}

Encoder::~Encoder() {
  CHECK_LE(buf_, limit_);  // Catch the buffer overflow.
  if (ensure_allowed()) DeleteBuffer(underlying_buffer_, capacity());
}

int Encoder::varint32_length(uint32_t v) { return Varint::Length32(v); }

int Encoder::varint64_length(uint64_t v) { return Varint::Length64(v); }

std::pair<unsigned char*, size_t> Encoder::NewBuffer(size_t size) {
  auto res = __size_returning_new(size);
  return {static_cast<unsigned char*>(res.p), res.n};
}

void Encoder::DeleteBuffer(unsigned char* buf, size_t size) {
  ::operator delete(buf, size);
}

void Encoder::EnsureSlowPath(size_t N) {
  CHECK(ensure_allowed());
  assert(avail() < N);
  assert(length() == 0 || orig_ == underlying_buffer_);

  // Double buffer size, but make sure we always have at least N extra bytes
  const size_t current_len = length();
  constexpr size_t kMaxSize = std::numeric_limits<size_t>::max();
  CHECK_LE(N, kMaxSize - current_len);
  const size_t min_size = current_len + N;
  const size_t new_size = current_len > kMaxSize / 2
                              ? min_size
                              : std::max(min_size, 2 * current_len);
  const auto [new_buffer, new_capacity] = NewBuffer(new_size);

  if (underlying_buffer_) {
    memcpy(new_buffer, underlying_buffer_, current_len);
    DeleteBuffer(underlying_buffer_, capacity());
  }
  underlying_buffer_ = new_buffer;

  orig_ = new_buffer;
  limit_ = new_buffer + new_capacity;
  buf_ = orig_ + current_len;
  CHECK(avail() >= N);
}

void Encoder::Resize(size_t N) {
  CHECK(length() >= N);
  buf_ = orig_ + N;
  assert(length() == N);
}
