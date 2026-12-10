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

#include "gloop/util/csv/writer.h"

#include <stddef.h>

#include <functional>
#include <memory>
#include <string>

#include "absl/log/check.h"
#include "absl/log/die_if_null.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "gloop/strings/bytestream.h"

namespace util {
namespace csv {

namespace internal {

std::unique_ptr<strings::ByteSink> WrapSinkOrDie(strings::ByteSink* sink) {
  return std::unique_ptr<strings::ByteSink>(ABSL_DIE_IF_NULL(sink));
}

absl::Status MakeFieldCountError(size_t expected, size_t actual) {
  return absl::InvalidArgumentError(
      absl::StrCat("Expected ", expected, " fields but got ", actual));
}

void CheckWriteRecordOk(const absl::Status& status) { CHECK_OK(status); }

}  // namespace internal

std::function<void(absl::string_view, strings::ByteSink*)>
StandardFieldFormatter(char field_delimiter) {
  std::string quotable_chars = std::string(1, field_delimiter) + "\"\n\r";
  return [quotable_chars](absl::string_view field, strings::ByteSink* sink) {
    // if this field contains any of the quotable chars, surround
    // it with quotes
    bool quote_field =
        field.find_first_of(quotable_chars) != absl::string_view::npos;
    if (quote_field) {
      sink->Append("\"");
    }

    // Split the field by quote char, write each piece, and escape the
    // quote with another quote.
    absl::string_view qq;
    for (absl::string_view sp : absl::StrSplit(field, '"')) {
      sink->Append(qq);
      sink->Append(sp);
      qq = absl::string_view("\"\"", 2);
    }

    // closing quote
    if (quote_field) {
      sink->Append("\"");
    }
  };
}

}  // namespace csv
}  // namespace util
