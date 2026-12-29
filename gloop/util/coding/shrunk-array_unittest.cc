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

#include "gloop/util/coding/shrunk-array.h"

#include <stdlib.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/types/span.h"
#include "benchmark/benchmark.h"
#include "gloop/thread/thread.h"
#include "gloop/thread/thread_options.h"
#include "gloop/util/endian/endian.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

// GenericReader: This is a pure interface for adapter classes.  We want to
// test both ShrunkArray::Reader and ShrunkArray::UnalignedLittleEndianReader
// using the same unit tests but they have slightly different APIs.

namespace {

class GenericReader {
 public:
  GenericReader() = default;
  virtual ~GenericReader() = default;

  virtual void Bind(const void* shrunk_array, const uint64_t decode_key[2]) = 0;
  // Unlike ShrunkArray::Reader::Bind1(), this Bind1() requires that
  // decode_key[1] exists (but it still has no effect).
  virtual void Bind1(const void* shrunk_array,
                     const uint64_t decode_key[2]) = 0;
  virtual uint64_t Get(size_t position) = 0;
  virtual uint64_t Get(const void* shrunk_array, const uint64_t decode_key[2],
                       size_t position) = 0;
  virtual uint64_t SharedGet(size_t position) const = 0;
};

// Adapter implementation shared by ShrunkArray::Reader &
// ShrunkArray::UnalignedLittleEndianReaderAdapter.

template <class Reader, bool unaligned_little_endian, typename PointerType>
class ReaderAdapterImpl : public GenericReader {
 public:
  // Take ownership.
  explicit ReaderAdapterImpl(Reader* reader) : reader_(reader) {}

  // This type is neither copyable nor movable.
  ReaderAdapterImpl(const ReaderAdapterImpl&) = delete;
  ReaderAdapterImpl& operator=(const ReaderAdapterImpl&) = delete;
  ~ReaderAdapterImpl() override { delete reader_; }
  void Bind(const void* shrunk_array, const uint64_t decode_key[2]) override {
    reader_->Bind(reinterpret_cast<PointerType>(shrunk_array),
                  SetupKey(decode_key));
  }
  void Bind1(const void* shrunk_array, const uint64_t decode_key[2]) override {
    reader_->Bind1(reinterpret_cast<PointerType>(shrunk_array),
                   SetupKey(decode_key));
  }
  uint64_t Get(size_t position) override { return reader_->Get(position); }
  uint64_t Get(const void* shrunk_array, const uint64_t decode_key[2],
               size_t position) override {
    return reader_->Get(reinterpret_cast<PointerType>(shrunk_array),
                        SetupKey(decode_key), position);
  }
  uint64_t SharedGet(size_t position) const override {
    return reader_->SharedGet(position);
    // If we call Get() here instead, we can see the SharedGet test fail.
  }

 private:
  // Returns decode_key or a misaligned byte-swapped copy in buffer_.
  PointerType SetupKey(const uint64_t decode_key[2]) {
    if (unaligned_little_endian) {
      char* data = reinterpret_cast<char*>(buffer_) + 1;
      LittleEndian::Store64(data, decode_key[0]);
      LittleEndian::Store64(data + sizeof(uint64_t), decode_key[1]);
      return reinterpret_cast<PointerType>(data);
    } else {
      return reinterpret_cast<PointerType>(decode_key);
    }
  }

  Reader* reader_;
  uint64_t buffer_[3];
};

typedef ReaderAdapterImpl<ShrunkArray::Reader, false, const uint64_t*>
    ReaderAdapter;
typedef ReaderAdapterImpl<ShrunkArray::UnalignedLittleEndianReader, true,
                          const void*>
    UnalignedLittleEndianReaderAdapter;

class ShrunkArrayTest : public testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    unaligned_little_endian_ = GetParam();
    shrunk_array_ = nullptr;
    reader_ = NewReader();
  }

  void TearDown() override {
    Delete(shrunk_array_);
    delete reader_;
  }

  GenericReader* NewReader() {
    if (unaligned_little_endian_) {
      return new UnalignedLittleEndianReaderAdapter(
          ShrunkArray::UnalignedLittleEndianReader::New());
    } else {
      return new ReaderAdapter(ShrunkArray::Reader::New());
    }
  }

  const void* Copy(absl::Span<const uint64_t> uint64_vector) {
    if (!unaligned_little_endian_) {
      return ShrunkArray::Copy(uint64_vector);
    }
    uint64_t* buffer = new uint64_t[uint64_vector.size() + 1];
    char* data = reinterpret_cast<char*>(buffer) + 1;
    for (size_t i = 0; i < uint64_vector.size(); ++i) {
      LittleEndian::Store64(data + i * sizeof(uint64_t), uint64_vector[i]);
    }
    return data;
  }

  void Delete(const void* copied_vector) {
    if (copied_vector != nullptr) {
      const char* data = reinterpret_cast<const char*>(copied_vector);
      if (unaligned_little_endian_) --data;
      delete[] reinterpret_cast<const uint64_t*>(data);
    }
  }

  void CopyAndBind(int out_size) {
    EXPECT_EQ(out_size, shrunk_vector_.size());
    Delete(shrunk_array_);
    shrunk_array_ = Copy(shrunk_vector_);
    reader_->Bind(shrunk_array_, decode_key_);
  }

  absl::Status ValidateCurrent(const void* shrunk_array, size_t num_words,
                               const uint64_t decode_key[2],
                               std::optional<size_t> raw_size = std::nullopt) {
    if (!unaligned_little_endian_) {
      return ShrunkArray::Validate(
          absl::MakeConstSpan(reinterpret_cast<const uint64_t*>(shrunk_array),
                              num_words),
          absl::MakeConstSpan(decode_key, 2), raw_size);
    }
    // Misalign the key buffer by 1 byte to exercise unaligned reads.
    char key_buf[2 * sizeof(uint64_t) + 1];
    LittleEndian::Store64(key_buf + 1, decode_key[0]);
    LittleEndian::Store64(key_buf + 1 + sizeof(uint64_t), decode_key[1]);
    return ShrunkArray::ValidateUnalignedLittleEndian(
        absl::MakeConstSpan(reinterpret_cast<const char*>(shrunk_array),
                            num_words * sizeof(uint64_t)),
        absl::MakeConstSpan(key_buf + 1, 2 * sizeof(uint64_t)), raw_size);
  }

  absl::Status Validate1Current(const void* shrunk_array, size_t num_words,
                                uint64_t decode_key0,
                                std::optional<size_t> raw_size = std::nullopt) {
    if (!unaligned_little_endian_) {
      const uint64_t key[1] = {decode_key0};
      return ShrunkArray::Validate1(
          absl::MakeConstSpan(reinterpret_cast<const uint64_t*>(shrunk_array),
                              num_words),
          key, raw_size);
    }
    char key_buf[sizeof(uint64_t) + 1];
    LittleEndian::Store64(key_buf + 1, decode_key0);
    return ShrunkArray::ValidateUnalignedLittleEndian1(
        absl::MakeConstSpan(reinterpret_cast<const char*>(shrunk_array),
                            num_words * sizeof(uint64_t)),
        absl::MakeConstSpan(key_buf + 1, sizeof(uint64_t)), raw_size);
  }

  absl::Status ValidateVec(absl::Span<const uint64_t> vec,
                           const uint64_t decode_key[2],
                           std::optional<size_t> raw_size = std::nullopt) {
    const void* arr = Copy(vec);
    absl::Status status =
        ValidateCurrent(arr, vec.size(), decode_key, raw_size);
    Delete(arr);
    return status;
  }

  absl::Status Validate1Vec(absl::Span<const uint64_t> vec,
                            uint64_t decode_key0,
                            std::optional<size_t> raw_size = std::nullopt) {
    const void* arr = Copy(vec);
    absl::Status status =
        Validate1Current(arr, vec.size(), decode_key0, raw_size);
    Delete(arr);
    return status;
  }

  void BindVec(absl::Span<const uint64_t> vec, const uint64_t decode_key[2]) {
    Delete(shrunk_array_);
    shrunk_array_ = Copy(vec);
    reader_->Bind(shrunk_array_, decode_key);
  }

  // When verifying the shrunk array, we read it both backwards and
  // forwards to exercise both the serial and non-serial code paths.

  void ShrinkAndVerify(const uint64_t* in, int in_size, int out_size) {
    ShrunkArray::Write(in, in_size, 3, decode_key_, &shrunk_vector_);
    CopyAndBind(out_size);
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_),
                absl_testing::IsOk());
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_, in_size),
                absl_testing::IsOk());
    for (int i = -in_size + 1; i < in_size; ++i) {
      EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
    }
  }

  void ShrinkAndVerify(const uint32_t* in, int in_size, int out_size) {
    ShrunkArray::Write(in, in_size, 3, decode_key_, &shrunk_vector_);
    CopyAndBind(out_size);
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_),
                absl_testing::IsOk());
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_, in_size),
                absl_testing::IsOk());
    for (int i = -in_size + 1; i < in_size; ++i) {
      EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
    }
  }

  void ShrinkAndVerify(const uint16_t* in, int in_size, int out_size) {
    ShrunkArray::Write(in, in_size, 3, decode_key_, &shrunk_vector_);
    CopyAndBind(out_size);
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_),
                absl_testing::IsOk());
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_, in_size),
                absl_testing::IsOk());
    for (int i = -in_size + 1; i < in_size; ++i) {
      EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
    }
  }

  void ShrinkAndVerify(const uint8_t* in, int in_size, int out_size) {
    ShrunkArray::Write(in, in_size, 3, decode_key_, &shrunk_vector_);
    CopyAndBind(out_size);
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_),
                absl_testing::IsOk());
    EXPECT_THAT(ValidateCurrent(shrunk_array_, out_size, decode_key_, in_size),
                absl_testing::IsOk());
    for (int i = -in_size + 1; i < in_size; ++i) {
      EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
    }
  }

  bool unaligned_little_endian_;
  uint64_t decode_key_[2];
  std::vector<uint64_t> shrunk_vector_;
  const void* shrunk_array_;
  GenericReader* reader_;
};

