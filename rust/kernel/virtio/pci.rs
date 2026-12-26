// SPDX-License-Identifier: GPL-3.0-only
//! virtio over PCI, the modern interface (virtio 1.x, 4.1): the structures
//! that vendor capabilities point at, and one MSI-X vector per device, or its
//! INTx line without one (Linux vp_find_vqs()).

use crate::errno::{Result, EIO, ENODEV, ENXIO};
use crate::irq::Msi;
use crate::mmio::Regs;
use crate::pci::{Function, Msix};
use crate::virtio::Cause;

const VENDOR: u16 = 0x1af4;
/// Transitional devices: 0x1000..=0x103f, the type in the subsystem id.
const TRANSITIONAL_FIRST: u16 = 0x1000;
const TRANSITIONAL_LAST: u16 = 0x103f;
/// Modern-only devices: 0x1040 + the type.
const MODERN_BASE: u16 = 0x1040;
const MODERN_LAST: u16 = 0x107f;
const REG_SUBSYSTEM_ID: u8 = 0x2e;

const CAP_VENDOR: u8 = 0x09;
const CAP_CFG_TYPE: u8 = 3;
const CAP_BAR: u8 = 4;
const CAP_OFFSET: u8 = 8;
const CAP_LENGTH: u8 = 12;
const CAP_NOTIFY_MULTIPLIER: u8 = 16;
const CFG_COMMON: u8 = 1;
const CFG_NOTIFY: u8 = 2;
const CFG_ISR: u8 = 3;
const CFG_DEVICE: u8 = 4;

// struct virtio_pci_common_cfg
const DEVICE_FEATURE_SELECT: usize = 0x00;
const DEVICE_FEATURE: usize = 0x04;
const DRIVER_FEATURE_SELECT: usize = 0x08;
const DRIVER_FEATURE: usize = 0x0c;
const MSIX_CONFIG: usize = 0x10;
const DEVICE_STATUS: usize = 0x14;
const QUEUE_SELECT: usize = 0x16;
const QUEUE_SIZE: usize = 0x18;
const QUEUE_MSIX_VECTOR: usize = 0x1a;
const QUEUE_ENABLE: usize = 0x1c;
const QUEUE_NOTIFY_OFF: usize = 0x1e;
const QUEUE_DESC: usize = 0x20;
const QUEUE_DRIVER: usize = 0x28;
const QUEUE_DEVICE: usize = 0x30;
const COMMON_SIZE: usize = 0x38;
const NO_VECTOR: u16 = 0xffff;
/// Every queue shares MSI-X entry 0, and so does the configuration change
/// unless split_config_irq() gave it entry 1.
const VECTOR: u16 = 0;
const CONFIG_VECTOR: u16 = 1;

pub struct PciTransport {
    pub(crate) function: Function,
    pub(crate) sysfs: Option<crate::device::Device>,
    device_id: u32,
    common: Regs,
    notify: Regs,
    notify_multiplier: u32,
    device: Option<Regs>,
    interrupt: Interrupt,
}

/// How the device interrupts.
enum Interrupt {
    /// A message of its own, through its MSI-X table.
    Message { msix: Msix, msi: Msi, config: Option<Msi> },
    /// Its INTx pin, on a line that other functions may raise too. The ISR
    /// status byte tells: not 0 when this device did, and reading it lowers
    /// the pin.
    Line { irq: u32, isr: Regs },
}

impl Interrupt {
    /// A device has no MSI-X capability in QEMU with vectors=0, which is
    /// what -nic gives, and in VirtualBox.
    fn of(function: &Function, isr: Option<Regs>) -> Result<Self> {
        let message = || -> Result<Self> {
            Ok(Self::Message { msix: function.msix()?, msi: Msi::alloc()?, config: None })
        };
        message().or_else(|_| {
            let irq = function.irq_line().ok_or(ENXIO)?;
            Ok(Self::Line { irq, isr: isr.ok_or(ENODEV)? })
        })
    }
}

/// The virtio device type of `f`, if it is a virtio device.
pub fn device_type(f: &Function) -> Option<u32> {
    if f.vendor() != VENDOR {
        return None;
    }
    match f.device() {
        d @ MODERN_BASE..=MODERN_LAST => Some((d - MODERN_BASE) as u32),
        TRANSITIONAL_FIRST..=TRANSITIONAL_LAST => Some(f.read16(REG_SUBSYSTEM_ID) as u32),
        _ => None,
    }
}

impl PciTransport {
    /// Map the structures of `function` and find its interrupt. ENODEV: not
    /// a modern virtio device. ENXIO: it has nothing to interrupt with.
    pub fn new(function: Function) -> Result<Self> {
        let device_id = device_type(&function).ok_or(ENODEV)?;
        let mut common = None;
        let mut notify = None;
        let mut device = None;
        let mut isr = None;
        let mut notify_multiplier = 0;
        for (id, cap) in function.capabilities() {
            if id != CAP_VENDOR {
                continue;
            }
            let kind = function.read8(cap + CAP_CFG_TYPE);
            let Some(bar) = function.bar(function.read8(cap + CAP_BAR)) else {
                continue;
            };
            let base = bar + function.read32(cap + CAP_OFFSET) as u64;
            let len = function.read32(cap + CAP_LENGTH) as usize;
            match kind {
                CFG_COMMON if common.is_none() && len >= COMMON_SIZE => {
                    common = Some(Regs::map(base, len)?)
                }
                CFG_NOTIFY if notify.is_none() => {
                    notify_multiplier = function.read32(cap + CAP_NOTIFY_MULTIPLIER);
                    notify = Some(Regs::map(base, len)?)
                }
                CFG_ISR if isr.is_none() && len > 0 => isr = Some(Regs::map(base, len)?),
                CFG_DEVICE if device.is_none() => device = Some(Regs::map(base, len)?),
                _ => {}
            }
        }
        let (Some(common), Some(notify)) = (common, notify) else {
            return Err(ENODEV);
        };
        let interrupt = Interrupt::of(&function, isr)?;
        function.enable();
        Ok(Self {
            function,
            sysfs: None,
            device_id,
            common,
            notify,
            notify_multiplier,
            device,
            interrupt,
        })
    }

