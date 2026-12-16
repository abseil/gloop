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

#include "gloop/util/status/status_payload_reflection.h"

#include <type_traits>

#include "google/protobuf/any.pb.h"
#include "google/protobuf/descriptor.h"
#include "google/protobuf/message.h"
#include "gtest/gtest.h"

namespace util {
namespace {

TEST(StatusPayloadReflectionTest, LinksNonMessageSetPayloadDescriptor) {
  LinkStatusPayloadReflection();
  if constexpr (std::is_base_of_v<google::protobuf::Message,
                                  google::protobuf::Any>) {
    EXPECT_NE(google::protobuf::DescriptorPool::generated_pool()
                  ->FindMessageTypeByName("util.NonMessageSetPayload"),
              nullptr);
  }
}

}  // namespace
}  // namespace util
