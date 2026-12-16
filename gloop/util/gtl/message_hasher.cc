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

#include "gloop/util/gtl/message_hasher.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/strings/cord.h"
#include "absl/strings/resize_and_overwrite.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/types/span.h"
#include "gloop/util/gtl/c_memcmp.h"
#include "gloop/util/gtl/unique_array.h"
#include "google/protobuf/io/coded_stream.h"
#include "google/protobuf/io/zero_copy_stream.h"
#include "google/protobuf/io/zero_copy_stream_impl_lite.h"
#include "google/protobuf/message_lite.h"

namespace gtl {

using google::protobuf::io::ArrayOutputStream;
using google::protobuf::io::CodedOutputStream;
using google::protobuf::io::ZeroCopyOutputStream;

namespace {

// Extra room beyond EpsCopyOutputStream::kSlopBytes so EpsCopyOutputStream
// stays on its fast path without entering EnsureSpaceFallback even at the exact
// capacity boundary (requires buf.size() > size + kSlopBytes).
constexpr size_t kFlatBufferSlopBytes =
    2 * google::protobuf::io::EpsCopyOutputStream::kSlopBytes;
constexpr size_t kInlineBufferCapacity = 512;
constexpr size_t kInlineBufferSize =
    kInlineBufferCapacity + kFlatBufferSlopBytes;

// REQUIRES: pb.ByteSizeLong() has been called and
// `buf.size() > size + google::protobuf::io::EpsCopyOutputStream::kSlopBytes`.
absl::Span<const char> SerializeDeterministicallyToFlatBuffer(
    const google::protobuf::MessageLite& pb, size_t size,
    absl::Span<char> buf ABSL_ATTRIBUTE_LIFETIME_BOUND) {
  DCHECK_GT(buf.size(),
            size + google::protobuf::io::EpsCopyOutputStream::kSlopBytes);
  DCHECK_LE(buf.size(), static_cast<size_t>(std::numeric_limits<int>::max()));
  ArrayOutputStream array_stream(buf.data(), static_cast<int>(buf.size()));
  {
    CodedOutputStream output_stream(&array_stream);
    // Avoid unspecified behaviour, esp. ordering of map<...> fields.
    output_stream.SetSerializationDeterministic(true);
    pb.SerializeWithCachedSizes(&output_stream);
    DCHECK(!output_stream.HadError());
  }
  DCHECK_EQ(array_stream.ByteCount(), static_cast<int64_t>(size));
  return absl::MakeConstSpan(buf).first(size);
}

}  // namespace

namespace internal_message_hasher {

std::string SerializeDeterministically(
    const google::protobuf::MessageLite& pb) {
  const size_t size = pb.ByteSizeLong();
  if (size == 0) {
    return {};
  }
  if (size <= kInlineBufferCapacity) {
    // Serialize into a slop-padded stack buffer before constructing the string
    // so small messages stay in SSO and heap-allocated keys do not permanently
    // retain kFlatBufferSlopBytes of unused capacity.
    std::array<char, kInlineBufferSize> buf;
    const absl::Span<const char> serialized =
        SerializeDeterministicallyToFlatBuffer(pb, size, absl::MakeSpan(buf));
    return std::string(serialized.begin(), serialized.end());
  }
  std::string s;
  absl::StringResizeAndOverwrite(s, size, [&pb](char* buf, size_t buf_size) {
    ArrayOutputStream array_stream(buf, buf_size);
    CodedOutputStream output_stream(&array_stream);
    // Avoid unspecified behaviour, esp. ordering of map<...> fields.
    output_stream.SetSerializationDeterministic(true);
    pb.SerializeWithCachedSizes(&output_stream);
    return buf_size;
  });
  return s;
}

}  // namespace internal_message_hasher

namespace {

// REQUIRES: The size is cached (i.e., pb.ByteSizeLong() has been called since
// pb's last mutation).  Returns true if successful.
bool SerializeProtoTo(const google::protobuf::MessageLite& pb,
                      ZeroCopyOutputStream* out) {
  CodedOutputStream stream(out);
  stream.EnableAliasing(out->AllowsAliasing());
  stream.SetSerializationDeterministic(true);
  pb.SerializeWithCachedSizes(&stream);
  return !stream.HadError();
}

// Note that by setting the HashBuffer to this exact size, I believe we sidestep
// the use of PiecewiseCombiner in H::combine_contiguous, making this code run
// faster.
constexpr size_t kBufSize = 1024;
using HashBuffer = std::array<char, kBufSize>;

// We're templatized on the type parameter of the hash (the same opaque type
// given to AbslHashValue overloads).
//
// The approach here is similar to that taken by the internal PiecewiseCombiner
// class in Abseil, but ZeroCopyOutputStream requires writable buffers, which
// PiecewiseCombiner does not provide.
template <typename H>
class HashingOutputStream final : public ZeroCopyOutputStream {
 public:
  explicit HashingOutputStream(HashBuffer* buf, H* h)
      : buf_(buf->data()), h_(h) {}

