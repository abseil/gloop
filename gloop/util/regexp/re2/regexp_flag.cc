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

#include "gloop/util/regexp/re2/regexp_flag.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/strings/match.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "re2/re2.h"

namespace re2 {
namespace regexp_flag_internal {

bool ParseRegexp(absl::string_view pattern, const RE2::Options& options,
                 std::shared_ptr<const RE2>* out, std::string* error) {
  auto re = std::make_shared<const RE2>(pattern, options);
  if (!re->ok()) {
    *error = re->error();
    return false;
  }
  *out = std::move(re);
  return true;
}

std::shared_ptr<const RE2> ParseRegexpOrDie(absl::string_view pattern,
                                            const RE2::Options& options) {
  std::shared_ptr<const RE2> re;
  std::string error;
  CHECK(ParseRegexp(pattern, options, &re, &error)) << error;
  return re;
}

void CheckNoComma(absl::string_view pattern) {
  // Ensure the invariant that the patterns do not contain commas. Another
  // option would be to escape them ourselves (but then the Parse/Unparse
  // roundtrip would no longer be a syntactic no-op).
  CHECK(!absl::StrContains(pattern, ','))
      << "RegexpListFlag does not support commas in the patterns, escape "
         "the commas using \\x2c: "
      << pattern;
}

bool ParseRegexpList(absl::string_view text, const RE2::Options& options,
                     std::vector<std::shared_ptr<const RE2>>* out,
                     std::string* error) {
  std::vector<std::shared_ptr<const RE2>> regexps;
  // Note: an empty string corresponds to an empty list of regexps, not a list
  // of a single empty regexp.
  if (!text.empty()) {
    for (const absl::string_view part :
         absl::StrSplit(text, ',', absl::AllowEmpty())) {
      std::shared_ptr<const RE2> re;
      if (!ParseRegexp(part, options, &re, error)) {
        return false;
      }
      regexps.push_back(std::move(re));
    }
  }
  *out = std::move(regexps);
  return true;
}

}  // namespace regexp_flag_internal
}  // namespace re2
