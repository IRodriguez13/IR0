// SPDX-License-Identifier: GPL-3.0-only
//! Whole pages of memory that the kernel, a device and the processes that
//! map them all read and write at the same time: a sound card's ring. So
//! there is no `&[u8]` of them, only copies in and out.

use crate::bindings;
use crate::errno::{Result, EFAULT, EINVAL, ENOMEM};

pub const PAGE_SIZE: usize = 4096;

/// One page with a reference of its own: what a page table entry keeps.
pub struct Frame(usize);

impl Frame {
    /// Its physical address; the reference goes with it.
    pub(crate) fn into_phys(self) -> usize {
        core::mem::ManuallyDrop::new(self).0
    }
}

impl Drop for Frame {
    fn drop(&mut self) {
        // SAFETY: an allocated frame, and a reference dropped once.
        unsafe { bindings::pmm_frame_put(self.0) }
    }
}

/// Zeroed pages, contiguous for the device.
pub struct Pages {
    phys: usize,
    count: usize,
}

impl Pages {
    /// Room for `len` bytes, in whole pages.
    pub fn zeroed(len: usize) -> Result<Self> {
        let count = len.div_ceil(PAGE_SIZE);
        if count == 0 {
            return Err(EINVAL);
        }
        // SAFETY: takes any count; 0 is "no such run".
        let phys = unsafe { bindings::pmm_alloc_frames(count) };
        if phys == 0 {
            return Err(ENOMEM);
        }
        let pages = Self { phys, count };
        pages.fill(0, pages.len(), &[0])?;
        Ok(pages)
    }

    pub fn len(&self) -> usize {
        self.count * PAGE_SIZE
    }

    /// The address of byte `off` for the device.
    pub fn phys(&self, off: usize) -> u64 {
        assert!(off < self.len());
        (self.phys + off) as u64
    }

    /// Page `index`, to map it.
    pub fn frame(&self, index: usize) -> Option<Frame> {
        if index >= self.count {
            return None;
        }
        let phys = self.phys + index * PAGE_SIZE;
        // SAFETY: a frame that this object holds a reference to.
        unsafe { bindings::pmm_frame_get(phys) };
        Some(Frame(phys))
    }

    /// The kernel address of `len` bytes from `off`, if they are all there.
    fn at(&self, off: usize, len: usize) -> Result<*mut u8> {
        if off > self.len() || len > self.len() - off {
            return Err(EFAULT);
        }
        // SAFETY: frames of RAM, all in the direct map.
        Ok(unsafe { bindings::ir0_rust_phys_to_virt(self.phys + off) }.cast())
    }

    /// Repeat `pattern` over `len` bytes from `off`.
    pub fn fill(&self, off: usize, len: usize, pattern: &[u8]) -> Result {
        let at = self.at(off, len)?;
        for (i, &byte) in (0..len).zip(pattern.iter().cycle()) {
            // SAFETY: at() checked the range; volatile, others write it too.
            unsafe { at.add(i).write_volatile(byte) }
        }
        Ok(())
    }

    /// `len` bytes at `off` from user address `from`.
    pub fn copy_from_user(&self, off: usize, from: u64, len: usize) -> Result {
        let at = self.at(off, len)?;
        // SAFETY: at() checked the range; C checks the user's.
        crate::errno::from_c(unsafe { bindings::copy_from_user(at.cast(), from as usize as *const _, len) })
    }

    /// `len` bytes at `off` to user address `to`.
    pub fn copy_to_user(&self, off: usize, to: u64, len: usize) -> Result {
        let at = self.at(off, len)?;
        // SAFETY: as in copy_from_user().
        crate::errno::from_c(unsafe { bindings::copy_to_user(to as usize as *mut _, at.cast(), len) })
    }

    fn word<T>(&self, off: usize) -> *mut T {
        assert!(off % size_of::<T>() == 0);
        match self.at(off, size_of::<T>()) {
            Ok(at) => at.cast(),
            Err(_) => panic!("word outside its pages"),
        }
    }

    pub fn read64(&self, off: usize) -> u64 {
        // SAFETY: word() checked the place and its alignment; volatile, a
        // process may write it now.
        unsafe { self.word::<u64>(off).read_volatile() }
    }

    pub fn write64(&self, off: usize, value: u64) {
        // SAFETY: as in read64().
        unsafe { self.word::<u64>(off).write_volatile(value) }
    }

    pub fn write32(&self, off: usize, value: u32) {
        // SAFETY: as in read64().
        unsafe { self.word::<u32>(off).write_volatile(value) }
    }
}

impl Drop for Pages {
    fn drop(&mut self) {
        for i in 0..self.count {
            // SAFETY: each frame came with one reference, dropped once.
            unsafe { bindings::pmm_frame_put(self.phys + i * PAGE_SIZE) }
        }
    }
}
