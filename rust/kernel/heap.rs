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

/// `value` on the heap for ever: what an interrupt or the C side keeps.
pub fn leak<T: 'static>(value: T) -> Result<&'static T> {
    let mut value = Some(value);
    let array = HeapArray::new(1, |_| value.take())?;
    array.leak().first().and_then(Option::as_ref).ok_or(EINVAL)
}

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
    /// The array of `len` elements at `ptr` again, which its owner gave to C.
    ///
    /// # Safety
    ///
    /// `ptr` is where a HeapArray of `len` elements kept them, it was not
    /// dropped, and nothing else uses it any more.
    pub unsafe fn from_raw(ptr: *mut T, len: usize) -> Self {
        // SAFETY: not null, by the contract.
        Self { ptr: unsafe { NonNull::new_unchecked(ptr) }, len }
    }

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

impl<T> HeapArray<T> {
    /// The elements for ever: what the C side or an interrupt keeps.
    pub fn leak(self) -> &'static [T]
    where
        T: 'static,
    {
        let array = core::mem::ManuallyDrop::new(self);
        // SAFETY: len live elements that nothing frees any more.
        unsafe { core::slice::from_raw_parts(array.ptr.as_ptr(), array.len) }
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

/// A growable vector on the kernel heap (no `alloc` crate): what a table
/// with no fixed bound holds. Growing can fail; nothing else allocates.
pub struct KVec<T> {
    ptr: NonNull<T>,
    len: usize,
    cap: usize,
}

// SAFETY: the vector owns its elements as a Vec<T> would.
unsafe impl<T: Send> Send for KVec<T> {}
// SAFETY: as for Send.
unsafe impl<T: Sync> Sync for KVec<T> {}

impl<T> KVec<T> {
    pub const fn new() -> Self {
        Self { ptr: NonNull::dangling(), len: 0, cap: 0 }
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// Room for `more` elements past len.
    pub fn reserve(&mut self, more: usize) -> Result {
        let need = self.len.checked_add(more).ok_or(ENOMEM)?;
        if need <= self.cap {
            return Ok(());
        }
        let cap = need.max(self.cap.saturating_mul(2)).max(4);
        let bytes = size_of::<T>().checked_mul(cap).ok_or(ENOMEM)?;
        if size_of::<T>() == 0 || align_of::<T>() > KMALLOC_ALIGN {
            return Err(EINVAL);
        }
        // SAFETY: kmalloc takes any size and returns NULL or a block.
        let raw = unsafe { bindings::kmalloc(bytes) }.cast::<T>();
        let ptr = NonNull::new(raw).ok_or(ENOMEM)?;
        if self.cap != 0 {
            // SAFETY: the len live elements move to the new block, which
            // does not overlap the old one; the old one is then freed
            // without dropping them.
            unsafe {
                core::ptr::copy_nonoverlapping(self.ptr.as_ptr(), ptr.as_ptr(), self.len);
                bindings::ir0_rust_kfree(self.ptr.as_ptr().cast());
            }
        }
        self.ptr = ptr;
        self.cap = cap;
        Ok(())
    }

    pub fn push(&mut self, value: T) -> Result {
        self.reserve(1)?;
        // SAFETY: len < cap after reserve; the slot is not initialized.
        unsafe { self.ptr.as_ptr().add(self.len).write(value) };
        self.len += 1;
        Ok(())
    }

    /// The element at `index`, the ones after it moving down.
    pub fn remove(&mut self, index: usize) -> Option<T> {
        if index >= self.len {
            return None;
        }
        // SAFETY: index < len: the element is read once, and the tail is
        // moved over it inside the block.
        unsafe {
            let at = self.ptr.as_ptr().add(index);
            let value = at.read();
            core::ptr::copy(at.add(1), at, self.len - index - 1);
            self.len -= 1;
            Some(value)
        }
    }

    pub fn clear(&mut self) {
        while self.remove_last().is_some() {}
    }

    fn remove_last(&mut self) -> Option<T> {
        if self.len == 0 {
            return None;
        }
        self.len -= 1;
        // SAFETY: the element at the old len - 1 was live; it is read once.
        Some(unsafe { self.ptr.as_ptr().add(self.len).read() })
    }
}

impl<T> Default for KVec<T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T> Deref for KVec<T> {
    type Target = [T];

    fn deref(&self) -> &[T] {
        // SAFETY: the first len elements are live (dangling but aligned and
        // non-null when len is 0).
        unsafe { core::slice::from_raw_parts(self.ptr.as_ptr(), self.len) }
    }
}

impl<T> DerefMut for KVec<T> {
    fn deref_mut(&mut self) -> &mut [T] {
        // SAFETY: as for deref, and &mut self is unique.
        unsafe { core::slice::from_raw_parts_mut(self.ptr.as_ptr(), self.len) }
    }
}

impl<T> Drop for KVec<T> {
    fn drop(&mut self) {
        self.clear();
        if self.cap != 0 {
            // SAFETY: the block came from kmalloc and holds no live element.
            unsafe { bindings::ir0_rust_kfree(self.ptr.as_ptr().cast()) }
        }
    }
}
