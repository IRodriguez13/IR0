// SPDX-License-Identifier: GPL-3.0-only
//! Device registers through the public ioremap facade.

use crate::bindings;
use crate::errno::{Result, ENOMEM};

/// Registers of a device. An access outside them, or unaligned, does what
/// the bus does where nobody answers: reads give all ones, writes are lost.
#[derive(Clone, Copy)]
pub struct Regs {
    base: *mut u8,
    len: usize,
}

// SAFETY: a kernel mapping that is never unmapped, the same on every CPU.
unsafe impl Send for Regs {}

impl Regs {
    pub fn map(phys: u64, len: usize) -> Result<Self> {
        // SAFETY: ioremap returns NULL or a kernel mapping of len bytes, which
        // is never unmapped.
        Self::wrap(unsafe { bindings::ioremap(phys as usize, len) }, len)
    }

    /// A framebuffer the CPU writes and the device scans out: write-combining
    /// (Linux ioremap_wc()), so a copy into it streams instead of paying an
    /// uncached bus cycle per store.
    pub fn map_wc(phys: u64, len: usize) -> Result<Self> {
        // SAFETY: as for ioremap: NULL or a never-unmapped kernel mapping.
        Self::wrap(unsafe { bindings::ioremap_wc(phys as usize, len) }, len)
    }

    fn wrap(base: *mut core::ffi::c_void, len: usize) -> Result<Self> {
        let base = base as *mut u8;

        if base.is_null() {
            return Err(ENOMEM);
        }
        Ok(Self { base, len })
    }

    /// The registers from `off` on, for an offset that the device gave: None
    /// when `len` of them are not there.
    pub fn sub(&self, off: usize, len: usize) -> Option<Self> {
        if off > self.len || len > self.len - off {
            return None;
        }
        Some(Self {
            base: self.base.wrapping_add(off),
            len,
        })
    }

    /// Where the registers start, for a C facade that takes the mapping.
    pub(crate) fn as_ptr(&self) -> *mut u8 {
        self.base
    }

    fn at(&self, off: usize, size: usize) -> Option<*mut u8> {
        let ptr = self.base.wrapping_add(off);
        let inside = off < self.len && size <= self.len - off;

        (inside && ptr as usize % size == 0).then_some(ptr)
    }

    pub fn read8(&self, off: usize) -> u8 {
        // SAFETY: at() gives a pointer into the mapping.
        self.at(off, 1).map_or(!0, |p| unsafe { p.read_volatile() })
    }

    pub fn read16(&self, off: usize) -> u16 {
        self.at(off, 2)
            // SAFETY: at() gives an aligned pointer into the mapping.
            .map_or(!0, |p| unsafe { (p as *const u16).read_volatile() })
    }

    pub fn write8(&self, off: usize, value: u8) {
        if let Some(p) = self.at(off, 1) {
            // SAFETY: at() gives a pointer into the mapping.
            unsafe { p.write_volatile(value) }
        }
    }

    pub fn write16(&self, off: usize, value: u16) {
        if let Some(p) = self.at(off, 2) {
            // SAFETY: at() gives an aligned pointer into the mapping.
            unsafe { (p as *mut u16).write_volatile(value) }
        }
    }

    pub fn read32(&self, off: usize) -> u32 {
        self.at(off, 4)
            // SAFETY: at() gives an aligned pointer into the mapping.
            .map_or(!0, |p| unsafe { (p as *const u32).read_volatile() })
    }

    pub fn write32(&self, off: usize, value: u32) {
        if let Some(p) = self.at(off, 4) {
            // SAFETY: at() gives an aligned pointer into the mapping.
            unsafe { (p as *mut u32).write_volatile(value) }
        }
    }

    pub fn write64(&self, off: usize, value: u64) {
        self.write32(off, value as u32);
        self.write32(off + 4, (value >> 32) as u32);
    }
}
