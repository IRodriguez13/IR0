// SPDX-License-Identifier: GPL-3.0-only
//! PCI functions through the public config-space facade.

use crate::bindings;
use crate::errno::{Result, ENODEV, ENXIO};
use crate::irq::Msi;
use crate::mmio::Regs;

const REG_ID: u8 = 0x00;
const REG_COMMAND: u8 = 0x04;
const REG_STATUS: u8 = 0x06;
const REG_CLASS: u8 = 0x08;
const REG_BAR0: u8 = 0x10;
const REG_CAP_PTR: u8 = 0x34;
const STATUS_CAP_LIST: u16 = 1 << 4;
/// Capabilities sit after the 64-byte header, each at least 4 bytes long.
const CAP_MAX: usize = 48;
const BAR_COUNT: u8 = 6;
const REG_INTERRUPT_LINE: u8 = 0x3c;
const CAP_MSI: u8 = 0x05;
const MSI_CONTROL: u8 = 2;
const MSI_ADDRESS: u8 = 4;
const MSI_CONTROL_ENABLE: u16 = 1 << 0;
/// Multiple Message Enable: 0 is one message.
const MSI_CONTROL_MME: u16 = 7 << 4;
const MSI_CONTROL_64BIT: u16 = 1 << 7;
const CAP_MSIX: u8 = 0x11;
const MSIX_CONTROL: u8 = 2;
const MSIX_TABLE: u8 = 4;
const MSIX_CONTROL_SIZE: u16 = 0x7ff;
const MSIX_CONTROL_MASKALL: u16 = 1 << 14;
const MSIX_CONTROL_ENABLE: u16 = 1 << 15;
const MSIX_ENTRY_SIZE: usize = 16;
const MSIX_ENTRY_ADDR: usize = 0;
const MSIX_ENTRY_DATA: usize = 8;
const MSIX_ENTRY_CTRL: usize = 12;
const MSIX_ENTRY_MASKED: u32 = 1;

const COMMAND_IO: u32 = 1 << 0;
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
    /// Its device in /sys, made by the PCI scan at boot.
    pub fn sysfs_device(&self) -> Option<crate::device::Device> {
        // SAFETY: the PCI core returns NULL or a device it never frees.
        unsafe { crate::device::Device::from_raw(bindings::pci_get_device(self.bus, self.slot, self.func)) }
    }

    pub fn read32(&self, offset: u8) -> u32 {
        // SAFETY: the facade accepts any bus/slot/func/offset.
        unsafe { bindings::pci_config_read(self.bus, self.slot, self.func, offset) }
    }

    pub fn vendor(&self) -> u16 {
        self.read32(REG_ID) as u16
    }

    pub fn device(&self) -> u16 {
        (self.read32(REG_ID) >> 16) as u16
    }

    /// Class, subclass and programming interface: 0xccsspp.
    pub fn class(&self) -> u32 {
        self.read32(REG_CLASS) >> 8
    }

    pub fn read8(&self, offset: u8) -> u8 {
        (self.read32(offset) >> ((offset & 3) * 8)) as u8
    }

    pub fn read16(&self, offset: u8) -> u16 {
        (self.read32(offset) >> ((offset & 2) * 8)) as u16
    }

    /// The other half of the dword is written back as it reads: not for a
    /// register beside write-one-to-clear bits (the status register).
    pub fn write16(&self, offset: u8, value: u16) {
        let shift = (offset & 2) * 8;
        let dword = self.read32(offset) & !(0xffff << shift) | (value as u32) << shift;
        self.write32(offset, dword);
    }

    fn write32(&self, offset: u8, value: u32) {
        // SAFETY: the facade accepts any address; the function exists.
        unsafe { bindings::pci_config_write(self.bus, self.slot, self.func, offset, value) }
    }

    /// The capability list: (id, offset in config space) of each.
    pub fn capabilities(&self) -> impl Iterator<Item = (u8, u8)> + '_ {
        let mut next = if self.read16(REG_STATUS) & STATUS_CAP_LIST != 0 {
            self.read8(REG_CAP_PTR) & !3
        } else {
            0
        };
        (0..CAP_MAX).map_while(move |_| {
            let at = next;
            if at < 0x40 {
                return None;
            }
            next = self.read8(at + 1) & !3;
            Some((self.read8(at), at))
        })
    }

    /// The address in memory BAR `n`, of either width. None: an I/O port,
    /// not assigned, or the upper half of a 64-bit BAR.
    pub fn bar(&self, n: u8) -> Option<u64> {
        if n >= BAR_COUNT {
            return None;
        }
        let low = self.read32(REG_BAR0 + 4 * n);
        if low & BAR_IO != 0 {
            return None;
        }
        let mut addr = (low & !0xf) as u64;
        if low & BAR_64BIT != 0 && n + 1 < BAR_COUNT {
            addr |= (self.read32(REG_BAR0 + 4 * (n + 1)) as u64) << 32;
        }
        (addr != 0).then_some(addr)
    }

    /// The first port of BAR `n`. None: memory, or not assigned.
    pub fn io_bar(&self, n: u8) -> Option<u16> {
        if n >= BAR_COUNT {
            return None;
        }
        let bar = self.read32(REG_BAR0 + 4 * n);
        let port = (bar & !0x3) as u16;
        (bar & BAR_IO != 0 && port != 0).then_some(port)
    }

    /// The line the firmware routed its INTx pin to.
    pub fn irq_line(&self) -> Option<u32> {
        let line = self.read8(REG_INTERRUPT_LINE);
        (line != 0 && line != 0xff).then_some(line as u32)
    }

    /// Raise `msi` instead of the INTx line. ENODEV: it cannot.
    pub fn enable_msi(&self, msi: &Msi) -> Result {
        let (_, cap) = self.capabilities().find(|&(id, _)| id == CAP_MSI).ok_or(ENODEV)?;
        let control = self.read16(cap + MSI_CONTROL) & !(MSI_CONTROL_MME | MSI_CONTROL_ENABLE);
        let (address, data) = msi.message();
        self.write16(cap + MSI_CONTROL, control);
        self.write32(cap + MSI_ADDRESS, address as u32);
        let data_at = if control & MSI_CONTROL_64BIT != 0 {
            self.write32(cap + MSI_ADDRESS + 4, (address >> 32) as u32);
            cap + MSI_ADDRESS + 8
        } else if address >> 32 == 0 {
            cap + MSI_ADDRESS + 4
        } else {
            return Err(ENXIO);
        };
        self.write16(data_at, data as u16);
        self.write16(cap + MSI_CONTROL, control | MSI_CONTROL_ENABLE);
        Ok(())
    }

    /// The function's MSI-X table. ENODEV: it has none.
    pub fn msix(&self) -> Result<Msix> {
        let (_, cap) = self.capabilities().find(|&(id, _)| id == CAP_MSIX).ok_or(ENODEV)?;
        let entries = (self.read16(cap + MSIX_CONTROL) & MSIX_CONTROL_SIZE) + 1;
        let table = self.read32(cap + MSIX_TABLE);
        let base = self.bar((table & 7) as u8).ok_or(ENXIO)?;
        let table = Regs::map(base + (table & !7) as u64, entries as usize * MSIX_ENTRY_SIZE)?;
        Ok(Msix {
            function: *self,
            cap,
            table,
            entries,
        })
    }

    /// Let the function answer at its memory BARs and use DMA.
    pub fn enable(&self) {
        self.set_command(COMMAND_MEMORY | COMMAND_MASTER);
    }

    /// The same for a function with I/O ports.
    pub fn enable_io(&self) {
        self.set_command(COMMAND_IO | COMMAND_MASTER);
    }

    fn set_command(&self, bits: u32) {
        // The status bits in the high half are cleared by ones: they get zeros.
        let command = self.read32(REG_COMMAND) & 0xffff;
        self.write32(REG_COMMAND, command | bits);
    }
}

