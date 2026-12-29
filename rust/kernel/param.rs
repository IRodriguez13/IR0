// SPDX-License-Identifier: GPL-3.0-only
//! The parameters of drivers on the kernel command line, named as Linux
//! does: `<driver>.<parameter>=<value>`.

use core::ffi::CStr;

use crate::bindings;

/// Whether `name` is on: `name=1`, `name=y` or `name` alone.
pub fn enabled(name: &str) -> bool {
    // SAFETY: NULL or a string that C keeps for ever.
    let line = unsafe {
        let line = bindings::boot_memory_cmdline();
        if line.is_null() {
            return false;
        }
        CStr::from_ptr(line)
    };
    let words = line.to_bytes().split(|c| c.is_ascii_whitespace());
    words.filter_map(|w| w.strip_prefix(name.as_bytes())).any(|v| matches!(v, b"" | b"=1" | b"=y" | b"=Y"))
}
