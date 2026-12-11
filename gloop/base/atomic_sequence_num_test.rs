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

//! Unit tests for `atomic_sequence_num` C++ -> Rust bindings.

use atomic_sequence_num::base::SequenceNumber;
use ctor::{emplace, CtorNew, Emplace};
use googletest::prelude::*;

#[gtest]
fn single_threaded_stack() {
    let cnt = emplace!(SequenceNumber::ctor_new(()));
    expect_eq!(cnt.GetNext(), 0);
    expect_eq!(cnt.GetNext(), 1);
    expect_eq!(cnt.GetNext(), 2);
}

#[gtest]
fn single_threaded_boxed() {
    let cnt = Box::emplace(SequenceNumber::ctor_new(()));
    expect_eq!(cnt.GetNext(), 0);
    expect_eq!(cnt.GetNext(), 1);
    expect_eq!(cnt.GetNext(), 2);
}

#[gtest]
fn multi_threaded() {
    const NUM_THREADS: usize = 10;
    const NUM_ITERS: usize = 10000;

    let cnt = emplace!(SequenceNumber::ctor_new(()));
    let cnt_ref: &SequenceNumber = &cnt;
    let per_thread: Vec<Vec<isize>> = std::thread::scope(|s| {
        let handles: Vec<_> = (0..NUM_THREADS)
            .map(|_| s.spawn(|| (0..NUM_ITERS).map(|_| cnt_ref.GetNext()).collect::<Vec<_>>()))
            .collect();
        handles.into_iter().map(|h| h.join().unwrap()).collect()
    });

    // Each thread observes strictly increasing values.
    for values in &per_thread {
        expect_true!(values.windows(2).all(|w| w[0] < w[1]));
    }

    // Every value in [0, NUM_THREADS * NUM_ITERS) is handed out exactly once.
    let mut all: Vec<isize> = per_thread.into_iter().flatten().collect();
    all.sort_unstable();
    let expected: Vec<isize> = (0..(NUM_THREADS * NUM_ITERS) as isize).collect();
    expect_eq!(all, expected);

    expect_eq!(cnt.GetNext(), (NUM_THREADS * NUM_ITERS) as isize);
}

#[gtest]
fn send_boxed_to_thread_and_back() {
    // Ownership of a heap-allocated SequenceNumber moves to another thread, and then back again.
    let cnt = Box::emplace(SequenceNumber::ctor_new(()));
    expect_eq!(cnt.GetNext(), 0);
    let cnt = std::thread::spawn(move || {
        assert_eq!(cnt.GetNext(), 1);
        cnt
    })
    .join()
    .unwrap();
    expect_eq!(cnt.GetNext(), 2);
}
