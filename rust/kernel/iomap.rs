// SPDX-License-Identifier: GPL-3.0-only
//! Device registers behind I/O ports, through `<ir0/iomap.h>`.

use core::ffi::CStr;

use crate::bindings;
use crate::errno::{Result, ENXIO};

/// I/O ports of a device. An access outside them does what the bus does
/// where nobody answers: reads give all ones, writes are lost.
#[derive(Clone, Copy)]
pub struct Ports {
    base: *mut u8,
    first: u16,
    len: u16,
}

// SAFETY: a cookie, not memory: the same ports on every CPU.
unsafe impl Send for Ports {}

impl Ports {
    pub fn map(first: u16, len: u16) -> Result<Self> {
        // SAFETY: C returns NULL or the cookie of these ports.
        let base = unsafe { bindings::ioport_map(first as _, len as _) } as *mut u8;

        if base.is_null() {
            return Err(ENXIO);
        }
        Ok(Self { base, first, len })
    }

    /// List them in /proc/ioports.
    pub fn claim(&self, name: &CStr) {
        // SAFETY: a NUL-terminated name, which C copies.
        unsafe {
            bindings::resource_register_ioport(
                self.first,
                self.first + (self.len - 1),
                name.as_ptr(),
            )
        }
    }

    fn at(&self, off: u16, size: u16) -> Option<*mut core::ffi::c_void> {
        let inside = off < self.len && size <= self.len - off;

        inside.then(|| self.base.wrapping_add(off as usize).cast())
    }

    pub fn read8(&self, off: u16) -> u8 {
        // SAFETY: at() gives a cookie of these ports.
        self.at(off, 1).map_or(!0, |p| unsafe { bindings::ioread8(p) })
    }

    pub fn write8(&self, off: u16, value: u8) {
        if let Some(p) = self.at(off, 1) {
            // SAFETY: at() gives a cookie of these ports.
            unsafe { bindings::iowrite8(value, p) }
        }
    }

    pub fn write32(&self, off: u16, value: u32) {
        if let Some(p) = self.at(off, 4) {
            // SAFETY: at() gives a cookie of these ports.
            unsafe { bindings::iowrite32(value, p) }
        }
    }

    /// Fill `words` from one 16-bit port.
    pub fn read16_rep(&self, off: u16, words: &mut [u16]) {
        if let Some(p) = self.at(off, 2) {
            // SAFETY: as in read8(); C writes as many words as there are.
            unsafe { bindings::ioread16_rep(p, words.as_mut_ptr().cast(), words.len() as _) }
        }
    }

    pub fn write16_rep(&self, off: u16, words: &[u16]) {
        if let Some(p) = self.at(off, 2) {
            // SAFETY: as in read8(); C reads as many words as there are.
            unsafe { bindings::iowrite16_rep(p, words.as_ptr().cast(), words.len() as _) }
        }
    }
}
