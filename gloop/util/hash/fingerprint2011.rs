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

//! Rust API for Fingerprint2011 and FingerprintCat2011 in
//! util/hash/fingerprint2011.h.

/// Computes the 64-bit Fingerprint2011 of the given byte slice.
///
/// This is a portable hash function that will never change. However, it is not
/// suitable for cryptography. It never returns 0 or 1. HighwayHash is
/// preferred. See <link>.
#[inline]
pub fn fingerprint2011(bytes: &[u8]) -> u64 {
    crate::fingerprint2011_ffi(::cc_std::std::string_view::from(bytes))
}

/// Combines two 64-bit fingerprints into one using FingerprintCat2011.
///
/// This hashes two 64-bit fingerprints into one. It assumes that each input is
/// already a fingerprint itself. This function never returns 0 or 1 and will
/// never change.
///
/// `fingerprint_cat_2011` is designed for speed. It is a low-quality hash
/// function. For stronger mixing, store the inputs in an array and use
/// `fingerprint2011` on the combined bytes instead.
///
/// This method is often good enough for basic equality comparisons and sharding
/// (`fp % N`), but problematic for threshold comparisons (`fp < threshold`).
///
/// Note that in general it is impossible to construct `fingerprint2011(str)`
/// from the fingerprints of substrings of `str`. One should not expect
/// `fingerprint_cat_2011(fingerprint2011(x), fingerprint2011(y))` to indicate
/// anything about `fingerprint2011` of the concatenated slices.
#[inline]
pub fn fingerprint_cat_2011(fp1: u64, fp2: u64) -> u64 {
    crate::fingerprint_cat_2011_ffi(fp1, fp2)
}
