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

use googletest::prelude::*;
use walltime::WallTimeConverter;

#[gtest]
fn test_cycles_per_second() {
    let walltime_cps = walltime::WallTime_CPS();
    let walltime_spc = walltime::WallTime_SPC();

    // WallTime_CPS truncates CycleClock::Frequency() to int64_t, so it can
    // differ from 1.0 / WallTime_SPC() by up to 1.0 cycle/sec (plus f64 rounding).
    expect_that!(walltime_cps, gt(0));
    expect_near!(walltime_cps as f64, 1.0 / walltime_spc, 1.0 + 1e-3);
}

#[gtest]
fn test_wall_time_converter() {
    let wall_time_converter = WallTimeConverter::now();
    let base_walltime = wall_time_converter.BaseWalltime();
    let base_cycletime = wall_time_converter.BaseCycletime();

    expect_near!(base_walltime, wall_time_converter.cycle_to_walltime(base_cycletime), 1e-6);
}