  H finish() && {
    if (i_ != 0) {
      Mix(buf_, i_);
    }
    return std::move(*h_);
  }

 private:
  // Mixes the given bytes into h_.
  void Mix(const char* p, size_t n) {
    byte_count_ += n;
    *h_ = H::combine_contiguous(std::move(*h_), p, n);
  }

  bool Next(void** data, int* size) override {
    switch (i_) {
      case kBufSize:
        Mix(buf_, kBufSize);
        [[fallthrough]];
      case 0:
        *data = buf_;
        *size = kBufSize;
        break;
      default:
        *data = buf_ + i_;
        *size = kBufSize - i_;
    }
    i_ = kBufSize;
    return true;
  }

  void BackUp(int count) override { i_ -= count; }

  int64_t ByteCount() const override { return byte_count_; }

  bool WriteAliasedRaw(const void* void_data, int size) override {
    const char* data = static_cast<const char*>(void_data);
    // If we won't even fill up the remaining buffer, copy the bytes into the
    // buffer and return early.
    if (i_ + size < static_cast<int>(kBufSize)) {
      std::memcpy(buf_ + i_, data, size);
      i_ += size;
      return true;
    }

    // If we have a partial buffer, we need to fill it and Mix it first.
    if (i_ != 0) {
      // We have a partial buf_ and need to fill it from data.  We don't do this
      // if i_ == 0 because with a completely empty buf_, there's no reason to
      // memcpy into it rather than just mixing directly from data.
      const auto remaining = kBufSize - i_;
      std::memcpy(buf_ + i_, data, remaining);
      Mix(buf_, kBufSize);
      i_ = 0;
      data += remaining;
      size -= remaining;
    }

    // We continue to hash the aliased characters in chunks of kBufSize, in
    // order to ensure that the hash we produce is identical to the hash that
    // would be produced by hashing the serialized string in chunks of
    // kBufSize.
    //
    // CodedOutputStream has some higher-level logic (more complex than "I have
    // a std::string and I support aliasing, call WriteAliasedRaw) affecting its
    // decision to memcpy or call WriteAliasedRaw, so I don't feel comfortable
    // relying on the unspecified behavior that all protos are treated equally
    // in terms of what calls are made on the underlying ZeroCopyOutputStream.
    while (size >= static_cast<int>(kBufSize)) {
      Mix(data, kBufSize);
      data += kBufSize;
      size -= kBufSize;
    }

    // Any remaining bytes will be copied into the buffer.
    std::memcpy(buf_, data, size);
    i_ = size;
    return true;
  }

  bool WriteCord(const absl::Cord& cord) override {
    for (absl::string_view chunk : cord.Chunks()) {
      WriteAliasedRaw(chunk.data(), chunk.size());
    }
    return true;
  }

  bool AllowsAliasing() const override { return true; }

  // This is the buffer we serialize into and hash.  It is kBufSize in size.
  char* buf_;

  // This is the number of bytes of buf_ that are relevant.  buf_ may be
  // partially filled if we received a small aliased buffer, or if BackUp gets
  // called.
  int i_ = 0;
  // The number of bytes we've been given.
  int64_t byte_count_ = 0;
  H* const h_;
};

class HashableProto {
 public:
  explicit HashableProto(const google::protobuf::MessageLite& pb)
      : pb_(pb), size_(pb.ByteSizeLong()) {}

