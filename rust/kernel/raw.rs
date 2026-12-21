// SPDX-License-Identifier: GPL-3.0-only
//! Raw-pointer helpers. The unsafe stays here so driver modules do not need it.

use core::cell::UnsafeCell;

/// Kernel slice from a C pointer. A null pointer or zero length yields an empty slice.
pub fn bytes_mut(ptr: *mut u8, len: usize) -> &'static mut [u8] {
    if ptr.is_null() || len == 0 {
        return &mut [];
    }
    // SAFETY: the caller passes a kernel buffer C already accepted, valid for `len`.
    unsafe { core::slice::from_raw_parts_mut(ptr, len) }
}

/// Kernel slice from a C pointer. A null pointer or zero length yields an empty slice.
pub fn bytes(ptr: *const u8, len: usize) -> &'static [u8] {
    if ptr.is_null() || len == 0 {
        return &[];
    }
    // SAFETY: the caller passes a kernel buffer C already accepted, valid for `len`.
    unsafe { core::slice::from_raw_parts(ptr, len) }
}

/// Mutable reference to a C object. Null yields None.
pub fn obj_mut<T>(ptr: *mut T) -> Option<&'static mut T> {
    if ptr.is_null() {
        None
    } else {
        // SAFETY: non-null pointer to a live kernel object of type T.
        Some(unsafe { &mut *ptr })
    }
}

/// Byte at `base[index]`.
pub fn at<T: Copy>(base: *const T, index: usize) -> T {
    // SAFETY: the caller keeps index inside the allocation.
    unsafe { *base.add(index) }
}

/// Pointer to element `index`.
pub fn ptr_add<T>(base: *mut T, index: usize) -> *mut T {
    // SAFETY: the caller keeps index inside the allocation.
    unsafe { base.add(index) }
}

/// Copy `src` into a C buffer.
pub fn copy_to(dst: *mut u8, src: &[u8]) {
    if dst.is_null() {
        return;
    }
    // SAFETY: dst is a kernel buffer of at least src.len() bytes.
    unsafe { core::ptr::copy_nonoverlapping(src.as_ptr(), dst, src.len()) }
}

/// Zero a C object.
pub fn zero<T>(ptr: *mut T) {
    if !ptr.is_null() {
        // SAFETY: ptr points at one writable T.
        unsafe { core::ptr::write_bytes(ptr, 0, 1) }
    }
}

/// Zero `len` bytes at `ptr`.
pub fn zero_bytes(ptr: *mut u8, len: usize) {
    if !ptr.is_null() && len != 0 {
        // SAFETY: the caller owns `len` writable bytes at ptr.
        unsafe { core::ptr::write_bytes(ptr, 0, len) }
    }
}

/// UP static storage. The C code this replaces used the same single-threaded globals.
pub struct Slot<T> {
    value: UnsafeCell<T>,
}

// SAFETY: IR0 is UP; the replaced C globals had no locking beyond the Bluetooth mutex.
unsafe impl<T> Sync for Slot<T> {}

impl<T> Slot<T> {
    pub const fn new(value: T) -> Self {
        Self {
            value: UnsafeCell::new(value),
        }
    }

    pub fn get(&self) -> &T {
        // SAFETY: UP, and callers do not hold the reference across a mutation.
        unsafe { &*self.value.get() }
    }

    pub fn get_mut(&self) -> &mut T {
        // SAFETY: UP. The Bluetooth facade serializes callers with its mutex.
        unsafe { &mut *self.value.get() }
    }
}
