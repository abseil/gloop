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

//! Rust API for WallTimeConverter in base/walltime.h.
//!
//! Implementation note: while crubit can produce bindings
//! directly, the APIs are bit unintuitive for rust users and
//! requires unsafe code block at the call site.

use crate::WallTime;
use crate::WallTimeConverter;

impl WallTimeConverter {
    /// Returns a WallTimeConverter initialized to now.
    pub fn now() -> Self {
        WallTimeConverter::Now()
    }

    /// Returns the base walltime used for conversion by self.
    pub fn BaseWalltime(&self) -> WallTime {
        // SAFETY:
        // - C++ function does not retain `this` nor does it own anything owned by `this` (i.e. it
        // honors the lifetime of `&self`).
        unsafe { WallTimeConverter::base_walltime(self) }
    }

    /// Returns the base cycletime used for conversion by self.
    pub fn BaseCycletime(&self) -> i64 {
        // SAFETY:
        // - C++ function does not retain `this` nor does it own anything owned by `this` (i.e. it
        // honors the lifetime of `&self`).
        unsafe { WallTimeConverter::base_cycletime(self) }
    }

    /// Converts a CycleClock::Now() value to a WallTime, maximizing
    /// accuracy for nearby cycle times.
    pub fn cycle_to_walltime(&self, cycletime: i64) -> WallTime {
        // SAFETY:
        // - C++ function does not retain `this` nor does it own anything owned by `this` (i.e. it
        // honors the lifetime of `&self`).
        unsafe { WallTimeConverter::CycleToWallTime(self, cycletime) }
    }
}
