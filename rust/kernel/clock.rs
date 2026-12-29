// SPDX-License-Identifier: GPL-3.0-only
//! Clock facade.

use crate::bindings;
use crate::errno::{from_c, Result};

/// The low 32 bits of the uptime: compare with `since()`.
pub fn uptime_ms() -> u32 {
    // SAFETY: the facade only reads the clock.
    unsafe { bindings::clock_get_uptime_milliseconds() as u32 }
}

pub fn since(start: u32) -> u32 {
    uptime_ms().wrapping_sub(start)
}

/// CLOCK_MONOTONIC in ns: what timer::Timer and a deadline are given in.
pub fn mono_ns() -> u64 {
    // SAFETY: the facade only reads the clock.
    unsafe { bindings::ktime_get_ns() }
}

/// CLOCK_REALTIME in ns.
pub fn real_ns() -> u64 {
    // SAFETY: as above.
    unsafe { bindings::ktime_get_real_ns() }
}

/// Task context only.
pub fn sleep_ms(ms: u32) -> Result {
    // SAFETY: the facade takes any time.
    from_c(unsafe { bindings::clock_sleep(ms) })
}
