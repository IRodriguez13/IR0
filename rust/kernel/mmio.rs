// SPDX-License-Identifier: GPL-3.0-only
//! Device memory through the public ioremap facade.

use crate::bindings;

pub fn map(phys: u64, size: usize) -> *mut u8 {
    // SAFETY: ioremap returns NULL or a kernel mapping of `size` bytes.
    unsafe { bindings::ioremap(phys as usize, size) as *mut u8 }
}

pub fn virt_to_phys(ptr: *const u8) -> u64 {
    // SAFETY: ptr is a direct-map or heap pointer the helper accepts.
    unsafe { bindings::ir0_rust_virt_to_phys(ptr as *const _) as u64 }
}

pub fn read8(base: *mut u8, off: usize) -> u8 {
    // SAFETY: base is an ioremap mapping and off is inside that mapping.
    unsafe { core::ptr::read_volatile(base.add(off)) }
}

pub fn read32(base: *mut u8, off: usize) -> u32 {
    // SAFETY: base is an ioremap mapping and off is inside that mapping.
    unsafe { core::ptr::read_volatile(base.add(off) as *const u32) }
}

pub fn write32(base: *mut u8, off: usize, value: u32) {
    // SAFETY: base is an ioremap mapping and off is inside that mapping.
    unsafe { core::ptr::write_volatile(base.add(off) as *mut u32, value) }
}

pub fn write64(base: *mut u8, off: usize, value: u64) {
    write32(base, off, value as u32);
    write32(base, off + 4, (value >> 32) as u32);
}
