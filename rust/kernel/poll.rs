// SPDX-License-Identifier: GPL-3.0-only
//! Waiters on files (<ir0/poll.h>).

use crate::bindings;

/// Something an fd waits for changed: wake every waiter to look again.
pub fn wake() {
    // SAFETY: safe from any context and never schedules.
    unsafe { bindings::poll_wake_check() }
}
