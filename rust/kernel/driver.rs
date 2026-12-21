// SPDX-License-Identifier: GPL-3.0-only
//! The driver registry and the idle loop.

use core::ffi::CStr;
use core::ptr::null;

use crate::bindings;
use crate::errno::{Result, EBUSY};

/// A driver that the registry starts and stops.
pub struct Driver {
    pub name: &'static CStr,
    pub description: &'static CStr,
    /// 0, or -1 when it could not start.
    pub init: extern "C" fn() -> i32,
    pub shutdown: extern "C" fn(),
}

pub fn register(driver: &Driver) -> Result {
    let info = bindings::ir0_driver_info_t {
        name: driver.name.as_ptr(),
        version: c"1.0.0".as_ptr(),
        author: null(),
        description: driver.description.as_ptr(),
        language: bindings::ir0_driver_lang_t_IR0_DRIVER_LANG_RUST,
    };
    let ops = bindings::ir0_driver_ops_t {
        init: Some(driver.init),
        shutdown: Some(driver.shutdown),
        ..Default::default()
    };
    // SAFETY: C copies the strings and both tables before it returns.
    let handle = unsafe { bindings::ir0_register_driver(&info, &ops) };

    if handle.is_null() {
        return Err(EBUSY);
    }
    Ok(())
}

/// The idle task calls `poll`, which must not sleep.
pub fn idle_poll_register(poll: extern "C" fn()) {
    // SAFETY: a function is 'static, and this one takes no arguments.
    unsafe { bindings::kernel_idle_poll_register(Some(poll)) }
}
