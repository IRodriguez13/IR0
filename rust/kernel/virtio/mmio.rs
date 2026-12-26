// SPDX-License-Identifier: GPL-3.0-only
//! virtio-mmio version 2 (virtio 1.x, 4.2.2): the registers of one device
//! and its interrupt line.

use crate::errno::{Result, ENODEV};
use crate::mmio::Regs;
use crate::virtio::Cause;

const MAGIC: usize = 0x000;
const VERSION: usize = 0x004;
const DEVICE_ID: usize = 0x008;
const VENDOR_ID: usize = 0x00c;
const DEVICE_FEATURES: usize = 0x010;
const DEVICE_FEATURES_SEL: usize = 0x014;
const DRIVER_FEATURES: usize = 0x020;
const DRIVER_FEATURES_SEL: usize = 0x024;
const QUEUE_SEL: usize = 0x030;
const QUEUE_NUM_MAX: usize = 0x034;
const QUEUE_NUM: usize = 0x038;
const QUEUE_READY: usize = 0x044;
const QUEUE_NOTIFY: usize = 0x050;
const INTERRUPT_STATUS: usize = 0x060;
const INTERRUPT_ACK: usize = 0x064;
const STATUS: usize = 0x070;
const QUEUE_DESC: usize = 0x080;
const QUEUE_DRIVER: usize = 0x090;
const QUEUE_DEVICE: usize = 0x0a0;
const CONFIG: usize = 0x100;
const MAGIC_VALUE: u32 = 0x7472_6976;
const MODERN: u32 = 2;
/// The registers before the device's own configuration.
pub const MIN_SIZE: usize = CONFIG;

pub struct MmioTransport {
    regs: Regs,
    irq: u32,
    pub(crate) sysfs: Option<crate::device::Device>,
}

impl MmioTransport {
    /// The device at `regs`, raising `irq`. ENODEV: no device there, an
    /// empty slot, or a legacy (version 1) one.
    pub fn new(regs: Regs, irq: u32) -> Result<Self> {
        if regs.read32(MAGIC) != MAGIC_VALUE
            || regs.read32(VERSION) != MODERN
            || regs.read32(DEVICE_ID) == 0
        {
            return Err(ENODEV);
        }
        Ok(Self { regs, irq, sysfs: None })
    }

    pub fn vendor_id(&self) -> u32 {
        self.regs.read32(VENDOR_ID)
    }

    pub fn device_id(&self) -> u32 {
        self.regs.read32(DEVICE_ID)
    }

    pub fn irq(&self) -> u32 {
        self.irq
    }

    pub fn status(&self) -> u8 {
        self.regs.read32(STATUS) as u8
    }

    pub fn set_status(&self, status: u8) {
        self.regs.write32(STATUS, status as u32);
    }

    pub fn device_features(&self) -> u64 {
        self.regs.write32(DEVICE_FEATURES_SEL, 0);
        let low = self.regs.read32(DEVICE_FEATURES) as u64;
        self.regs.write32(DEVICE_FEATURES_SEL, 1);
        low | (self.regs.read32(DEVICE_FEATURES) as u64) << 32
    }

    pub fn set_driver_features(&self, features: u64) {
        self.regs.write32(DRIVER_FEATURES_SEL, 0);
        self.regs.write32(DRIVER_FEATURES, features as u32);
        self.regs.write32(DRIVER_FEATURES_SEL, 1);
        self.regs.write32(DRIVER_FEATURES, (features >> 32) as u32);
    }

    pub fn config_read32(&self, off: usize) -> u32 {
        self.regs.read32(CONFIG + off)
    }

    pub fn config_read8(&self, off: usize) -> u8 {
        self.regs.read8(CONFIG + off)
    }

    pub fn config_write32(&self, off: usize, value: u32) {
        self.regs.write32(CONFIG + off, value);
    }

    pub fn config_write8(&self, off: usize, value: u8) {
        self.regs.write8(CONFIG + off, value);
    }

    pub fn queue_max(&self, index: u16) -> u16 {
        self.regs.write32(QUEUE_SEL, index as u32);
        if self.regs.read32(QUEUE_READY) != 0 {
            return 0;
        }
        self.regs.read32(QUEUE_NUM_MAX).min(u16::MAX as u32) as u16
    }

    pub fn queue_enable(&self, index: u16, size: u16, rings: (u64, u64, u64)) -> Result {
        self.regs.write32(QUEUE_SEL, index as u32);
        self.regs.write32(QUEUE_NUM, size as u32);
        self.regs.write64(QUEUE_DESC, rings.0);
        self.regs.write64(QUEUE_DRIVER, rings.1);
        self.regs.write64(QUEUE_DEVICE, rings.2);
        self.regs.write32(QUEUE_READY, 1);
        Ok(())
    }

    pub fn notify(&self, index: u16) {
        self.regs.write32(QUEUE_NOTIFY, index as u32);
    }

    /// Take the interrupt: the line stays raised until it is acknowledged.
    /// None: the device had not raised it.
    pub fn ack_interrupt(&self) -> Option<Cause> {
        let pending = self.regs.read32(INTERRUPT_STATUS);
        self.regs.write32(INTERRUPT_ACK, pending);
        Cause::of(pending)
    }
}
