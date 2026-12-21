// SPDX-License-Identifier: GPL-3.0-only
//! Block facade. Each call trusts the C return documented in `<ir0/blockdev.h>`.

use crate::bindings;
use crate::dev_t;

pub fn legacy_name(disk_id: u8) -> *const core::ffi::c_char {
    // SAFETY: C returns a static name or NULL; the caller treats NULL as absent.
    unsafe { bindings::ir0_block_legacy_name(disk_id) }
}

pub fn disk_name(disk_id: u8) -> *const core::ffi::c_char {
    // SAFETY: C returns the name a process opens for this slot, or NULL.
    unsafe { bindings::ir0_block_disk_name(disk_id) }
}

pub fn lookup_by_name(name: *const core::ffi::c_char) -> dev_t {
    // SAFETY: name is the pointer legacy_name returned.
    unsafe { bindings::ir0_block_lookup_by_name(name) }
}

pub fn is_present(dev: dev_t) -> bool {
    // SAFETY: dev came from lookup_by_name.
    unsafe { bindings::ir0_block_is_present(dev) }
}

pub fn read(dev: dev_t, lba: u64, count: u32, buf: &mut [u8]) -> i32 {
    // SAFETY: buf is a live kernel slice; C writes at most count sectors
    // and returns 0 or a negative error.
    unsafe { bindings::ir0_block_read(dev, lba, count, buf.as_mut_ptr() as *mut _) }
}
