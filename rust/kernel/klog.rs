// SPDX-License-Identifier: GPL-3.0-only
//! Logging facade. Messages are NUL-terminated by the caller.

use crate::bindings;

pub fn info(component: &core::ffi::CStr, msg: &core::ffi::CStr) {
    // SAFETY: both strings are NUL-terminated for the duration of the call.
    unsafe { bindings::ir0_rust_klog_info(component.as_ptr(), msg.as_ptr()) }
}

pub fn error(component: &core::ffi::CStr, msg: &core::ffi::CStr) {
    // SAFETY: both strings are NUL-terminated for the duration of the call.
    unsafe { bindings::ir0_rust_klog_error(component.as_ptr(), msg.as_ptr()) }
}

pub fn smoke(tag: &core::ffi::CStr) {
    // SAFETY: tag is NUL-terminated.
    unsafe { bindings::ir0_rust_klog_smoke(tag.as_ptr()) }
}

pub fn snprintf_u(buf: &mut [u8], fmt: &core::ffi::CStr, args: [u64; 7]) -> i32 {
    // SAFETY: buf is writable for buf.len(); fmt is NUL-terminated; the
    // helper consumes seven unsigned arguments, matching the format.
    unsafe {
        bindings::ir0_rust_snprintf_u(
            buf.as_mut_ptr() as *mut _,
            buf.len(),
            fmt.as_ptr(),
            args[0] as core::ffi::c_ulong,
            args[1] as core::ffi::c_ulong,
            args[2] as core::ffi::c_ulong,
            args[3] as core::ffi::c_ulong,
            args[4] as core::ffi::c_ulong,
            args[5] as core::ffi::c_ulong,
            args[6] as core::ffi::c_ulong,
        )
    }
}
