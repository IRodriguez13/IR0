// SPDX-License-Identifier: GPL-3.0-only
//! The machine's battery clock, in UTC. Each platform has at most one.

use core::ffi::c_int;

use crate::bindings;
use crate::errno::{from_c, Result};

/// A date and time of the calendar; `month` and `day` count from 1.
#[derive(Clone, Copy)]
pub struct Time {
    pub year: u16,
    pub month: u8,
    pub day: u8,
    pub hour: u8,
    pub minute: u8,
    pub second: u8,
}

impl Time {
    fn to_c(self) -> bindings::rtc_time_t {
        bindings::rtc_time_t {
            second: self.second,
            minute: self.minute,
            hour: self.hour,
            day: self.day,
            month: self.month,
            year: self.year,
            century: 0,
        }
    }

    /// Seconds since the epoch.
    pub fn unix(self) -> i64 {
        // SAFETY: reads the fields for the call.
        unsafe { bindings::rtc_fields_to_unix(&self.to_c()) as i64 }
    }
}

/// Find the clock: ENODEV when the machine has none. It may run again.
pub fn probe() -> Result {
    // SAFETY: maps or checks the platform's one clock, and nothing if done.
    from_c(unsafe { bindings::rtc_init() })
}

pub fn read() -> Result<Time> {
    let mut raw = bindings::rtc_time_t::default();
    // SAFETY: raw is written during the calls only.
    let year = unsafe {
        from_c(bindings::rtc_read_time(&mut raw))?;
        bindings::rtc_civil_year(&raw)
    };
    Ok(Time {
        year,
        month: raw.month,
        day: raw.day,
        hour: raw.hour,
        minute: raw.minute,
        second: raw.second,
    })
}

/// Set it to a date that exists: EINVAL where it is not the guest's to set.
pub fn set(time: Time) -> Result {
    // SAFETY: reads the fields for the call.
    from_c(unsafe { bindings::rtc_set_time(&time.to_c()) })
}

/// The current task may set the clocks (Linux CAP_SYS_TIME).
pub fn may_set() -> bool {
    // SAFETY: reads the current task's credentials.
    unsafe { bindings::capable(bindings::CAP_SYS_TIME as c_int) }
}
