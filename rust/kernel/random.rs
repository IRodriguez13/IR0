// SPDX-License-Identifier: GPL-3.0-only
//! Random numbers (<ir0/random.h>).

use crate::bindings;

pub fn get_u32() -> u32 {
    // SAFETY: the pool has its own lock and takes any context.
    unsafe { bindings::get_random_u32() }
}