TEST_P(ShrunkArrayTest, Empty) {
  const int in_size = 0, out_size = 0;
  const uint64_t* const in = nullptr;
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, OneZero) {
  const int in_size = 1, out_size = 0;
  const uint8_t in[in_size] = {0};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, OneNonzero) {
  const int in_size = 1, out_size = 1;
  uint32_t in[in_size] = {99999};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, MaxSpan) {
  const int in_size = 2, out_size = 2;
  uint64_t in[in_size] = {0, 0xFFFFFFFFFFFFFFFFll};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, TwoPositionsTwoWidths) {
  const int in_size = 2, out_size = 1;
  uint32_t in[in_size] = {3999777000u, 5};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, TwoPositionsOneWidth) {
  const int in_size = 2, out_size = 1;
  uint32_t in[in_size] = {999777, 999555};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, TwoPositionsOneValue) {
  const int in_size = 2, out_size = 1;
  uint16_t in[in_size] = {9999, 9999};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, NoRepetitionOneWidth) {
  const int in_size = 30, out_size = 7;
  uint16_t in[30] = {5000, 5001, 5002, 5003, 5004, 5005, 5006, 5007,
                     5008, 5009, 5010, 5011, 5012, 5013, 5014, 5015,
                     5016, 5017, 5018, 5019, 5020, 5021, 5022, 5023,
                     5024, 5025, 5026, 5027, 5028, 5029};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, NoRepetitionTwoWidths) {
  const int in_size = 30, out_size = 12;
  uint32_t in[30] = {100,       101,       102,       103,       104,
                     105,       106,       107,       108,       109,
                     110,       111,       112,       113,       114,
                     999777000, 999777001, 999777002, 999777003, 999777004,
                     999777005, 999777006, 999777007, 999777008, 999777009,
                     999777010, 999777011, 999777012, 999777013, 999777014};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, NoRepetitionFourWidths) {
  const int in_size = 32, out_size = 12;
  uint64_t in[in_size] = {0,
                          1,
                          2,
                          3,
                          4,
                          5,
                          6,
                          7,
                          1000,
                          1001,
                          1002,
                          1003,
                          1004,
                          1005,
                          1006,
                          1007,
                          999000,
                          999001,
                          999002,
                          999003,
                          999004,
                          999005,
                          999006,
                          999007,
                          999777555000ull,
                          999777555001ull,
                          999777555002ull,
                          999777555003ull,
                          999777555004ull,
                          999777555005ull,
                          999777555006ull,
                          999777555007ull};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, ManyUniqueOneRepeatedOneWidth) {
  const int in_size = 48, out_size = 14;
  uint32_t in[in_size] = {
      444000, 444001, 444002, 444003, 444004, 444005, 444006, 444007,
      444008, 444009, 444010, 444011, 444012, 444013, 444014, 444015,
      444016, 444017, 444018, 444019, 444020, 444021, 444022, 444023,
      444024, 444025, 444026, 444027, 444028, 444029, 444030, 444031,
      499999, 499999, 499999, 499999, 499999, 499999, 499999, 499999,
      499999, 499999, 499999, 499999, 499999, 499999, 499999, 499999};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, ManyUniqueFourRepeatedFourWidths) {
  const int in_size = 63, out_size = 20;
  uint64_t in[in_size] = {
      50,
      50,
      50,
      50,
      50,
      50,
      50,
      50,
      51,
      52,
      53,
      54,
      55,
      56,
      57,
      58,

      555000,
      555000,
      555000,
      555000,
      555000,
      555000,
      555000,
      555000,
      555001,
      555002,
      555003,
      555004,
      555005,
      555006,
      555007,
      555008,

      555444000ull,
      555444000ull,
      555444000ull,
      555444000ull,
      555444000ull,
      555444000ull,
      555444000ull,
      555444000ull,
      555444001ull,
      555444002ull,
      555444003ull,
      555444004ull,
      555444005ull,
      555444006ull,
      555444007ull,
      555444008ull,

      555444333000ull,
      555444333000ull,
      555444333000ull,
      555444333000ull,
      555444333000ull,
      555444333000ull,
      555444333000ull,
      555444333001ull,
      555444333002ull,
      555444333003ull,
      555444333004ull,
      555444333005ull,
      555444333006ull,
      555444333007ull,
      555444333008ull,
  };
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, NoneUniqueOneFrequentOneWidth) {
  const int in_size = 40, out_size = 9;
  uint32_t in[in_size] = {
      444000, 444001, 444002, 444003, 444004, 444005, 444006, 444007,
      444008, 444009, 444010, 444011, 444012, 444013, 444014, 444015,
      444000, 444001, 444002, 444003, 444004, 444005, 444006, 444007,
      444008, 444009, 444010, 444011, 444012, 444013, 444014, 444015,
      499999, 499999, 499999, 499999, 499999, 499999, 499999, 499999};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, NoneUniqueOneVeryFrequentOneWidth) {
  const int in_size = 56, out_size = 10;
  uint32_t in[in_size] = {
      444000, 444001, 444002, 444003, 444004, 444005, 444006, 444007,
      444008, 444009, 444010, 444011, 444012, 444013, 444014, 444015,
      444000, 444001, 444002, 444003, 444004, 444005, 444006, 444007,
      444008, 444009, 444010, 444011, 444012, 444013, 444014, 444015,
      499999, 499999, 499999, 499999, 499999, 499999, 499999, 499999,
      499999, 499999, 499999, 499999, 499999, 499999, 499999, 499999,
      499999, 499999, 499999, 499999, 499999, 499999, 499999, 499999};
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, FourFreqsFourWidthsA) {
  // Every <freq, width> pair occupies 32 positions, except when freq is
  // 128, in which case we use only the smallest width.

  // Use frequencies spread far apart: 2, 8, 32, 128.  This will cause
  // the savings from using multiple profiles to exceed the cost.
  const int in_size = 512, out_size = 72;
  uint32_t in[in_size] = {
      128,       128,       129,       129,       130,       130,
      131,       131,       132,       132,       133,       133,
      134,       134,       135,       135,       136,       136,
      137,       137,       138,       138,       139,       139,
      140,       140,       141,       141,       142,       142,
      143,       143,

      22144,     22144,     22145,     22145,     22146,     22146,
      22147,     22147,     22148,     22148,     22149,     22149,
      22150,     22150,     22151,     22151,     22152,     22152,
      22153,     22153,     22154,     22154,     22155,     22155,
      22156,     22156,     22157,     22157,     22158,     22158,
      22159,     22159,

      2777160,   2777160,   2777161,   2777161,   2777162,   2777162,
      2777163,   2777163,   2777164,   2777164,   2777165,   2777165,
      2777166,   2777166,   2777167,   2777167,   2777168,   2777168,
      2777169,   2777169,   2777170,   2777170,   2777171,   2777171,
      2777172,   2777172,   2777173,   2777173,   2777174,   2777174,
      2777175,   2777175,

      444777176, 444777176, 444777177, 444777177, 444777178, 444777178,
      444777179, 444777179, 444777180, 444777180, 444777181, 444777181,
      444777182, 444777182, 444777183, 444777183, 444777184, 444777184,
      444777185, 444777185, 444777186, 444777186, 444777187, 444777187,
      444777188, 444777188, 444777189, 444777189, 444777190, 444777190,
      444777191, 444777191,

      224,       224,       224,       224,       224,       224,
      224,       224,       225,       225,       225,       225,
      225,       225,       225,       225,       226,       226,
      226,       226,       226,       226,       226,       226,
      227,       227,       227,       227,       227,       227,
      227,       227,

      22228,     22228,     22228,     22228,     22228,     22228,
      22228,     22228,     22229,     22229,     22229,     22229,
      22229,     22229,     22229,     22229,     22230,     22230,
      22230,     22230,     22230,     22230,     22230,     22230,
      22231,     22231,     22231,     22231,     22231,     22231,
      22231,     22231,

      2777232,   2777232,   2777232,   2777232,   2777232,   2777232,
      2777232,   2777232,   2777233,   2777233,   2777233,   2777233,
      2777233,   2777233,   2777233,   2777233,   2777234,   2777234,
      2777234,   2777234,   2777234,   2777234,   2777234,   2777234,
      2777235,   2777235,   2777235,   2777235,   2777235,   2777235,
      2777235,   2777235,

      444777236, 444777236, 444777236, 444777236, 444777236, 444777236,
      444777236, 444777236, 444777237, 444777237, 444777237, 444777237,
      444777237, 444777237, 444777237, 444777237, 444777238, 444777238,
      444777238, 444777238, 444777238, 444777238, 444777238, 444777238,
      444777239, 444777239, 444777239, 444777239, 444777239, 444777239,
      444777239, 444777239,

      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,

      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,

      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,

      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,
  };
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, FourFreqsFourWidthsB) {
  // Like the previous test, but now use frequencies closer together:
  // 4, 8, 16, 32.  This will cause the cost of multiple profiles to
  // exceed the savings.
  const int in_size = 512, out_size = 66;
  uint32_t in[in_size] = {
      192,       192,       192,       192,       193,       193,
      193,       193,       194,       194,       194,       194,
      195,       195,       195,       195,       196,       196,
      196,       196,       197,       197,       197,       197,
      198,       198,       198,       198,       199,       199,
      199,       199,

      22200,     22200,     22200,     22200,     22201,     22201,
      22201,     22201,     22202,     22202,     22202,     22202,
      22203,     22203,     22203,     22203,     22204,     22204,
      22204,     22204,     22205,     22205,     22205,     22205,
      22206,     22206,     22206,     22206,     22207,     22207,
      22207,     22207,

      2777208,   2777208,   2777208,   2777208,   2777209,   2777209,
      2777209,   2777209,   2777210,   2777210,   2777210,   2777210,
      2777211,   2777211,   2777211,   2777211,   2777212,   2777212,
      2777212,   2777212,   2777213,   2777213,   2777213,   2777213,
      2777214,   2777214,   2777214,   2777214,   2777215,   2777215,
      2777215,   2777215,

      444777216, 444777216, 444777216, 444777216, 444777217, 444777217,
      444777217, 444777217, 444777218, 444777218, 444777218, 444777218,
      444777219, 444777219, 444777219, 444777219, 444777220, 444777220,
      444777220, 444777220, 444777221, 444777221, 444777221, 444777221,
      444777222, 444777222, 444777222, 444777222, 444777223, 444777223,
      444777223, 444777223,

      224,       224,       224,       224,       224,       224,
      224,       224,       225,       225,       225,       225,
      225,       225,       225,       225,       226,       226,
      226,       226,       226,       226,       226,       226,
      227,       227,       227,       227,       227,       227,
      227,       227,

      22228,     22228,     22228,     22228,     22228,     22228,
      22228,     22228,     22229,     22229,     22229,     22229,
      22229,     22229,     22229,     22229,     22230,     22230,
      22230,     22230,     22230,     22230,     22230,     22230,
      22231,     22231,     22231,     22231,     22231,     22231,
      22231,     22231,

      2777232,   2777232,   2777232,   2777232,   2777232,   2777232,
      2777232,   2777232,   2777233,   2777233,   2777233,   2777233,
      2777233,   2777233,   2777233,   2777233,   2777234,   2777234,
      2777234,   2777234,   2777234,   2777234,   2777234,   2777234,
      2777235,   2777235,   2777235,   2777235,   2777235,   2777235,
      2777235,   2777235,

      444777236, 444777236, 444777236, 444777236, 444777236, 444777236,
      444777236, 444777236, 444777237, 444777237, 444777237, 444777237,
      444777237, 444777237, 444777237, 444777237, 444777238, 444777238,
      444777238, 444777238, 444777238, 444777238, 444777238, 444777238,
      444777239, 444777239, 444777239, 444777239, 444777239, 444777239,
      444777239, 444777239,

      240,       240,       240,       240,       240,       240,
      240,       240,       240,       240,       240,       240,
      240,       240,       240,       240,       241,       241,
      241,       241,       241,       241,       241,       241,
      241,       241,       241,       241,       241,       241,
      241,       241,

      22242,     22242,     22242,     22242,     22242,     22242,
      22242,     22242,     22242,     22242,     22242,     22242,
      22242,     22242,     22242,     22242,     22243,     22243,
      22243,     22243,     22243,     22243,     22243,     22243,
      22243,     22243,     22243,     22243,     22243,     22243,
      22243,     22243,

      2777244,   2777244,   2777244,   2777244,   2777244,   2777244,
      2777244,   2777244,   2777244,   2777244,   2777244,   2777244,
      2777244,   2777244,   2777244,   2777244,   2777245,   2777245,
      2777245,   2777245,   2777245,   2777245,   2777245,   2777245,
      2777245,   2777245,   2777245,   2777245,   2777245,   2777245,
      2777245,   2777245,

      444777246, 444777246, 444777246, 444777246, 444777246, 444777246,
      444777246, 444777246, 444777246, 444777246, 444777246, 444777246,
      444777246, 444777246, 444777246, 444777246, 444777247, 444777247,
      444777247, 444777247, 444777247, 444777247, 444777247, 444777247,
      444777247, 444777247, 444777247, 444777247, 444777247, 444777247,
      444777247, 444777247,

      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,

      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,

      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,

      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251,
  };
  ShrinkAndVerify(in, in_size, out_size);
}

