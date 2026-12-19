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

#
# Libraries in this low-level package may not depend on libraries in
# packages that are not low level.   For more information, including
# how to submit changes to this file, see
#      <link>

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")

package(
    default_applicable_licenses = ["//gloop:license"],
    default_hdrs_check = "strict",
    default_visibility = ["//visibility:public"],
    features = [
        "parse_headers",
        "header_modules",
    ],
)

cc_library(
    name = "blocking_refcount",
    srcs = ["blocking_refcount.cc"],
    hdrs = ["blocking_refcount.h"],
    deps = [
        "//gloop:enforce_gloop_support",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/log:check",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
    ],
    implementation_deps = ["@abseil-cpp//absl/time"],
)

cc_test(
    name = "blocking_refcount_test",
    size = "medium",
    srcs = ["blocking_refcount_test.cc"],
    deps = [
        ":blocking_refcount",
        "//gloop:gloop_test_main",
        "//gloop/base:atomic_stats_counter",
        "//gloop/base:walltime",
        "//gloop/thread",
        "@abseil-cpp//absl/base",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/functional:bind_front",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@google_benchmark//:benchmark",
        "@googletest//:gtest",
    ],
)

cc_library(
    name = "compact_reference_counted",
    hdrs = ["compact_reference_counted.h"],
    deps = [
        ":reffed_ptr",
        "//gloop:enforce_gloop_support",
    ],
)

cc_test(
    name = "compact_reference_counted_test",
    srcs = ["compact_reference_counted_test.cc"],
    deps = [
        ":compact_reference_counted",
        ":test_common",
        "//gloop:gloop_test_main",
        "@google_benchmark//:benchmark",
        "@googletest//:gtest",
    ],
)

cc_library(
    name = "reference_counted",
    srcs = ["reference_counted.cc"],
    hdrs = ["reference_counted.h"],
    deps = [
        ":reftracker",
        "//gloop:enforce_gloop_support",
        "@abseil-cpp//absl/base:dynamic_annotations",
        "@abseil-cpp//absl/base:nullability",
    ],
    implementation_deps = [
        "@abseil-cpp//absl/log:check",
        "@abseil-cpp//absl/strings:str_format",
    ],
)

cc_test(
    name = "reference_counted_test",
    size = "small",
    srcs = ["reference_counted_test.cc"],
    visibility = ["//visibility:private"],
    deps = [
        ":reference_counted",
        ":test_common",
        "//gloop:gloop_test_main",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:str_format",
        "@abseil-cpp//absl/types:span",
        "@google_benchmark//:benchmark",
        "@googletest//:gtest",
    ],
)

cc_test(
    name = "reference_counted_no_symbol_map_test",
    size = "small",
    srcs = ["reference_counted_no_symbol_map_test.cc"],
    visibility = ["//visibility:private"],
    deps = [
        ":reference_counted",
        "//gloop:gloop_test_main",
        "//gloop/util/symbolize",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/types:span",
        "@google_benchmark//:benchmark",
        "@googletest//:gtest",
    ],
)

cc_library(
    name = "reffed_ptr",
    hdrs = ["reffed_ptr.h"],
    deps = [
        "//gloop:enforce_gloop_support",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
    ],
)

cc_test(
    name = "reffed_ptr_test",
    size = "small",
    srcs = ["reffed_ptr_test.cc"],
    visibility = ["//visibility:private"],
    deps = [
        ":reference_counted",
        ":reffed_ptr",
        "//gloop:gloop_test_main",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:node_hash_map",
        "@abseil-cpp//absl/hash:hash_testing",
        "@abseil-cpp//absl/log",
        "@google_benchmark//:benchmark",
        "@googletest//:gtest",
    ],
)

cc_library(
    name = "reftracker",
    srcs = ["reftracker.cc"],
    hdrs = ["reftracker.h"],
    deps = [
        "//gloop:enforce_gloop_support",
        "@abseil-cpp//absl/functional:function_ref",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/types:span",
    ],
    implementation_deps = [
        "//gloop/base:examine_stack",
        "@abseil-cpp//absl/debugging:stacktrace",
        "@abseil-cpp//absl/log:check",
        "@abseil-cpp//absl/strings:str_format",
    ],
)

cc_library(
    name = "test_common",
    testonly = 1,
    hdrs = ["test_common.h"],
    visibility = [
        "//gloop/util/refcount:__subpackages__",
    ],
    deps = [
        ":reffed_ptr",
        "//gloop:enforce_gloop_support",
        "@google_benchmark//:benchmark",
        "@googletest//:gtest_for_library",
    ],
)
