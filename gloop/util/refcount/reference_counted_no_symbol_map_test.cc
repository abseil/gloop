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

#include <string>

#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "gloop/util/refcount/reference_counted.h"
#include "gloop/util/symbolize/symbolize.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace {

using ::testing::HasSubstr;

class TestRef : public util::ReferenceCounted {
 public:
  TestRef(util::ReferenceCountedType type, const void* owner)
      : util::ReferenceCounted(type, owner) {}
};

// Keep in its own test binary because util::SymbolMap caches process-wide
// symbol tables once initialized.
TEST(ReferenceCountedNoSymbolMapTest, CustomFormatterSkipsSymbolMap) {
  ASSERT_FALSE(util::SymbolMap::IsCacheInitialized());

  char owner = 0;
  TestRef* ref = new TestRef(util::TRACKED, &owner);
  const std::string output =
      ref->ListOwners([](absl::Span<void* const> stack, std::string* out) {
        EXPECT_FALSE(stack.empty());
        absl::StrAppend(out, "frames=", stack.size(), "\n");
      });
  EXPECT_THAT(output, HasSubstr("===== owner "));
  EXPECT_THAT(output, HasSubstr("frames="));
  EXPECT_FALSE(util::SymbolMap::IsCacheInitialized());

  ref->UnrefFor(&owner);
}

}  // namespace
