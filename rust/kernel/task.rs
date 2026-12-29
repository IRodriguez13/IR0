// SPDX-License-Identifier: GPL-3.0-only
//! Processes and kernel threads (`<ir0/process.h>`, `<ir0/cred.h>`).

use core::ffi::CStr;

use crate::bindings;
use crate::errno::{Result, ENOMEM};

/// The caller's process, as itself sees it (getpid(2)).
pub fn current_pid() -> i32 {
    // SAFETY: a system call's context, as every caller here is.
    unsafe { bindings::ir0_current_pid() }
}

/// Start a kernel thread that runs `entry`, which must not return.
pub fn spawn_kernel(name: &'static CStr, entry: extern "C" fn()) -> Result {
    // SAFETY: a function that lives for ever and a NUL-terminated name.
    if unsafe { bindings::spawn_kernel(Some(entry), name.as_ptr()) } <= 0 {
        return Err(ENOMEM);
    }
    Ok(())
}