    pub fn device_id(&self) -> u32 {
        self.device_id
    }

    pub fn irq(&self) -> u32 {
        match &self.interrupt {
            Interrupt::Message { msi, .. } => msi.irq(),
            Interrupt::Line { irq, .. } => *irq,
        }
    }

    pub fn status(&self) -> u8 {
        self.common.read8(DEVICE_STATUS)
    }

    pub fn set_status(&self, status: u8) {
        self.common.write8(DEVICE_STATUS, status);
    }

    pub fn device_features(&self) -> u64 {
        self.common.write32(DEVICE_FEATURE_SELECT, 0);
        let low = self.common.read32(DEVICE_FEATURE) as u64;
        self.common.write32(DEVICE_FEATURE_SELECT, 1);
        low | (self.common.read32(DEVICE_FEATURE) as u64) << 32
    }

    pub fn set_driver_features(&self, features: u64) {
        self.common.write32(DRIVER_FEATURE_SELECT, 0);
        self.common.write32(DRIVER_FEATURE, features as u32);
        self.common.write32(DRIVER_FEATURE_SELECT, 1);
        self.common.write32(DRIVER_FEATURE, (features >> 32) as u32);
    }

    pub fn config_read32(&self, off: usize) -> u32 {
        self.device.map_or(!0, |d| d.read32(off))
    }

    pub fn config_read8(&self, off: usize) -> u8 {
        self.device.map_or(!0, |d| d.read8(off))
    }

    pub fn config_write32(&self, off: usize, value: u32) {
        if let Some(d) = self.device {
            d.write32(off, value);
        }
    }

    pub fn config_write8(&self, off: usize, value: u8) {
        if let Some(d) = self.device {
            d.write8(off, value);
        }
    }

    pub fn queue_max(&self, index: u16) -> u16 {
        self.common.write16(QUEUE_SELECT, index);
        if self.common.read16(QUEUE_ENABLE) != 0 {
            return 0;
        }
        self.common.read16(QUEUE_SIZE)
    }

    /// Route the configuration interrupt and the device's messages before
    /// the first queue: the vector must be set while it is disabled.
    fn route_vector(&self, msix: &Msix, msi: &Msi, config: Option<&Msi>) -> Result {
        msix.route(VECTOR, msi)?;
        if let Some(config) = config {
            msix.route(CONFIG_VECTOR, config)?;
        }
        msix.enable();
        self.common.write16(MSIX_CONFIG, if config.is_some() { CONFIG_VECTOR } else { VECTOR });
        if self.common.read16(MSIX_CONFIG) == NO_VECTOR {
            return Err(EIO);
        }
        Ok(())
    }

    pub fn queue_enable(&self, index: u16, size: u16, rings: (u64, u64, u64)) -> Result {
        if let (0, Interrupt::Message { msix, msi, config }) = (index, &self.interrupt) {
            self.route_vector(msix, msi, config.as_ref())?;
        }
        self.common.write16(QUEUE_SELECT, index);
        self.common.write16(QUEUE_SIZE, size);
        // The reset left every queue at NO_VECTOR, as the line wants it.
        if let Interrupt::Message { .. } = self.interrupt {
            self.common.write16(QUEUE_MSIX_VECTOR, VECTOR);
            if self.common.read16(QUEUE_MSIX_VECTOR) == NO_VECTOR {
                return Err(EIO);
            }
        }
        self.common.write64(QUEUE_DESC, rings.0);
        self.common.write64(QUEUE_DRIVER, rings.1);
        self.common.write64(QUEUE_DEVICE, rings.2);
        self.common.write16(QUEUE_ENABLE, 1);
        Ok(())
    }

    pub fn notify(&self, index: u16) {
        self.common.write16(QUEUE_SELECT, index);
        let off = self.common.read16(QUEUE_NOTIFY_OFF) as usize * self.notify_multiplier as usize;
        self.notify.write16(off, index);
    }

    /// Only the device's own messages come, and need no acknowledgement; on
    /// a line, None says that another function raised it. The message does
    /// not tell its cause: with one for both, it may be the configuration.
    pub fn ack_interrupt(&self) -> Option<Cause> {
        match &self.interrupt {
            Interrupt::Message { config, .. } => Some(Cause { config: config.is_none() }),
            Interrupt::Line { isr, .. } => Cause::of(isr.read8(0) as u32),
        }
    }

    /// Give configuration changes a message of their own, before the first
    /// queue: its IRQ, or None where they come with the queues'.
    pub fn split_config_irq(&mut self) -> Option<u32> {
        match &mut self.interrupt {
            Interrupt::Message { msix, config, .. } if msix.entries() > CONFIG_VECTOR => {
                *config = Msi::alloc().ok();
                config.as_ref().map(|msi| msi.irq())
            }
            _ => None,
        }
    }

    /// Stop the messages, before the IRQ is freed.
    pub fn shutdown(&self) {
        self.set_status(0);
        if let Interrupt::Message { msix, .. } = &self.interrupt {
            msix.disable();
        }
    }
}