/// A function's MSI-X table: each entry sends one message.
pub struct Msix {
    function: Function,
    cap: u8,
    table: Regs,
    entries: u16,
}

impl Msix {
    pub fn entries(&self) -> u16 {
        self.entries
    }

    /// Entry `entry` raises `msi`, and is unmasked.
    pub fn route(&self, entry: u16, msi: &Msi) -> Result {
        if entry >= self.entries {
            return Err(ENXIO);
        }
        let at = entry as usize * MSIX_ENTRY_SIZE;
        let (address, data) = msi.message();
        self.table.write32(at + MSIX_ENTRY_CTRL, MSIX_ENTRY_MASKED);
        self.table.write64(at + MSIX_ENTRY_ADDR, address);
        self.table.write32(at + MSIX_ENTRY_DATA, data);
        self.table.write32(at + MSIX_ENTRY_CTRL, 0);
        Ok(())
    }

    /// Send messages instead of the INTx line.
    pub fn enable(&self) {
        let control = self.function.read16(self.cap + MSIX_CONTROL);
        let control = control & !MSIX_CONTROL_MASKALL | MSIX_CONTROL_ENABLE;
        self.function.write16(self.cap + MSIX_CONTROL, control);
    }

    /// Send nothing: before the IRQs of the entries are freed.
    pub fn disable(&self) {
        let control = self.function.read16(self.cap + MSIX_CONTROL);
        self.function.write16(self.cap + MSIX_CONTROL, control & !MSIX_CONTROL_ENABLE);
    }
}

/// The functions of class `class` (0xccsspp), from the scan at boot.
pub fn by_class(class: u32) -> impl Iterator<Item = Function> {
    let mut from = core::ptr::null_mut();
    core::iter::from_fn(move || {
        let (mut bus, mut slot, mut func) = (0, 0, 0);
        // SAFETY: from is NULL or what C returned before; the rest are locals.
        from = unsafe { bindings::pci_get_class(class, from, &mut bus, &mut slot, &mut func) };
        (!from.is_null()).then_some(Function { bus, slot, func })
    })
    .fuse()
}

/// Every function the scan at boot found (pci_init()). Asking its list, not
/// the bus: each configuration access of a guest is an exit to its host, and
/// 65536 of them take a second.
pub fn functions() -> impl Iterator<Item = Function> {
    (0..=u16::MAX)
        .map(|n| Function {
            bus: (n >> 8) as u8,
            slot: (n >> 3) as u8 & 0x1f,
            func: n as u8 & 0x7,
        })
        .filter(|f| f.sysfs_device().is_some())
}
