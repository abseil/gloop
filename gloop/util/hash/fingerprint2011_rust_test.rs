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

//! Unit tests for Rust bindings of Fingerprint2011 and FingerprintCat2011.

use fingerprint2011::fingerprint2011;
use fingerprint2011::fingerprint_cat_2011;
use googletest::prelude::*;

/// Maximum test buffer size matching C++ `Fingerprint2011Test::kMaxSize`.
const MAX_SIZE: usize = 1000;

/// Minimal multiplicative random number generator matching C++ ACMRandom.
struct AcmRandom {
    seed: u32,
}

impl AcmRandom {
    fn new(seed: i32) -> Self {
        let mut s = (seed as u32) & 0x7fff_ffff;
        if s == 0 || s == 0x7fff_ffff {
            s = 1;
        }
        Self { seed: s }
    }

    fn next(&mut self) -> u32 {
        const A: u64 = 16807;
        const M: u32 = 0x7fff_ffff;
        let product = (self.seed as u64) * A;
        let mut seed = ((product >> 31) + (product & (M as u64))) as u32;
        if seed > M {
            seed -= M;
        }
        self.seed = seed;
        seed
    }

    fn rand8(&mut self) -> u8 {
        ((self.next() >> 1) & 0xff) as u8
    }

    fn rand16(&mut self) -> u16 {
        ((self.next() >> 1) & 0xffff) as u16
    }
}

/// Helper for Unchanging1 test.
fn remix(h: &mut u64) -> u8 {
    *h ^= *h >> 41;
    *h = h.wrapping_mul(949921979);
    b'a' + ((*h & 0xfffff) % 26) as u8
}

/// Golden test vectors from `gloop/util/hash/fingerprint2011_test.cc`
/// (Fingerprint2011Test.Unchanging0).
const GOLDEN_UNCHANGING0: &[(usize, u64)] = &[
    (1000, 0x433109b33e13e6ed),
    (800, 0x5f2f123bfc815f81),
    (640, 0x6396fc6a67293cf4),
    (512, 0x45c01b4934ddbbbe),
    (409, 0xfcd19b617551db45),
    (327, 0x4eee69e12854871e),
    (261, 0xab753446a3bbd532),
    (208, 0x54242fe06a291c3f),
    (166, 0x4f7acff7703a635b),
    (132, 0xa784bd0a1f22cc7f),
    (105, 0xf19118e187456638),
    (84, 0x3e2e58f9196abfe5),
    (67, 0xd38ae3dec0107aea),
    (53, 0xea3033885868e10e),
    (42, 0x1394a146d0d7e04b),
    (33, 0x9962499315d2e8da),
    (26, 0x0849f5cfa85489b5),
    (20, 0x83b395ff19bf2171),
    (16, 0x9d33dd141bd55d9a),
    (12, 0x196248eb0b02466a),
    (9, 0x1cf73a50ff120336),
    (7, 0xb451c339457dbf51),
    (5, 0x681982c5e7b74064),
    (4, 0xc5ce47450ca6c021),
    (3, 0x9fcc3c3fde4d5ff7),
    (2, 0x090966a836e5fa4b),
    (1, 0x8199675ecaa6fe64),
    (0, 0x23ad7c904aa665e3),
];

/// Explicit boundary lengths (32, 64, 65) for internal block transitions.
const GOLDEN_BOUNDARIES: &[(&[u8], u64)] = &[
    (b"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", 16811585557712692518),
    (b"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", 7977423691864156890),
    (b"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", 6779373768844848179),
    (b"abcdefghijklmnopqrstuvwxyz012345", 12996774119236418704),
    (b"abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZab", 171831238308020941),
    (b"abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabc", 9539932016258270933),
];

/// Golden test vectors for FingerprintCat2011.
const GOLDEN_CAT: &[(&str, &str, u64)] = &[
    ("hello", "hello", 0x19ef53cf9c129dc9),
    ("world", "world", 0xed782bb3b6766637),
    ("hello", "world", 0xfb33473604fb59b1),
    ("helloworl", "d", 0x2b4ff9e8d8252cec),
    ("world", "hello", 0x0c34384d4d8daa4f),
];

#[gtest]
fn test_fingerprint2011_unchanging0() {
    let mut rng = AcmRandom::new(9);
    let mut buf = [0u8; MAX_SIZE];
    for b in &mut buf {
        *b = rng.rand8();
    }

    for &(len, expected) in GOLDEN_UNCHANGING0 {
        let actual = fingerprint2011(&buf[..len]);
        expect_that!(actual, eq(expected), "mismatch at length {len}");
    }
}

