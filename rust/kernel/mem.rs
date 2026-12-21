// SPDX-License-Identifier: GPL-3.0-only
//! Heap facade over kmalloc/kcalloc/kfree.

use crate::bindings;

pub fn kmalloc(size: usize) -> *mut u8 {
    // SAFETY: C returns NULL or a block of `size` bytes owned by the caller.
    unsafe { bindings::kmalloc(size) as *mut u8 }
}

pub fn kcalloc(n: usize, size: usize) -> *mut u8 {
    // SAFETY: C returns NULL or a zeroed block; overflow yields NULL.
    unsafe { bindings::kcalloc(n, size) as *mut u8 }
}

pub fn kfree(ptr: *mut u8) {
    // SAFETY: ptr is NULL or a pointer kmalloc/kcalloc returned and not yet freed.
    unsafe { bindings::ir0_rust_kfree(ptr as *mut _) }
}
