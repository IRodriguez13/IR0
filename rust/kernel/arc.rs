// SPDX-License-Identifier: GPL-3.0-only
//! One value on the kernel heap with several owners (no `alloc` crate).

use core::ops::Deref;
use core::ptr::NonNull;
use core::sync::atomic::{fence, AtomicUsize, Ordering};

use crate::bindings;
use crate::errno::{Result, EINVAL, ENOMEM};

/// kmalloc() blocks are 16-byte aligned (mm/alloc/allocator.c).
const KMALLOC_ALIGN: usize = 16;

struct Inner<T> {
    owners: AtomicUsize,
    value: T,
}

pub struct Arc<T> {
    ptr: NonNull<Inner<T>>,
}

// SAFETY: owners in other tasks reach T by shared references alone, and the
// last one, whichever it is, drops it.
unsafe impl<T: Send + Sync> Send for Arc<T> {}
// SAFETY: as for Send.
unsafe impl<T: Send + Sync> Sync for Arc<T> {}

impl<T> Arc<T> {
    pub fn new(value: T) -> Result<Self> {
        if core::mem::align_of::<Inner<T>>() > KMALLOC_ALIGN {
            return Err(EINVAL);
        }
        // SAFETY: kmalloc takes any size and returns NULL or a block.
        let raw = unsafe { bindings::kmalloc(core::mem::size_of::<Inner<T>>()) };
        let ptr = NonNull::new(raw.cast::<Inner<T>>()).ok_or(ENOMEM)?;
        // SAFETY: a new block, large enough and aligned.
        unsafe { ptr.as_ptr().write(Inner { owners: AtomicUsize::new(1), value }) };
        Ok(Self { ptr })
    }

    /// For C to keep: this owner is from_raw()'s to give back.
    pub(crate) fn into_raw(self) -> *mut core::ffi::c_void {
        core::mem::ManuallyDrop::new(self).ptr.as_ptr().cast()
    }

    /// # Safety
    ///
    /// `raw` came from into_raw() of an Arc<T>, and this is done once.
    pub(crate) unsafe fn from_raw(raw: *mut core::ffi::c_void) -> Self {
        // SAFETY: not NULL, by the contract.
        Self { ptr: unsafe { NonNull::new_unchecked(raw.cast()) } }
    }

    /// The value of an owner that C keeps.
    ///
    /// # Safety
    ///
    /// `raw` came from into_raw() of an Arc<T> that lives longer than 'a.
    pub(crate) unsafe fn borrow<'a>(raw: *mut core::ffi::c_void) -> &'a T {
        // SAFETY: by the contract.
        unsafe { &(*raw.cast::<Inner<T>>()).value }
    }
}

impl<T> Clone for Arc<T> {
    fn clone(&self) -> Self {
        // SAFETY: self is an owner, so the block lives.
        unsafe { self.ptr.as_ref() }.owners.fetch_add(1, Ordering::Relaxed);
        Self { ptr: self.ptr }
    }
}

impl<T> Deref for Arc<T> {
    type Target = T;

    fn deref(&self) -> &T {
        // SAFETY: as in clone().
        unsafe { &self.ptr.as_ref().value }
    }
}

impl<T> Drop for Arc<T> {
    fn drop(&mut self) {
        // SAFETY: as in clone().
        if unsafe { self.ptr.as_ref() }.owners.fetch_sub(1, Ordering::Release) != 1 {
            return;
        }
        // What the other owners did comes before the end of the value.
        fence(Ordering::Acquire);
        // SAFETY: the last owner: nobody else reaches the block.
        unsafe {
            core::ptr::drop_in_place(self.ptr.as_ptr());
            bindings::ir0_rust_kfree(self.ptr.as_ptr().cast());
        }
    }
}