  template <typename H>
  friend H AbslHashValue(H h, const HashableProto& hp) {
    if (hp.size_ <= kBufSize) {
      if (hp.size_ == 0) {
        return H::combine_contiguous(std::move(h), "", 0);
      }
      std::array<char, kBufSize + kFlatBufferSlopBytes> buf;
      const absl::Span<const char> serialized =
          SerializeDeterministicallyToFlatBuffer(hp.pb_, hp.size_,
                                                 absl::MakeSpan(buf));
      return H::combine_contiguous(std::move(h), serialized.data(),
                                   serialized.size());
    }
    HashBuffer buf;
    HashingOutputStream<H> hasher(&buf, &h);
    SerializeProtoTo(hp.pb_, &hasher);
    return std::move(hasher).finish();
  }

 private:
  const google::protobuf::MessageLite& pb_;
  const size_t size_;
};

}  // namespace

size_t pb_hash::operator()(const google::protobuf::MessageLite& pb) const {
  HashableProto hp(pb);
  return absl::Hash<HashableProto>{}(hp);
}

namespace {

// BufferedSerializedProto holds a serialized protocol message with an extra
// "buffer" of contiguous bytes prior to the serialization.  This allows us to
// use the buffer as "scratch space" before comparing bytes.  As bytes are
// compared, we advance through the serialized proto, giving us increasingly
// more bytes to use for comparison.
class BufferedSerializedProto {
 public:
  BufferedSerializedProto(const google::protobuf::MessageLite& pb,
                          size_t pb_size)
      : bytes_(gtl::MakeUniqueArrayForOverwrite<char>(kInitialBuf + pb_size)) {
    absl::Span<char> dest = absl::MakeSpan(bytes_).subspan(kInitialBuf);
    ArrayOutputStream to_bytes(dest.data(), static_cast<int>(dest.size()));
    SerializeProtoTo(pb, &to_bytes);
  }

  BufferedSerializedProto(const BufferedSerializedProto&) = delete;
  BufferedSerializedProto& operator=(const BufferedSerializedProto&) = delete;

  // Returns a view of the serialized message bytes.
  absl::string_view serialized() const {
    const absl::Span<const char> serialized =
        absl::MakeConstSpan(bytes_).subspan(kInitialBuf);
    return absl::string_view(serialized.begin(), serialized.end());
  }

  // Returns the writable buffer area prior to the remaining serialized bytes.
  absl::Span<char> ScratchBuffer(size_t compared_bytes) {
    return absl::MakeSpan(bytes_).first(kInitialBuf + compared_bytes);
  }

 private:
  static constexpr size_t kInitialBuf = 512;

  // BufferedSerializedProto is only constructed for messages >
  // kInlineBufferCapacity (512 B), so kInitialBuf + pb_size always exceeds
  // 1024 B; allocate directly on the heap without inline storage.
  gtl::UniqueArray<char> bytes_;
};

// Comparison target backed by an existing serialized string_view and a
// stack-allocated scratch buffer (zero heap allocations).
class SerializedViewTarget {
 public:
  explicit SerializedViewTarget(
      absl::string_view serialized ABSL_ATTRIBUTE_LIFETIME_BOUND)
      : serialized_(serialized) {}

  SerializedViewTarget(const SerializedViewTarget&) = delete;
  SerializedViewTarget& operator=(const SerializedViewTarget&) = delete;

  absl::string_view serialized() const { return serialized_; }

  absl::Span<char> ScratchBuffer(size_t /*compared_bytes*/) {
    return absl::MakeSpan(scratch_);
  }

 private:
  static constexpr size_t kScratchBufferSize = 1024;
  std::array<char, kScratchBufferSize> scratch_;
  absl::string_view serialized_;
};

// Compares a serialized message stream against a target's serialized bytes
// using the target's scratch buffer.
template <typename Target>
class ComparingOutputStream final : public ZeroCopyOutputStream {
 public:
  explicit ComparingOutputStream(Target* target ABSL_ATTRIBUTE_LIFETIME_BOUND)
      : target_(target),
        total_size_(target->serialized().size()),
        remaining_(target->serialized()) {}

  // REQUIRES: pb.ByteSizeLong() == target->serialized().size().
  bool Equals(const google::protobuf::MessageLite& pb) {
    // ZeroCopyOutputStream has no Flush/Close API, so SerializeProtoTo doesn't
    // know whether the last operation succeeded; we may still have outstanding
    // bytes to compare when it returns.
    return SerializeProtoTo(pb, this) && CompareOutstanding() &&
           remaining_.empty();
  }

