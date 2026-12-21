// SPDX-License-Identifier: GPL-3.0-only
//! PCI config reads through the public facade.

use crate::bindings;

pub fn config_read(bus: u8, slot: u8, func: u8, offset: u8) -> u32 {
    // SAFETY: the facade accepts any bus/slot/func/offset and returns the dword.
    unsafe { bindings::pci_config_read(bus, slot, func, offset) }
}

pub fn config_write(bus: u8, slot: u8, func: u8, offset: u8, value: u32) {
    // SAFETY: the facade writes the dword the caller supplies.
    unsafe { bindings::pci_config_write(bus, slot, func, offset, value) }
}
