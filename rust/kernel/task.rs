// SPDX-License-Identifier: GPL-3.0-only
//! Kernel threads (`<ir0/process.h>`).

use core::ffi::CStr;

use crate::bindings;
use crate::errno::{Result, ENOMEM};

/// Start a kernel thread that runs `entry`, which must not return.
pub fn spawn_kernel(name: &'static CStr, entry: extern "C" fn()) -> Result {
    // SAFETY: a function that lives for ever and a NUL-terminated name.
    if unsafe { bindings::spawn_kernel(Some(entry), name.as_ptr()) } <= 0 {
        return Err(ENOMEM);
    }
    Ok(())
}
