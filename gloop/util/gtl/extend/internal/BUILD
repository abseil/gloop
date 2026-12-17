# Copyright 2026 Google LLC.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

load("@rules_cc//cc:cc_library.bzl", "cc_library")

# Internal extend utilities and implementation details.
package(
    default_applicable_licenses = ["//gloop:license"],
    default_hdrs_check = "strict",
    features = ["header_modules"],
)

cc_library(
    name = "debug_print_value",
    hdrs = ["debug_print_value.h"],
    visibility = [
        "//gloop/util/gtl/extend:__subpackages__",
    ],
    deps = [
        ":reflection",
        "//gloop:enforce_gloop_support",
        "//gloop/util/gtl:generic_printer",
        "//gloop/util/gtl/extend:reflection_extension",
        "@abseil-cpp//absl/strings:string_view",
    ],
)

cc_library(
    name = "extend",
    hdrs = ["extend.h"],
    visibility = [
        "//gloop/util/gtl/extend:__subpackages__",
    ],
    deps = [
        "//gloop:enforce_gloop_support",
        "//gloop/util/gtl/extend:extension",
        "//gloop/util/gtl/internal:aggregate",
    ],
)

cc_library(
    name = "is_tuple_hashable",
    hdrs = ["is_tuple_hashable.h"],
    visibility = [
        "//gloop/util/gtl/extend:__subpackages__",
    ],
    deps = [
        "//gloop:enforce_gloop_support",
        "@abseil-cpp//absl/hash",
    ],
)

cc_library(
    name = "reflection",
    hdrs = ["reflection.h"],
    visibility = [
        "//gloop/util/gtl/extend:__subpackages__",
    ],
    deps = [
        "//gloop:enforce_gloop_support",
        "@abseil-cpp//absl/base:config",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/types:span",
    ],
)
