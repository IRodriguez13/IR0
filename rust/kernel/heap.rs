// SPDX-License-Identifier: GPL-3.0-only
//! Arrays on the kernel heap, for tables too large for the kernel image
//! (it must end below the user address space) or for a stack. Each element
//! is built in place.

use core::mem::{align_of, size_of};
use core::ops::{Deref, DerefMut};
use core::ptr::NonNull;

use crate::bindings;
use crate::errno::{Result, EINVAL, ENOMEM};

/// kmalloc() blocks are 16-byte aligned (mm/alloc/allocator.c).
const KMALLOC_ALIGN: usize = 16;

pub struct HeapArray<T> {
    ptr: NonNull<T>,
    len: usize,
}

// SAFETY: the array owns its elements as a Box<[T]> would.
unsafe impl<T: Send> Send for HeapArray<T> {}
// SAFETY: as for Send.
unsafe impl<T: Sync> Sync for HeapArray<T> {}

impl<T> HeapArray<T> {
    /// `len` elements, element i being `f(i)`. Any context kmalloc() takes.
    pub fn new(len: usize, mut f: impl FnMut(usize) -> T) -> Result<Self> {
        let bytes = size_of::<T>().checked_mul(len).ok_or(ENOMEM)?;
        if bytes == 0 || align_of::<T>() > KMALLOC_ALIGN {
            return Err(EINVAL);
        }
        // SAFETY: kmalloc takes any size and returns NULL or a block.
        let raw = unsafe { bindings::kmalloc(bytes) }.cast::<T>();
        let ptr = NonNull::new(raw).ok_or(ENOMEM)?;
        for i in 0..len {
            // SAFETY: i < len, inside the block, aligned; written once.
            unsafe { ptr.as_ptr().add(i).write(f(i)) }
        }
        Ok(Self { ptr, len })
    }
}

impl<T> HeapArray<T> {
    /// The array in `slot`, made on first use: a table that needs no init
    /// call. None while it cannot be allocated.
    pub fn lazy(
        slot: &mut Option<Self>,
        len: usize,
        f: impl FnMut(usize) -> T,
    ) -> Option<&mut [T]> {
        if slot.is_none() {
            *slot = Self::new(len, f).ok();
        }
        slot.as_deref_mut()
    }
}

impl<T> Deref for HeapArray<T> {
    type Target = [T];

    fn deref(&self) -> &[T] {
        // SAFETY: len elements were written by new() and live until drop.
        unsafe { core::slice::from_raw_parts(self.ptr.as_ptr(), self.len) }
    }
}

impl<T> DerefMut for HeapArray<T> {
    fn deref_mut(&mut self) -> &mut [T] {
        // SAFETY: as for deref, and &mut self is unique.
        unsafe { core::slice::from_raw_parts_mut(self.ptr.as_ptr(), self.len) }
    }
}

impl<T> Drop for HeapArray<T> {
    fn drop(&mut self) {
        // SAFETY: the elements are dropped once, then the block is freed.
        unsafe {
            core::ptr::drop_in_place(core::ptr::slice_from_raw_parts_mut(self.ptr.as_ptr(), self.len));
            bindings::ir0_rust_kfree(self.ptr.as_ptr().cast());
        }
    }
}
