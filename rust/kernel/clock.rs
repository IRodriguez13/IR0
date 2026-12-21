// SPDX-License-Identifier: GPL-3.0-only
//! Clock facade.

use crate::bindings;

pub fn uptime_ms() -> u32 {
    // SAFETY: the facade returns the uptime; the Bluetooth code uses the low 32 bits.
    unsafe { bindings::clock_get_uptime_milliseconds() as u32 }
}
