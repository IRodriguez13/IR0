// SPDX-License-Identifier: GPL-3.0-only
//! Serial facade used by the Bluetooth UART transport.

use crate::bindings;

pub fn putchar(c: u8) {
    // SAFETY: the facade accepts any byte.
    unsafe { bindings::serial_putchar(c as core::ffi::c_char) }
}

/// 1 when a byte is waiting. Does not consume it.
pub fn rx_ready() -> bool {
    // SAFETY: the facade only reads the receiver status.
    unsafe { bindings::serial_rx_ready() != 0 }
}

/// Next received byte, or None when the receiver is empty.
pub fn try_read() -> Option<u8> {
    // SAFETY: the facade returns -1 or a byte in 0..=255.
    let v = unsafe { bindings::serial_try_read_char() };
    if v < 0 {
        None
    } else {
        Some(v as u8)
    }
}
