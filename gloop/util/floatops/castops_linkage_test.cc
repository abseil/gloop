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

// Intentionally contains only this #include (no test code): castops_test links
// this translation unit alongside castops_test.cc, which also includes
// castops.h, so any non-inline/non-template function defined in castops.h
// triggers a duplicate-symbol ODR link failure. Keep the IWYU pragma so
// IncludeCleaner does not strip this include again.
#include "gloop/util/floatops/castops.h"  // IWYU pragma: keep