// The script that generated the data for the previous two tests:
/*
#!/bin/sh

awk -v freq=$1 'BEGIN {
  prefix[0] = ""
  prefix[1] = "22"
  prefix[2] = "2777"
  prefix[3] = "444777"
  v = 256 - 256/freq

  for (w = 0;  w < 4;  ++w) {
    for (i = 0;  i < 32;  ++i) {
      if (i % 8 == 0 || (w == 3 && i % 4 == 0)) printf("\n   ")
      printf(" %s%d,", prefix[w], v)
      if ((i+1) % freq == 0) ++v
    }
    print
  }
}'
*/

TEST_P(ShrunkArrayTest, ManySmallManyRepeatedManyUniqueThreeWidths) {
  const int in_size = 230, out_size = 63;
  uint32_t in[in_size] = {
      0,         1,         2,         3,         4,         5,
      6,         7,         8,         9,         10,        11,
      12,        13,        14,        15,        16,        17,
      18,        19,        20,        21,        22,        23,
      24,        25,        26,        27,        28,        29,

      0,         1,         2,         3,         4,         5,
      6,         7,         8,         9,         10,        11,
      12,        13,        14,        15,        16,        17,
      18,        19,        20,        21,        22,        23,
      24,        25,        26,        27,        28,        29,

      99000,     99001,     99002,     99003,     99004,     99005,
      99006,     99007,     99008,     99009,     99010,     99011,
      99012,     99013,     99014,     99015,     99016,     99017,
      99018,     99019,     99020,     99021,     99022,     99023,
      99024,     99025,     99026,     99027,     99028,     99029,
      99030,     99031,     99032,     99033,     99034,     99035,
      99036,     99037,     99038,     99039,     99040,     99041,
      99042,     99043,     99044,     99045,     99046,     99047,
      99048,     99049,

      999777000, 999777001, 999777002, 999777003, 999777004, 999777005,
      999777006, 999777007, 999777008, 999777009, 999777010, 999777011,
      999777012, 999777013, 999777014, 999777015, 999777016, 999777017,
      999777018, 999777019,

      77000,     77001,     77002,     77003,     77004,     77005,
      77006,     77007,     77008,     77009,     77010,     77011,
      77012,     77013,     77014,     77015,     77016,     77017,
      77018,     77019,     77020,     77021,     77022,     77023,
      77024,     77025,     77026,     77027,     77028,     77029,
      77030,     77031,     77032,     77033,     77034,     77035,
      77036,     77037,     77038,     77039,     77040,     77041,
      77042,     77043,     77044,     77045,     77046,     77047,
      77048,     77049,

      77000,     77001,     77002,     77003,     77004,     77005,
      77006,     77007,     77008,     77009,     77010,     77011,
      77012,     77013,     77014,     77015,     77016,     77017,
      77018,     77019,     77020,     77021,     77022,     77023,
      77024,     77025,     77026,     77027,     77028,     77029,
      77030,     77031,     77032,     77033,     77034,     77035,
      77036,     77037,     77038,     77039,     77040,     77041,
      77042,     77043,     77044,     77045,     77046,     77047,
      77048,     77049,
  };

  // The optimal solution would be one lexicon of 50 17-bit entries:
  //
  // bits_lex = 50*17 = 850
  // bits_main = 60*5 + 50*17 + 20*30 + 100*6 = 2350
  // (sum = 3200)
  //
  // Unfortunately the lexicon must be filled in order of frequency,
  // breaking ties in favor of smaller values, so it won't consider a
  // lexicon of just the 17-bit repeated values.  It should consider a
  // lexicon of 64 entries, of which 30 are small and 34 are 17-bit:
  //
  // bits_lex = 16*5 + 48*17 = 896
  // bits_main = 60*6 + 50*17 + 20*30 + 68*6 + 32*17 = 2762
  // (sum = 3658)
  //
  // It should also consider a lexicon containing all 80 repeated
  // values, but that's slightly worse:
  //
  // bits_lex = 20*5 + 60*17 = 1120
  // bits_main = 60*7 + 50*17 + 20*30 + 100*7 = 2570
  // (sum = 3690)
  //
  // But it turns out to be better to not use a lexicon at all:
  //
  // bits_lex = 0
  // bits_main = 32*4 + 28*5 + 50*17 + 20*30 + 100*17 = 3418
  // (sum = 3418)

  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, ManyRepeatedMostlyZeros) {
  const int in_size = 180, out_size = 15;
  uint16_t in[in_size] = {
      0, 0, 1000, 0, 0, 1001, 0, 0, 1002, 0, 0, 1003, 0, 0, 1004,
      0, 0, 1005, 0, 0, 1006, 0, 0, 1007, 0, 0, 1008, 0, 0, 1009,
      0, 0, 1010, 0, 0, 1011, 0, 0, 1012, 0, 0, 1013, 0, 0, 1014,
      0, 0, 1015, 0, 0, 1016, 0, 0, 1017, 0, 0, 1018, 0, 0, 1019,

      0, 0, 1000, 0, 0, 1001, 0, 0, 1002, 0, 0, 1003, 0, 0, 1004,
      0, 0, 1005, 0, 0, 1006, 0, 0, 1007, 0, 0, 1008, 0, 0, 1009,
      0, 0, 1010, 0, 0, 1011, 0, 0, 1012, 0, 0, 1013, 0, 0, 1014,
      0, 0, 1015, 0, 0, 1016, 0, 0, 1017, 0, 0, 1018, 0, 0, 1019,

      0, 0, 1000, 0, 0, 1001, 0, 0, 1002, 0, 0, 1003, 0, 0, 1004,
      0, 0, 1005, 0, 0, 1006, 0, 0, 1007, 0, 0, 1008, 0, 0, 1009,
      0, 0, 1010, 0, 0, 1011, 0, 0, 1012, 0, 0, 1013, 0, 0, 1014,
      0, 0, 1015, 0, 0, 1016, 0, 0, 1017, 0, 0, 1018, 0, 0, 1019,
  };
  ShrinkAndVerify(in, in_size, out_size);
}

