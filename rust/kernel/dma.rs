// SPDX-License-Identifier: GPL-3.0-only
//! Memory that a device reads and writes.

use core::sync::atomic::{fence, Ordering};

use crate::bindings;
use crate::errno::{Result, ENOMEM};

const ALIGN_MIN: usize = 64;

/// A zeroed buffer, contiguous for the device and aligned to its size
/// rounded up to a power of two, so that it crosses no larger boundary.
/// Dropping it frees it: the device must have stopped using it.
pub struct DmaBuf {
    raw: *mut u8,
    base: *mut u8,
    len: usize,
}

// SAFETY: kernel memory, the same on every CPU; &mut gates the writes.
unsafe impl Send for DmaBuf {}

impl DmaBuf {
    pub fn zeroed(len: usize) -> Result<Self> {
        let align = len.next_power_of_two().max(ALIGN_MIN);
        // SAFETY: C returns NULL or a zeroed block of that size, contiguous
        // in physical memory.
        let raw = unsafe { bindings::kcalloc(1, len + align) } as *mut u8;

        if raw.is_null() {
            return Err(ENOMEM);
        }
        let base = raw.wrapping_add(raw.align_offset(align));
        Ok(Self { raw, base, len })
    }

    fn at(&self, off: usize, size: usize) -> *mut u8 {
        assert!(off % size == 0 && off < self.len && size <= self.len - off);
        // SAFETY: just checked to be inside the buffer.
        unsafe { self.base.add(off) }
    }

    /// The address of byte `off` for the device.
    pub fn phys(&self, off: usize) -> u64 {
        // SAFETY: at() is a pointer into a live kernel allocation.
        unsafe { bindings::ir0_rust_virt_to_phys(self.at(off, 1) as *const _) as u64 }
    }

    pub fn read8(&self, off: usize) -> u8 {
        // SAFETY: at() checked it; volatile, the device writes it.
        unsafe { self.at(off, 1).read_volatile() }
    }

    pub fn read16(&self, off: usize) -> u16 {
        // SAFETY: as in read8(), and aligned.
        u16::from_le(unsafe { (self.at(off, 2) as *const u16).read_volatile() })
    }

    pub fn read32(&self, off: usize) -> u32 {
        // SAFETY: as in read8(), and aligned.
        u32::from_le(unsafe { (self.at(off, 4) as *const u32).read_volatile() })
    }

    pub fn write8(&mut self, off: usize, value: u8) {
        // SAFETY: at() checked it; volatile, the device reads it.
        unsafe { self.at(off, 1).write_volatile(value) }
    }

    pub fn write16(&mut self, off: usize, value: u16) {
        // SAFETY: at() checked it; volatile, the device reads it.
        unsafe { (self.at(off, 2) as *mut u16).write_volatile(value.to_le()) }
    }

    pub fn write32(&mut self, off: usize, value: u32) {
        // SAFETY: at() checked it; volatile, the device reads it.
        unsafe { (self.at(off, 4) as *mut u32).write_volatile(value.to_le()) }
    }

    /// Copy `data` in at `off`.
    pub fn write_bytes(&mut self, off: usize, data: &[u8]) {
        if data.is_empty() {
            return;
        }
        let to = self.at(off, 1);
        assert!(data.len() <= self.len - off);
        // SAFETY: at() and the assert keep the copy inside the buffer.
        unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), to, data.len()) }
    }

    /// `len` bytes from `off`, of a buffer the device has handed back
    /// (Queue::pop_used() saw it, and its writes with it).
    pub fn bytes(&self, off: usize, len: usize) -> &[u8] {
        if len == 0 {
            return &[];
        }
        let from = self.at(off, 1);
        assert!(len <= self.len - off);
        // SAFETY: at() and the assert keep it inside the buffer, which lives
        // as long as the borrow; the device no longer writes it.
        unsafe { core::slice::from_raw_parts(from, len) }
    }

    /// The same to write to, of a buffer the device does not have.
    pub fn bytes_mut(&mut self, off: usize, len: usize) -> &mut [u8] {
        if len == 0 {
            return &mut [];
        }
        let from = self.at(off, 1);
        assert!(len <= self.len - off);
        // SAFETY: at() and the assert keep it inside the buffer, borrowed
        // mutably; kcalloc() zeroed it.
        unsafe { core::slice::from_raw_parts_mut(from, len) }
    }

    /// Copy `out.len()` bytes out from `off`.
    pub fn read_bytes(&self, off: usize, out: &mut [u8]) {
        if out.is_empty() {
            return;
        }
        let from = self.at(off, 1);
        assert!(out.len() <= self.len - off);
        // SAFETY: as in write_bytes().
        unsafe { core::ptr::copy_nonoverlapping(from, out.as_mut_ptr(), out.len()) }
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn write64(&mut self, off: usize, value: u64) {
        self.write32(off, value as u32);
        self.write32(off + 4, (value >> 32) as u32);
    }
}

impl Drop for DmaBuf {
    fn drop(&mut self) {
        // SAFETY: raw came from kcalloc and is freed once.
        unsafe { bindings::ir0_rust_kfree(self.raw as *mut _) }
    }
}

/// What was written before is in memory before what is written after.
pub fn wmb() {
    fence(Ordering::Release);
}

/// What is read after was not read before what was read before.
pub fn rmb() {
    fence(Ordering::Acquire);
}
