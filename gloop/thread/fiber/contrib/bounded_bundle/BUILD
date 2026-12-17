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
load("@rules_cc//cc:cc_test.bzl", "cc_test")

package(
    default_applicable_licenses = ["//gloop:license"],
    default_hdrs_check = "strict",
    default_visibility = ["//visibility:public"],
    features = ["header_modules"],
)

cc_library(
    name = "bounded_bundle",
    srcs = ["bounded_bundle.cc"],
    hdrs = ["bounded_bundle.h"],
    deps = [
        "//gloop:enforce_gloop_support",
        "//gloop/thread/fiber",
        "//gloop/thread/fiber:fiber-options",
        "//gloop/thread/fiber:select",
        "//gloop/thread/fiber/semaphore:fifo_semaphore",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
    implementation_deps = [
        "@abseil-cpp//absl/cleanup",
    ],
)

cc_test(
    name = "bounded_bundle_test",
    srcs = ["bounded_bundle_test.cc"],
    deps = [
        ":bounded_bundle",
        "//gloop:gloop_test_main",
        "//gloop/thread/fiber",
        "@abseil-cpp//absl/log",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@google_benchmark//:benchmark",
        "@googletest//:gtest",
    ],
)