TEST_P(ShrunkArrayTest, Rebind) {
  const int in1_size = 8, out1_size = 1;
  uint16_t in1[in1_size] = {0xFFFF, 42, 0, 999, 0, 0xFFFF, 999, 42};
  const int in2_size = 2, out2_size = 2;
  uint64_t in2[in2_size] = {0x0123456789ABCDEFll, 0xFEDCBA9876543210ll};

  std::vector<uint64_t> shrunk_vector1, shrunk_vector2;
  uint64_t decode_key1[2], decode_key2[2];

  ShrunkArray::Write(in1, in1_size, 3, decode_key1, &shrunk_vector1);
  EXPECT_EQ(out1_size, shrunk_vector1.size());
  const void* shrunk_array1 = Copy(shrunk_vector1);

  ShrunkArray::Write(in2, in2_size, 3, decode_key2, &shrunk_vector2);
  EXPECT_EQ(out2_size, shrunk_vector2.size());
  const void* shrunk_array2 = Copy(shrunk_vector2);

  reader_->Bind(shrunk_array1, decode_key1);
  for (int i = -in1_size + 1; i < in1_size; ++i) {
    EXPECT_EQ(in1[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  reader_->Bind(shrunk_array2, decode_key2);
  for (int i = -in2_size + 1; i < in2_size; ++i) {
    EXPECT_EQ(in2[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  reader_->Bind(shrunk_array1, decode_key1);
  for (int i = -in1_size + 1; i < in1_size; ++i) {
    EXPECT_EQ(in1[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  reader_->Bind(shrunk_array2, decode_key2);
  for (int i = -in2_size + 1; i < in2_size; ++i) {
    EXPECT_EQ(in2[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  EXPECT_EQ(in1[5], reader_->Get(shrunk_array1, decode_key1, 5));
  EXPECT_EQ(in2[1], reader_->Get(shrunk_array2, decode_key2, 1));
  EXPECT_EQ(in1[3], reader_->Get(shrunk_array1, decode_key1, 3));
  EXPECT_EQ(in2[0], reader_->Get(shrunk_array2, decode_key2, 0));

  Delete(shrunk_array1);
  Delete(shrunk_array2);
}

TEST_P(ShrunkArrayTest, SharedVector) {
  const int in1_size = 8, out1_size = 1;
  uint16_t in1[in1_size] = {0xFFFF, 42, 0, 999, 0, 0xFFFF, 999, 42};
  const int in2_size = 2, out2_size = 2;
  uint64_t in2[in2_size] = {0x0123456789ABCDEFll, 0xFEDCBA9876543210ll};

  uint64_t decode_key1[2], decode_key2[2];
  shrunk_vector_.push_back(0);
  ShrunkArray::Write(in1, in1_size, 3, decode_key1, &shrunk_vector_);
  shrunk_vector_.push_back(1);
  ShrunkArray::Write(in2, in2_size, 3, decode_key2, &shrunk_vector_);
  shrunk_vector_.push_back(2);
  EXPECT_EQ(out1_size + out2_size + 3, shrunk_vector_.size());
  Delete(shrunk_array_);
  shrunk_array_ = Copy(shrunk_vector_);
  EXPECT_THAT(
      ValidateCurrent(shrunk_array_, shrunk_vector_.size(), decode_key1),
      absl_testing::IsOk());
  EXPECT_THAT(ValidateCurrent(shrunk_array_, shrunk_vector_.size(), decode_key1,
                              in1_size),
              absl_testing::IsOk());
  EXPECT_THAT(
      ValidateCurrent(shrunk_array_, shrunk_vector_.size(), decode_key2),
      absl_testing::IsOk());
  EXPECT_THAT(ValidateCurrent(shrunk_array_, shrunk_vector_.size(), decode_key2,
                              in2_size),
              absl_testing::IsOk());
  reader_->Bind(shrunk_array_, decode_key1);
  for (int i = -in1_size + 1; i < in1_size; ++i) {
    EXPECT_EQ(in1[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  reader_->Bind(shrunk_array_, decode_key2);
  for (int i = -in2_size + 1; i < in2_size; ++i) {
    EXPECT_EQ(in2[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }
}

TEST_P(ShrunkArrayTest, Complexity) {
  const int in_size = 128;
  uint8_t in[in_size] = {
      64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79,
      64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79,

      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
  };

  shrunk_vector_.clear();
  ShrunkArray::Write(in, in_size, 3, decode_key_, &shrunk_vector_);
  EXPECT_EQ(9, shrunk_vector_.size());
  Delete(shrunk_array_);
  shrunk_array_ = Copy(shrunk_vector_);
  reader_->Bind(shrunk_array_, decode_key_);
  for (int i = -in_size + 1; i < in_size; ++i) {
    EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  // Save that reader for testing Bind1() below.
  GenericReader* saved_reader = reader_;
  reader_ = NewReader();

  shrunk_vector_.clear();
  ShrunkArray::Write(in, in_size, 2, decode_key_, &shrunk_vector_);
  EXPECT_EQ(12, shrunk_vector_.size());
  Delete(shrunk_array_);
  shrunk_array_ = Copy(shrunk_vector_);
  reader_->Bind(shrunk_array_, decode_key_);
  for (int i = -in_size + 1; i < in_size; ++i) {
    EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  shrunk_vector_.clear();
  ShrunkArray::Write(in, in_size, 1, decode_key_, &shrunk_vector_);
  EXPECT_EQ(14, shrunk_vector_.size());
  Delete(shrunk_array_);
  shrunk_array_ = Copy(shrunk_vector_);
  reader_->Bind(shrunk_array_, decode_key_);
  for (int i = -in_size + 1; i < in_size; ++i) {
    EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }

  // Test Bind1(), and try to distract it with remnants of the
  // complexity 3 reader, and with garbage in decode_key_[1], all of
  // which is supposed to be ignored.

  EXPECT_EQ(0, decode_key_[1]);
  decode_key_[1] = 0xDEADBEEFCAFEBABEll;
  saved_reader->Bind1(shrunk_array_, decode_key_);
  for (int i = -in_size + 1; i < in_size; ++i) {
    EXPECT_EQ(in[abs(i)], reader_->Get(abs(i))) << "i == " << i;
  }
  delete saved_reader;
}

TEST_P(ShrunkArrayTest, SharedGet) {
  // We copy the input data from the FourFreqsFourWidthsA test, because
  // we know it yields a shrunk array with multiple profiles, and hence
  // with an index, which is where the caching in Get() comes into play.
  const int in_size = 512, out_size = 72;
  uint32_t in[in_size] = {
      128,       128,       129,       129,       130,       130,
      131,       131,       132,       132,       133,       133,
      134,       134,       135,       135,       136,       136,
      137,       137,       138,       138,       139,       139,
      140,       140,       141,       141,       142,       142,
      143,       143,

      22144,     22144,     22145,     22145,     22146,     22146,
      22147,     22147,     22148,     22148,     22149,     22149,
      22150,     22150,     22151,     22151,     22152,     22152,
      22153,     22153,     22154,     22154,     22155,     22155,
      22156,     22156,     22157,     22157,     22158,     22158,
      22159,     22159,

      2777160,   2777160,   2777161,   2777161,   2777162,   2777162,
      2777163,   2777163,   2777164,   2777164,   2777165,   2777165,
      2777166,   2777166,   2777167,   2777167,   2777168,   2777168,
      2777169,   2777169,   2777170,   2777170,   2777171,   2777171,
      2777172,   2777172,   2777173,   2777173,   2777174,   2777174,
      2777175,   2777175,

      444777176, 444777176, 444777177, 444777177, 444777178, 444777178,
      444777179, 444777179, 444777180, 444777180, 444777181, 444777181,
      444777182, 444777182, 444777183, 444777183, 444777184, 444777184,
      444777185, 444777185, 444777186, 444777186, 444777187, 444777187,
      444777188, 444777188, 444777189, 444777189, 444777190, 444777190,
      444777191, 444777191,

      224,       224,       224,       224,       224,       224,
      224,       224,       225,       225,       225,       225,
      225,       225,       225,       225,       226,       226,
      226,       226,       226,       226,       226,       226,
      227,       227,       227,       227,       227,       227,
      227,       227,

      22228,     22228,     22228,     22228,     22228,     22228,
      22228,     22228,     22229,     22229,     22229,     22229,
      22229,     22229,     22229,     22229,     22230,     22230,
      22230,     22230,     22230,     22230,     22230,     22230,
      22231,     22231,     22231,     22231,     22231,     22231,
      22231,     22231,

      2777232,   2777232,   2777232,   2777232,   2777232,   2777232,
      2777232,   2777232,   2777233,   2777233,   2777233,   2777233,
      2777233,   2777233,   2777233,   2777233,   2777234,   2777234,
      2777234,   2777234,   2777234,   2777234,   2777234,   2777234,
      2777235,   2777235,   2777235,   2777235,   2777235,   2777235,
      2777235,   2777235,

      444777236, 444777236, 444777236, 444777236, 444777236, 444777236,
      444777236, 444777236, 444777237, 444777237, 444777237, 444777237,
      444777237, 444777237, 444777237, 444777237, 444777238, 444777238,
      444777238, 444777238, 444777238, 444777238, 444777238, 444777238,
      444777239, 444777239, 444777239, 444777239, 444777239, 444777239,
      444777239, 444777239,

      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,       248,       248,       248,       248,
      248,       248,

      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,     22249,     22249,     22249,     22249,
      22249,     22249,

      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,   2777250,   2777250,   2777250,   2777250,
      2777250,   2777250,

      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251, 444777251, 444777251, 444777251, 444777251,
      444777251, 444777251,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,

      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,       254,       254,       254,       254,
      254,       254,
  };

  ShrunkArray::Write(in, in_size, 3, decode_key_, &shrunk_vector_);
  CopyAndBind(out_size);

  class Verifier : public Thread {
   public:
    Verifier(const uint32_t* in, int in_size, const GenericReader* reader,
             bool* verified)
        : Thread(thread::Options().set_joinable(true), "ShrunkArrayVerifier"),
          in_(in),
          in_size_(in_size),
          reader_(reader),
          verified_(verified) {}

   protected:
    void Run() override {
      for (int j = 0; j < 1000; ++j) {
        for (int i = -in_size_ + 1; i < in_size_; ++i) {
          if (reader_->SharedGet(abs(i)) != in_[abs(i)]) {
            *verified_ = false;
            return;
          }
        }
      }
      *verified_ = true;
    }

   private:
    const uint32_t* const in_;
    const int in_size_;
    const GenericReader* const reader_;
    bool* const verified_;
  };

  const int kNumThreads = 10;
  bool verified[kNumThreads];
  Verifier* verifier[kNumThreads];
  for (int i = 0; i < kNumThreads; ++i) {
    verifier[i] = new Verifier(in, in_size, reader_, verified + i);
    verifier[i]->Start();
  }
  for (int i = 0; i < kNumThreads; ++i) {
    verifier[i]->Join();
    delete verifier[i];
    EXPECT_TRUE(verified[i]);
  }
}

TEST_P(ShrunkArrayTest, InvalidKeys) {
  // We need a dummy shrunk array to bind to.
  uint64_t dummy_array[1] = {0};

  // 1. width_main_[3] > 64 in Bind
  {
    uint64_t bad_key[2] = {65, 0};
    EXPECT_DEATH_IF_SUPPORTED(reader_->Bind(dummy_array, bad_key),
                              "width_main_");
  }

  // 2. width_main_[3] > 64 in Bind1
  {
    uint64_t bad_key[2] = {65, 0};
    EXPECT_DEATH_IF_SUPPORTED(reader_->Bind1(dummy_array, bad_key),
                              "width_main_");
  }

  // 3. index_present = true, but offset_lex_[0] not 64-bit aligned
  {
    uint64_t bad_key[2] = {1ULL << 13, 1ULL << 63};
    EXPECT_DEATH_IF_SUPPORTED(reader_->Bind(dummy_array, bad_key),
                              "offset_lex_");
  }

  // 4. Bind1 with non-zero lexicon width in dk0
  {
    uint64_t bad_key[2] = {1ULL << 7, 0};
    EXPECT_DEATH_IF_SUPPORTED(reader_->Bind1(dummy_array, bad_key), "dk0 >> 7");
  }
}

TEST_P(ShrunkArrayTest, ValidateValidArraysAllComplexitiesAndSizes) {
  // All-zero key and empty array.
  const uint64_t zero_key[2] = {0, 0};
  EXPECT_THAT(ValidateCurrent(nullptr, 0, zero_key), absl_testing::IsOk());
  EXPECT_THAT(ValidateCurrent(nullptr, 0, zero_key, 0), absl_testing::IsOk());
  EXPECT_THAT(ValidateCurrent(nullptr, 0, zero_key, 100), absl_testing::IsOk());
  EXPECT_THAT(Validate1Current(nullptr, 0, 0), absl_testing::IsOk());
  EXPECT_THAT(Validate1Current(nullptr, 0, 0, 100), absl_testing::IsOk());
  reader_->Bind(nullptr, zero_key);
  for (size_t i = 0; i < 10; ++i) {
    EXPECT_EQ(reader_->Get(i), 0);
    EXPECT_EQ(reader_->SharedGet(i), 0);
  }

  // All-zero array appended to a non-empty shared vector (offset_base ==
  // total_bits, zero main bits).
  {
    std::vector<uint64_t> vec = {0x123456789ABCDEF0ULL};
    const std::vector<uint32_t> zeros(16, 0);
    uint64_t key[2];
    ShrunkArray::Write(zeros.data(), zeros.size(), 3, key, &vec);
    EXPECT_THAT(ValidateVec(vec, key), absl_testing::IsOk());
    EXPECT_THAT(ValidateVec(vec, key, zeros.size()), absl_testing::IsOk());
    BindVec(vec, key);
    for (size_t i = 0; i < zeros.size(); ++i) {
      EXPECT_EQ(reader_->SharedGet(i), 0);
    }
  }

  // Two complexity-3 indexed+lexicon arrays sharing one shrunk_vector.
  {
    std::vector<uint32_t> raw1(300), raw2(300);
    for (uint32_t i = 0; i < 300; ++i) {
      if (i % 3 == 0) {
        raw1[i] = 400000000u + (i % 4);
        raw2[i] = 500000000u + (i % 4);
      } else if (i % 3 == 1) {
        raw1[i] = 100000u + i;
        raw2[i] = 200000u + i;
      } else {
        raw1[i] = raw2[i] = i % 4;
      }
    }
    std::vector<uint64_t> vec = {0xDEADBEEF12345678ULL};
    uint64_t key1[2], key2[2];
    ShrunkArray::Write(raw1.data(), raw1.size(), 3, key1, &vec);
    vec.push_back(0xCAFEBABE87654321ULL);
    ShrunkArray::Write(raw2.data(), raw2.size(), 3, key2, &vec);

    auto has_lexicon = [](uint64_t dk1) {
      return ((dk1 >> 7) & 0x7F) > 0 || ((dk1 >> 21) & 0x7F) > 0 ||
             ((dk1 >> 35) & 0x7F) > 0 || ((dk1 >> 42) & 0x7F) > 0;
    };
    ASSERT_NE(key1[1] >> 63, 0);
    ASSERT_NE(key2[1] >> 63, 0);
    ASSERT_TRUE(has_lexicon(key1[1]));
    ASSERT_TRUE(has_lexicon(key2[1]));

    for (const auto& [raw, key] :
         std::vector<std::pair<const std::vector<uint32_t>*, const uint64_t*>>{
             {&raw1, key1}, {&raw2, key2}}) {
      EXPECT_THAT(ValidateVec(vec, key), absl_testing::IsOk());
      EXPECT_THAT(ValidateVec(vec, key, raw->size()), absl_testing::IsOk());
      BindVec(vec, key);
      for (size_t i = 0; i < raw->size(); ++i) {
        EXPECT_EQ(reader_->SharedGet(i), (*raw)[i]);
      }
    }
  }

  // Complexities 1..3 across quarter and multi-block boundary sizes.
  for (size_t n :
       {0, 1, 2, 31, 32, 33, 63, 64, 65, 95, 96, 97, 127, 128, 129, 256, 300}) {
    std::vector<uint32_t> raw(n);
    for (size_t i = 0; i < n; ++i) {
      if (i % 7 == 0) {
        raw[i] = 1000000u + static_cast<uint32_t>(i);
      } else if (i % 3 == 0) {
        raw[i] = 42000u;
      } else {
        raw[i] = static_cast<uint32_t>(i % 5);
      }
    }
    for (int complexity = 1; complexity <= 3; ++complexity) {
      std::vector<uint64_t> vec;
      uint64_t key[2];
      ShrunkArray::Write(raw.data(), raw.size(), complexity, key, &vec);

      EXPECT_THAT(ValidateVec(vec, key), absl_testing::IsOk())
          << "n=" << n << " complexity=" << complexity;
      EXPECT_THAT(ValidateVec(vec, key, n), absl_testing::IsOk())
          << "n=" << n << " complexity=" << complexity;
      if (n > 0) {
        EXPECT_THAT(ValidateVec(vec, key, n / 2), absl_testing::IsOk());
      }
      if (complexity == 1) {
        EXPECT_THAT(Validate1Vec(vec, key[0]), absl_testing::IsOk());
        EXPECT_THAT(Validate1Vec(vec, key[0], n), absl_testing::IsOk());
      }

      BindVec(vec, key);
      for (size_t i = 0; i < n; ++i) {
        EXPECT_EQ(reader_->Get(i), raw[i]);
        EXPECT_EQ(reader_->SharedGet(i), raw[i]);
      }
      for (size_t i = n; i > 0; --i) {
        EXPECT_EQ(reader_->Get(i - 1), raw[i - 1]);
      }
    }
  }
}

TEST_P(ShrunkArrayTest, ValidateRejectsMalformedDecodeKeys) {
  const std::vector<uint64_t> buf(16, 0);
  const uint64_t kIdx = 1ULL << 63;
  const uint64_t kBase64 = 64ULL << 13;

  struct KeyCase {
    const char* name;
    uint64_t dk0;
    uint64_t dk1;
  };
  std::vector<KeyCase> cases = {
      {"main width 3 > 64", 65, 0},
      {"cumulative lexicon underflow", kBase64,
       kIdx | (2ULL << 0) | (10ULL << 7) | (2ULL << 14) | (10ULL << 21)},
      {"lexicon width 3 > 64", kBase64, 65ULL << 42},
      {"unaligned index base offset", 1ULL << 13, kIdx},
      {"wl4 non-zero when wl3 == 0", 0, 1ULL << 49},
      {"wl5 non-zero when wl3 == 0", 0, 1ULL << 55},
      {"wl6 non-zero when wl3 == 0", 1ULL << 7, 0},
      {"reserved bit 61", 0, 1ULL << 61},
      {"reserved bit 62", 0, 1ULL << 62},
      {"reserved bits 61..62", 0, 3ULL << 61},
      {"offset_lex3 < width_lex3", 5ULL << 13, 8ULL << 42},
  };
  for (int p = 0; p < 3; ++p) {
    const int s = 14 * p;
    cases.push_back({"profile wm > 64", kBase64, kIdx | (65ULL << s)});
    cases.push_back({"profile wl > 64", kBase64, kIdx | (65ULL << (s + 7))});
    cases.push_back({"indirect wm == 64", kBase64,
                     kIdx | (64ULL << s) | (1ULL << (s + 7))});
    cases.push_back({"lexicon size overflow", kBase64,
                     kIdx | (63ULL << s) | (2ULL << (s + 7))});
    cases.push_back({"lexicon offset underflow", kBase64,
                     kIdx | (3ULL << s) | (9ULL << (s + 7))});
    cases.push_back({"no-index profile wm", kBase64, 1ULL << s});
    cases.push_back({"no-index profile wl", kBase64, 1ULL << (s + 7)});
  }

  for (const auto& tc : cases) {
    const uint64_t bad_key[2] = {tc.dk0, tc.dk1};
    EXPECT_THAT(ValidateVec(buf, bad_key),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument))
        << tc.name;
  }
  EXPECT_THAT(Validate1Vec(buf, 65),
              absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(Validate1Vec(buf, 1ULL << 7),
              absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_P(ShrunkArrayTest, ValidateRejectsNonZeroDecodeKeyWithEmptyBuffer) {
  const uint64_t key_nonzero_width[2] = {1ULL, 0};
  EXPECT_THAT(
      ValidateCurrent(nullptr, 0, key_nonzero_width),
      absl_testing::StatusIs(absl::StatusCode::kInvalidArgument,
                             ::testing::HasSubstr("decode_key={0x1, 0x0}")));
  EXPECT_THAT(
      ValidateCurrent(nullptr, 0, key_nonzero_width, /*raw_size=*/0),
      absl_testing::StatusIs(absl::StatusCode::kInvalidArgument,
                             ::testing::HasSubstr("decode_key={0x1, 0x0}")));
  EXPECT_THAT(
      Validate1Vec({}, key_nonzero_width[0]),
      absl_testing::StatusIs(absl::StatusCode::kInvalidArgument,
                             ::testing::HasSubstr("decode_key={0x1, 0x0}")));
  const uint64_t zero_key[2] = {0, 0};
  EXPECT_THAT(ValidateCurrent(nullptr, 0, zero_key), absl_testing::IsOk());
}

TEST_P(ShrunkArrayTest, ValidateRejectsTruncatedAndCorruptedBuffers) {
  // Base offset past end of buffer.
  {
    const uint64_t key_1bit[2] = {1ULL << 13, 0};
    EXPECT_THAT(ValidateCurrent(nullptr, 0, key_1bit),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    const uint64_t key_65bit[2] = {65ULL << 13, 0};
    EXPECT_THAT(ValidateVec(std::vector<uint64_t>(1, 0), key_65bit),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  }

  // Non-indexed direct array (complexity 1): truncation and raw_size overflow.
  {
    const std::vector<uint32_t> raw = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
    std::vector<uint64_t> vec;
    uint64_t key[2];
    ShrunkArray::Write(raw.data(), raw.size(), 1, key, &vec);
    ASSERT_GT(vec.size(), 1);
    EXPECT_THAT(ValidateVec(vec, key, raw.size()), absl_testing::IsOk());
    const auto truncated = absl::MakeConstSpan(vec).subspan(0, vec.size() - 1);
    EXPECT_THAT(ValidateVec(truncated, key, raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(Validate1Vec(truncated, key[0], raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ValidateVec(vec, key, std::numeric_limits<size_t>::max()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  }

  // Non-indexed lexicon-3 array (complexity 2): truncation, out-of-bounds
  // index, 64-bit main width, tight sub-lexicon boundaries, and single-entry
  // (width_main[3] == 0).
  {
    std::vector<uint64_t> raw;
    for (int r = 0; r < 20; ++r) {
      for (uint64_t v = 0; v < 5; ++v) raw.push_back(0x10000000000ULL + v);
    }
    std::vector<uint64_t> vec;
    uint64_t key[2];
    ShrunkArray::Write(raw.data(), raw.size(), 2, key, &vec);
    ASSERT_EQ(key[1] >> 63, 0);
    ASSERT_GT((key[1] >> 42) & 0x7F, 0);

    EXPECT_THAT(ValidateVec(vec, key, raw.size()), absl_testing::IsOk());
    EXPECT_THAT(ValidateVec(absl::MakeConstSpan(vec).subspan(0, vec.size() - 1),
                            key, raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // Set all main bits to 1 so lexicon-3 index becomes 7 (>= 5).
    std::vector<uint64_t> corrupted = vec;
    const uint64_t base_bit = key[0] >> 13;
    corrupted[base_bit >> 6] |= ~0ULL << (base_bit & 63);
    for (size_t w = (base_bit >> 6) + 1; w < corrupted.size(); ++w) {
      corrupted[w] = ~0ULL;
    }
    EXPECT_THAT(ValidateVec(corrupted, key, raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // width_main[3] == 64, width_lex[3..6] = (8,1,1,1), offset_lex[3] == 64:
    // 5 full cycles (20) + rem 9 >= 8+1 -> max_lex3_entries == 22 (valid
    // 0..21).
    const uint64_t key64[2] = {64ULL | (64ULL << 13), 8ULL << 42};
    std::vector<uint64_t> buf64 = {0x123456789ABCDEF0ULL, 21};
    EXPECT_THAT(ValidateVec(buf64, key64, 1), absl_testing::IsOk());
    BindVec(buf64, key64);
    (void)reader_->SharedGet(0);
    buf64[1] = 22;
    EXPECT_THAT(ValidateVec(buf64, key64, 1),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // Tight lexicon-3 boundaries across remainders 0..3 with widths
    // (w3=7, w4=5, w5=9, w6=11; cumulative 7, 12, 21, 32).
    const std::pair<uint64_t, uint64_t> kLex3Boundaries[] = {
        {32, 4}, {38, 4}, {39, 5}, {43, 5}, {44, 6},
        {52, 6}, {53, 7}, {63, 7}, {64, 8},
    };
    auto set_4bit = [](std::vector<uint64_t>& v, uint64_t bit, uint64_t val) {
      const size_t w = bit >> 6;
      const int shift = static_cast<int>(bit & 63);
      v[w] = (v[w] & ~(0xFULL << shift)) | (val << shift);
      if (shift > 60) {
        const int hi = shift - 60;
        v[w + 1] = (v[w + 1] & ~((1ULL << hi) - 1)) | (val >> (4 - hi));
      }
    };
    for (const auto& [offset_lex3, max_entries] : kLex3Boundaries) {
      const uint64_t key_b[2] = {
          4ULL | ((11ULL - 1) << 7) | (offset_lex3 << 13),
          (7ULL << 42) | ((5ULL - 1) << 49) | ((9ULL - 1) << 55),
      };
      std::vector<uint64_t> buf = {0x0123456789ABCDEFULL, 0ULL};
      set_4bit(buf, offset_lex3, max_entries - 1);
      EXPECT_THAT(ValidateVec(buf, key_b, 1), absl_testing::IsOk())
          << "offset_lex3=" << offset_lex3;
      BindVec(buf, key_b);
      (void)reader_->SharedGet(0);
      set_4bit(buf, offset_lex3, max_entries);
      EXPECT_THAT(ValidateVec(buf, key_b, 1),
                  absl_testing::StatusIs(absl::StatusCode::kInvalidArgument))
          << "offset_lex3=" << offset_lex3;
    }

    // Single-entry lexicon-3 (width_main[3] == 0, width_lex[3] == 16):
    // non-indexed and indexed.
    const uint64_t key_single[2] = {16ULL << 13, 16ULL << 42};
    const std::vector<uint64_t> single_buf = {0x000000000000BEEFULL};
    EXPECT_THAT(ValidateVec(single_buf, key_single, 0), absl_testing::IsOk());
    EXPECT_THAT(ValidateVec(single_buf, key_single, 100), absl_testing::IsOk());
    BindVec(single_buf, key_single);
    EXPECT_EQ(reader_->SharedGet(0), 0xBEEFULL);
    EXPECT_EQ(reader_->SharedGet(99), 0xBEEFULL);
    const uint64_t key_too_small[2] = {15ULL << 13, 16ULL << 42};
    EXPECT_THAT(ValidateVec(single_buf, key_too_small, 1),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    const uint64_t key_idx_single[2] = {64ULL << 13,
                                        (16ULL << 42) | (1ULL << 63)};
    const std::vector<uint64_t> idx_single_buf = {0xCAFE000000000000ULL, ~0ULL,
                                                  0ULL, 0ULL};
    EXPECT_THAT(ValidateVec(idx_single_buf, key_idx_single, 32),
                absl_testing::IsOk());
    BindVec(idx_single_buf, key_idx_single);
    EXPECT_EQ(reader_->SharedGet(0), 0xCAFEULL);
    EXPECT_EQ(reader_->SharedGet(31), 0xCAFEULL);
  }

  // Indexed array (complexity 3): truncation, descriptor corruption, and
  // shifted offsets.
  {
    std::vector<uint32_t> raw(300);
    for (uint32_t i = 0; i < 300; ++i) {
      if (i % 8 == 0) {
        raw[i] = 400000000u + (i % 10);
      } else if (i % 4 == 0) {
        raw[i] = 20000u + (i % 5);
      } else {
        raw[i] = 128u + (i % 3);
      }
    }
    std::vector<uint64_t> vec;
    uint64_t key[2];
    ShrunkArray::Write(raw.data(), raw.size(), 3, key, &vec);
    ASSERT_NE(key[1] >> 63, 0);

    EXPECT_THAT(ValidateVec(vec, key), absl_testing::IsOk());
    EXPECT_THAT(ValidateVec(vec, key, raw.size()), absl_testing::IsOk());
    EXPECT_THAT(ValidateVec(vec, key, std::numeric_limits<size_t>::max()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ValidateVec(absl::MakeConstSpan(vec).subspan(0, vec.size() - 1),
                            key, raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // Truncating into the first block descriptor fails even without raw_size.
    const size_t base_word = (key[0] >> 13) >> 6;
    EXPECT_THAT(
        ValidateVec(absl::MakeConstSpan(vec).subspan(0, base_word + 2), key),
        absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // Block 0 offset_q1 underflows sum_q0 (fails with and without raw_size).
    std::vector<uint64_t> bad = vec;
    bad[base_word + 2] &= 0x1FFFULL;
    EXPECT_THAT(ValidateVec(bad, key),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ValidateVec(bad, key, raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // Block 0 half_size mismatch.
    bad = vec;
    bad[base_word + 2] ^= 1ULL;
    EXPECT_THAT(ValidateVec(bad, key, raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // Block 1 cross-block start offset mismatch.
    bad = vec;
    bad[base_word + 5 + 2] += (1ULL << 13);
    EXPECT_THAT(ValidateVec(bad, key, raw.size()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    // Shift all block offsets past end of buffer -> Q0..Q3 main bits OOB.
    bad = vec;
    const uint64_t shift_bits = static_cast<uint64_t>(bad.size()) * 64;
    for (size_t b = 0; b < 3; ++b) {
      bad[base_word + b * 5 + 2] += (shift_bits << 13);
    }
    for (size_t sz : {1, 40, 70, 100}) {
      EXPECT_THAT(ValidateVec(bad, key, sz),
                  absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    }
  }

  // Indexed lexicon-3: tight out-of-bounds index (4 vs max 3) in each quarter.
  {
    const uint64_t key[2] = {
        4ULL | (15ULL << 7) | (64ULL << 13),
        (16ULL << 42) | (15ULL << 49) | (15ULL << 55) | (1ULL << 63),
    };
    const std::vector<uint64_t> base_vec = {
        0x1111222233334444ULL,  // word 0: 4 x 16-bit lexicon-3 entries
        0x3ULL,                 // word 1: Q0 tag map (elem 0 -> prof 3)
        0x3ULL,                 // word 2: Q1 tag map (elem 32 -> prof 3)
        (388ULL << 13) | 8ULL,  // word 3: offset_q1=388, half_size=8
        0x3ULL,                 // word 4: Q2 tag map (elem 64 -> prof 3)
        0x3ULL,                 // word 5: Q3 tag map (elem 96 -> prof 3)
        0x0000000000003210ULL,  // word 6: Q0=0, Q1=1, Q2=2, Q3=3
    };
    EXPECT_THAT(ValidateVec(base_vec, key, 128), absl_testing::IsOk());
    BindVec(base_vec, key);
    EXPECT_EQ(reader_->SharedGet(0), 0x1111ULL);
    EXPECT_EQ(reader_->SharedGet(32), 0x2222ULL);
    EXPECT_EQ(reader_->SharedGet(64), 0x3333ULL);
    EXPECT_EQ(reader_->SharedGet(96), 0x4444ULL);

    for (size_t q = 0; q < 4; ++q) {
      std::vector<uint64_t> bad = base_vec;
      bad[6] = (bad[6] & ~(0xFULL << (q * 4))) | (4ULL << (q * 4));
      if (q > 0) {
        EXPECT_THAT(ValidateVec(bad, key, q * 32), absl_testing::IsOk())
            << "q=" << q;
      }
      EXPECT_THAT(ValidateVec(bad, key, q * 32 + 1),
                  absl_testing::StatusIs(absl::StatusCode::kInvalidArgument))
          << "q=" << q;
      EXPECT_THAT(ValidateVec(bad, key, 128),
                  absl_testing::StatusIs(absl::StatusCode::kInvalidArgument))
          << "q=" << q;
    }
  }

  // Independent main-bits out-of-bounds checks for Q1, Q2, and Q3.
  {
    const uint64_t key[2] = {16ULL, 1ULL << 63};
    const std::vector<uint64_t> full_vec = {
        0ULL,                        // word 0: Q0 (0 bits)
        0x3ULL,                      // word 1: Q1 (16 bits at [368, 384))
        (368ULL << 13) | (16 + 64),  // word 2: offset_q1=368, half_size=80
        0xFFULL,                     // word 3: Q2 (64 bits at [384, 448))
        0x3ULL,                      // word 4: Q3 (16 bits at [448, 464))
        0xAAAA000000000000ULL,       // word 5: Q1 main bits
        0x1111222233334444ULL,       // word 6: Q2 main bits
        0x000000000000BBBBULL,       // word 7: Q3 main bits
    };
    const auto span = absl::MakeConstSpan(full_vec);
    for (size_t q = 1; q <= 3; ++q) {
      EXPECT_THAT(ValidateVec(span.subspan(0, 4 + q), key, q * 32),
                  absl_testing::IsOk());
      EXPECT_THAT(ValidateVec(span.subspan(0, 4 + q), key, q * 32 + 1),
                  absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    }
    EXPECT_THAT(ValidateVec(span, key, 128), absl_testing::IsOk());
    BindVec(span, key);
    EXPECT_EQ(reader_->SharedGet(32), 0xAAAAULL);
    EXPECT_EQ(reader_->SharedGet(64), 0x4444ULL);
    EXPECT_EQ(reader_->SharedGet(67), 0x1111ULL);
    EXPECT_EQ(reader_->SharedGet(96), 0xBBBBULL);
    for (size_t i = 0; i < 128; ++i) {
      EXPECT_EQ(reader_->Get(i), reader_->SharedGet(i));
    }
  }
}

TEST_P(ShrunkArrayTest, ValidatedMutatedBuffersNeverCrashOnBindOrGet) {
  uint64_t rng = 0x9E3779B97F4A7C15ULL;
  auto next_u64 = [&]() {
    uint64_t z = (rng += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  };

  std::vector<uint32_t> raw(180);
  for (size_t i = 0; i < raw.size(); ++i) {
    raw[i] = (i % 5 == 0) ? (500000u + static_cast<uint32_t>(i % 7))
                          : static_cast<uint32_t>(i % 4);
  }

  for (int complexity = 1; complexity <= 3; ++complexity) {
    std::vector<uint64_t> base_vec;
    uint64_t base_key[2];
    ShrunkArray::Write(raw.data(), raw.size(), complexity, base_key, &base_vec);

    for (int trial = 0; trial < 200; ++trial) {
      std::vector<uint64_t> vec = base_vec;
      uint64_t key[2] = {base_key[0], base_key[1]};
      const size_t query_size =
          (trial % 4 == 0) ? static_cast<size_t>(next_u64() % (raw.size() + 32))
                           : raw.size();

      const int mode = trial % 5;
      if (mode == 0 || mode == 3) {
        key[next_u64() & 1] ^= (1ULL << (next_u64() & 63));
      }
      if ((mode == 1 || mode == 3) && !vec.empty()) {
        vec[next_u64() % vec.size()] ^= (1ULL << (next_u64() & 63));
      }
      if (mode == 2 && !vec.empty()) {
        vec.resize(next_u64() % vec.size());
      }
      if (mode == 4) {
        key[0] = next_u64();
        key[1] = next_u64();
      }

      if (ValidateVec(vec, key, query_size).ok()) {
        BindVec(vec, key);
        for (size_t i = 0; i < query_size; ++i) {
          EXPECT_EQ(reader_->Get(i), reader_->SharedGet(i))
              << "complexity=" << complexity << " trial=" << trial
              << " i=" << i;
        }
        for (size_t i = query_size; i > 0; --i) {
          EXPECT_EQ(reader_->Get(i - 1), reader_->SharedGet(i - 1));
        }
      }
    }
  }
}

TEST(ShrunkArrayValidateSpanSizesTest, RejectsInvalidSpanSizes) {
  const uint64_t words[3] = {0, 0, 0};
  const char bytes[24] = {};

  for (size_t bad_key_words : {0, 1, 3}) {
    EXPECT_THAT(
        ShrunkArray::Validate(absl::MakeConstSpan(words, 2),
                              absl::MakeConstSpan(words, bad_key_words)),
        absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  }
  for (size_t bad_key_words : {0, 2}) {
    EXPECT_THAT(
        ShrunkArray::Validate1(absl::MakeConstSpan(words, 2),
                               absl::MakeConstSpan(words, bad_key_words)),
        absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  }
  for (size_t bad_key_bytes : {8, 15}) {
    EXPECT_THAT(ShrunkArray::ValidateUnalignedLittleEndian(
                    absl::MakeConstSpan(bytes, 16),
                    absl::MakeConstSpan(bytes, bad_key_bytes)),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  }
  for (size_t bad_key_bytes : {7, 16}) {
    EXPECT_THAT(ShrunkArray::ValidateUnalignedLittleEndian1(
                    absl::MakeConstSpan(bytes, 16),
                    absl::MakeConstSpan(bytes, bad_key_bytes)),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  }
  for (size_t bad_arr_bytes : {7, 9}) {
    EXPECT_THAT(ShrunkArray::ValidateUnalignedLittleEndian(
                    absl::MakeConstSpan(bytes, bad_arr_bytes),
                    absl::MakeConstSpan(bytes, 16)),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
  }
  EXPECT_THAT(ShrunkArray::ValidateUnalignedLittleEndian1(
                  absl::MakeConstSpan(bytes, 1), absl::MakeConstSpan(bytes, 8)),
              absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
}

INSTANTIATE_TEST_SUITE_P(PerReader, ShrunkArrayTest, ::testing::Bool());

}  // namespace
