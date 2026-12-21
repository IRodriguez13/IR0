// SPDX-License-Identifier: GPL-3.0-only
//! PCI functions through the public config-space facade.

use crate::bindings;

const REG_ID: u8 = 0x00;
const REG_COMMAND: u8 = 0x04;
const REG_CLASS: u8 = 0x08;
const REG_BAR0: u8 = 0x10;

const COMMAND_MEMORY: u32 = 1 << 1;
const COMMAND_MASTER: u32 = 1 << 2;

const BAR_IO: u32 = 1 << 0;
const BAR_64BIT: u32 = 1 << 2;

/// A function that answers on the bus.
#[derive(Clone, Copy)]
pub struct Function {
    pub bus: u8,
    pub slot: u8,
    pub func: u8,
}

impl Function {
    fn read(&self, offset: u8) -> u32 {
        // SAFETY: the facade accepts any bus/slot/func/offset.
        unsafe { bindings::pci_config_read(self.bus, self.slot, self.func, offset) }
    }

    pub fn vendor(&self) -> u16 {
        self.read(REG_ID) as u16
    }

    pub fn device(&self) -> u16 {
        (self.read(REG_ID) >> 16) as u16
    }

    /// Class, subclass and programming interface: 0xccsspp.
    pub fn class(&self) -> u32 {
        self.read(REG_CLASS) >> 8
    }

    pub fn bar0(&self) -> u32 {
        self.read(REG_BAR0)
    }

    /// The address in BAR 0. None: an I/O port, or not assigned.
    pub fn bar0_memory(&self) -> Option<u64> {
        let low = self.bar0();
        let mut addr = (low & !0xf) as u64;

        if low & BAR_IO != 0 {
            return None;
        }
        if low & BAR_64BIT != 0 {
            addr |= (self.read(REG_BAR0 + 4) as u64) << 32;
        }
        (addr != 0).then_some(addr)
    }

    /// Let the function answer at its memory BARs and use DMA.
    pub fn enable(&self) {
        let command = self.read(REG_COMMAND) & 0xffff;
        let command = command | COMMAND_MEMORY | COMMAND_MASTER;

        // SAFETY: the facade accepts any address; the function exists. The
        // status bits in the high half are cleared by ones: they get zeros.
        unsafe {
            bindings::pci_config_write(self.bus, self.slot, self.func, REG_COMMAND, command)
        }
    }
}

/// Every function there is.
pub fn functions() -> impl Iterator<Item = Function> {
    (0..=u16::MAX)
        .map(|n| Function {
            bus: (n >> 8) as u8,
            slot: (n >> 3) as u8 & 0x1f,
            func: n as u8 & 0x7,
        })
        .filter(|f| !matches!(f.read(REG_ID), 0 | u32::MAX))
}
