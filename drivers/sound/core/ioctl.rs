// SPDX-License-Identifier: GPL-3.0-only
//! ioctl(2) numbers (`<asm-generic/ioctl.h>`) and what the devices share.

use core::ffi::c_uchar;

const fn number(dir: u32, kind: u8, nr: u8, size: usize) -> u32 {
    dir << 30 | (size as u32) << 16 | (kind as u32) << 8 | nr as u32
}

pub const fn io(kind: u8, nr: u8) -> u32 {
    number(0, kind, nr, 0)
}

pub const fn iow(kind: u8, nr: u8, size: usize) -> u32 {
    number(1, kind, nr, size)
}

pub const fn ior(kind: u8, nr: u8, size: usize) -> u32 {
    number(2, kind, nr, size)
}

pub const fn iowr(kind: u8, nr: u8, size: usize) -> u32 {
    number(3, kind, nr, size)
}

/// `s` into a zeroed text field, cut to leave a NUL.
pub fn put_str(field: &mut [c_uchar], s: &str) {
    let n = s.len().min(field.len() - 1);
    field[..n].copy_from_slice(&s.as_bytes()[..n]);
}

/// The u32 at byte `off` of a struct of the ABI.
pub fn get32(raw: &[u8], off: usize) -> u32 {
    let mut b = [0u8; 4];
    b.copy_from_slice(&raw[off..off + 4]);
    u32::from_ne_bytes(b)
}

pub fn put32(raw: &mut [u8], off: usize, value: u32) {
    raw[off..off + 4].copy_from_slice(&value.to_ne_bytes());
}