 private:
  // We don't need access to any of these overridden methods in this file
  // directly, so there's no reason to make them public.
  bool Next(void** data, int* size) override {
    if (!CompareOutstanding()) {
      return false;
    }
    const absl::Span<char> scratch = target_->ScratchBuffer(compared_bytes());
    const size_t chunk_size = std::min(
        scratch.size(), static_cast<size_t>(std::numeric_limits<int>::max()));
    *data = scratch.data();
    *size = static_cast<int>(chunk_size);
    outstanding_ = chunk_size;
    return true;
  }

  void BackUp(int count) override {
    DCHECK_GE(count, 0);
    DCHECK_LE(static_cast<size_t>(count), outstanding_);
    outstanding_ -= static_cast<size_t>(count);
  }

  int64_t ByteCount() const override {
    return static_cast<int64_t>(compared_bytes());
  }

  bool WriteAliasedRaw(const void* void_data, int size) override {
    if (size < 0) {
      return false;
    }
    return CompareOutstanding() &&
           absl::ConsumePrefix(
               &remaining_,
               absl::string_view(static_cast<const char*>(void_data),
                                 static_cast<size_t>(size)));
  }

  bool AllowsAliasing() const override { return true; }

  bool WriteCord(const absl::Cord& cord) override {
    if (!CompareOutstanding()) {
      return false;
    }
    if (cord != remaining_.substr(0, cord.size())) {
      return false;
    }
    remaining_.remove_prefix(cord.size());
    return true;
  }

  size_t compared_bytes() const { return total_size_ - remaining_.size(); }

  // Compares outstanding bytes, if any.
  bool CompareOutstanding() {
    if (outstanding_ == 0) {
      return true;
    }
    const size_t n = outstanding_;
    outstanding_ = 0;
    const absl::Span<const char> written =
        target_->ScratchBuffer(compared_bytes()).first(n);
    return absl::ConsumePrefix(
        &remaining_, absl::string_view(written.begin(), written.end()));
  }

  Target* const target_;
  size_t total_size_;
  absl::string_view remaining_;
  // The number of bytes outstanding (i.e., handed out via Next()).
  size_t outstanding_ = 0;
};

}  // namespace

bool pb_equals::operator()(const google::protobuf::MessageLite& x,
                           const google::protobuf::MessageLite& y) const {
  const size_t size = x.ByteSizeLong();
  if (size != y.ByteSizeLong()) {
    return false;
  }
  if (size == 0) {
    return true;
  }
  if (size <= kInlineBufferCapacity) {
    std::array<char, kInlineBufferSize> buf_x;
    std::array<char, kInlineBufferSize> buf_y;
    const absl::Span<const char> x_bytes =
        SerializeDeterministicallyToFlatBuffer(x, size, absl::MakeSpan(buf_x));
    const absl::Span<const char> y_bytes =
        SerializeDeterministicallyToFlatBuffer(y, size, absl::MakeSpan(buf_y));
    return gtl::c_memcmp(x_bytes, y_bytes) == 0;
  }
  BufferedSerializedProto target(x, size);
  ComparingOutputStream<BufferedSerializedProto> comparer(&target);
  return comparer.Equals(y);
}

namespace internal_message_hasher {

bool DeterministicSerializationEq(const google::protobuf::MessageLite& pb,
                                  absl::string_view serialized) {
  const size_t size = pb.ByteSizeLong();
  if (size != serialized.size()) {
    return false;
  }
  if (size == 0) {
    return true;
  }
  if (size <= kInlineBufferCapacity) {
    std::array<char, kInlineBufferSize> buf;
    const absl::Span<const char> serialized_pb =
        SerializeDeterministicallyToFlatBuffer(pb, size, absl::MakeSpan(buf));
    return gtl::c_memcmp(serialized_pb, serialized) == 0;
  }
  SerializedViewTarget target(serialized);
  ComparingOutputStream<SerializedViewTarget> comparer(&target);
  return comparer.Equals(pb);
}

}  // namespace internal_message_hasher

}  // namespace gtl