#[gtest]
fn test_fingerprint2011_unchanging1() {
    const ITERS: usize = 800;
    let mut s: Vec<u8> = Vec::new();
    let mut h: u64 = 0;
    for i in 0..ITERS {
        h ^= fingerprint2011(&s[..i]);
        let ch = remix(&mut h);
        s.push(ch);
        let idx1 = (i * i) % s.len();
        h ^= fingerprint2011(&s[..idx1]);
        let ch = remix(&mut h);
        s.push(ch);
        let idx2 = (i * i * i) % s.len();
        h ^= fingerprint2011(&s[..idx2]);
        let ch = remix(&mut h);
        s.push(ch);
        h ^= fingerprint2011(&s);
        let ch = remix(&mut h);
        s.push(ch);
        let x0 = s[s.len() - 1] as u32;
        let x1 = s[s.len() - 2] as u32;
        let x2 = s[s.len() - 3] as u32;
        let x3 = s[s.len() / 2] as u32;
        let p1 = (((x0 << 16) + (x1 << 8) + x2) as usize) % s.len();
        s[p1] ^= x3 as u8;
        let p2 = (((x1 << 16) + (x2 << 8) + x3) as usize) % s.len();
        s[p2] ^= (i % 256) as u8;
    }
    expect_that!(h, eq(0xeaa3b1c985261632u64));
}

#[gtest]
fn test_fingerprint2011_boundary_lengths() {
    for &(input, expected) in GOLDEN_BOUNDARIES {
        let actual = fingerprint2011(input);
        expect_that!(
            actual,
            eq(expected),
            "mismatch for boundary length {} input {:?}",
            input.len(),
            input
        );
    }
}

#[gtest]
fn test_fingerprint_cat_2011_golden() {
    for &(in1, in2, expected) in GOLDEN_CAT {
        let fp1 = fingerprint2011(in1.as_bytes());
        let fp2 = fingerprint2011(in2.as_bytes());
        let actual = fingerprint_cat_2011(fp1, fp2);
        expect_that!(
            actual,
            eq(expected),
            "mismatch for cat({:?}, {:?}) with fp1={:#x}, fp2={:#x}",
            in1,
            in2,
            fp1,
            fp2
        );
    }
}

/// Port of C++ `Fingerprint2011Test.CatUnchanging` from `fingerprint2011_test.cc`.
#[gtest]
fn test_fingerprint_cat_2011_unchanging() {
    let mut r9 = AcmRandom::new(9);
    let mut buf = [0u8; MAX_SIZE];
    for b in &mut buf {
        *b = r9.rand8();
    }

    let mut r11 = AcmRandom::new(11);
    let mut indexes = [0usize; 8];
    for idx in &mut indexes {
        *idx = ((r11.rand16() as usize) * MAX_SIZE) >> 16;
    }

    let fp0 = fingerprint2011(&buf[..indexes[0]]);
    let fp1 = fingerprint2011(&buf[..indexes[1]]);
    let fp2 = fingerprint2011(&buf[..indexes[2]]);
    let fp3 = fingerprint2011(&buf[..indexes[3]]);
    let fp4 = fingerprint2011(&buf[..indexes[4]]);
    let fp5 = fingerprint2011(&buf[..indexes[5]]);
    let fp6 = fingerprint2011(&buf[..indexes[6]]);
    let fp7 = fingerprint2011(&buf[..indexes[7]]);

    expect_that!(
        fingerprint_cat_2011(fp0, fp1),
        eq(0x14262e3a192d9c0bu64),
        "mismatch for indexes[0]={} indexes[1]={}",
        indexes[0],
        indexes[1]
    );
    expect_that!(
        fingerprint_cat_2011(fp2, fp3),
        eq(0x037c7978268e0881u64),
        "mismatch for indexes[2]={} indexes[3]={}",
        indexes[2],
        indexes[3]
    );
    expect_that!(
        fingerprint_cat_2011(fp4, fp5),
        eq(0x2065a6666eff954eu64),
        "mismatch for indexes[4]={} indexes[5]={}",
        indexes[4],
        indexes[5]
    );
    expect_that!(
        fingerprint_cat_2011(fp6, fp7),
        eq(0x00ab7eff18994628u64),
        "mismatch for indexes[6]={} indexes[7]={}",
        indexes[6],
        indexes[7]
    );
}

#[gtest]
fn test_fingerprint2011_never_returns_zero_or_one() {
    let mut rng = AcmRandom::new(9);
    let mut buf = [0u8; MAX_SIZE];
    for b in &mut buf {
        *b = rng.rand8();
    }

    for len in 0..=MAX_SIZE {
        let fp = fingerprint2011(&buf[..len]);
        expect_that!(fp, not(eq(0)), "fingerprint2011 was 0 for len {len}");
        expect_that!(fp, not(eq(1)), "fingerprint2011 was 1 for len {len}");
    }
}

#[gtest]
fn test_fingerprint_cat_2011_never_returns_zero_or_one() {
    for &(in1, in2, _) in GOLDEN_CAT {
        let fp1 = fingerprint2011(in1.as_bytes());
        let fp2 = fingerprint2011(in2.as_bytes());
        let cat = fingerprint_cat_2011(fp1, fp2);
        expect_that!(cat, not(eq(0)));
        expect_that!(cat, not(eq(1)));
    }

    for &val1 in &[0u64, 1, 2, u64::MAX / 2, u64::MAX] {
        for &val2 in &[0u64, 1, 2, u64::MAX / 2, u64::MAX] {
            let cat = fingerprint_cat_2011(val1, val2);
            expect_that!(cat, not(eq(0)), "cat({val1}, {val2}) was 0");
            expect_that!(cat, not(eq(1)), "cat({val1}, {val2}) was 1");
        }
    }
}
