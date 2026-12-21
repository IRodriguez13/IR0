// SPDX-License-Identifier: GPL-3.0-only
//! Logging facade.

use core::ffi::{c_char, CStr};
use core::fmt::{Arguments, Write};

use crate::bindings;
use crate::text::Text;

const LINE_MAX: usize = 160;

fn line(component: &CStr, args: Arguments, log: unsafe extern "C" fn(*const c_char, *const c_char)) {
    let mut buf = [0u8; LINE_MAX];
    let mut text = Text::new(&mut buf);

    let _ = text.write_fmt(args);
    // SAFETY: both strings are NUL-terminated for the duration of the call.
    unsafe { log(component.as_ptr(), text.as_cstr().as_ptr()) }
}

/// `klog::info(c"USB", format_args!("port {port}"))`
pub fn info(component: &CStr, args: Arguments) {
    line(component, args, bindings::ir0_rust_klog_info);
}

pub fn error(component: &CStr, args: Arguments) {
    line(component, args, bindings::ir0_rust_klog_error);
}

pub fn smoke(tag: &CStr) {
    // SAFETY: tag is NUL-terminated.
    unsafe { bindings::ir0_rust_klog_smoke(tag.as_ptr()) }
}
