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

#include "absl/strings/string_view.h"
#include "gloop/thread/thread.h"
#include "gloop/util/symbolize/symbolize.h"
#include "gloop/util/symbolize/symbolized_stack_writer.h"
#include "gtest/gtest.h"

namespace util {
namespace {

TEST(SymbolizedStackWriterNoSymbolMapTest,
     DisabledSymbolizationRedactsWithoutInitializingSymbolMap) {
  ASSERT_FALSE(SymbolMap::IsCacheInitialized());

  std::string output;
  SymbolizedStackWriter writer(&output);
  writer.set_symbolize_stack(false);
  writer.set_redact_addresses(true);
  writer.AddAddressRelocation(0x40, 0xd0, 0x200000);

  constexpr absl::string_view kInput = "0x40  creator: 0x80 0xe0\n";
  writer.Write(kInput.data(), static_cast<int>(kInput.size()));

  EXPECT_EQ(output, "0x200000  creator: 0x200040 0x0\n");
  EXPECT_FALSE(SymbolMap::IsCacheInitialized());
}

TEST(SymbolizedStackWriterNoSymbolMapTest,
     CallbackWriterWithSymbolizeFalseSkipsSymbolMap) {
  ASSERT_FALSE(SymbolMap::IsCacheInitialized());

  std::string captured;
  SymbolizedStackWriter writer([&](absl::string_view chunk) {
    captured.append(chunk.data(), chunk.size());
  });
  writer.set_symbolize_stack(false);
  writer.set_redact_addresses(true);
  writer.AddAddressRelocation(0x40, 0xd0, 0x200000);

  constexpr absl::string_view kInput = "0x40\n";
  writer.Write(kInput.data(), static_cast<int>(kInput.size()),
               ThreadStackWriterOptions{.symbolize = false});

  EXPECT_EQ(captured, "0x200000\n");
  EXPECT_FALSE(SymbolMap::IsCacheInitialized());
}

}  // namespace
}  // namespace util
