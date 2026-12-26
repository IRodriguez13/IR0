// SPDX-License-Identifier: GPL-3.0-only
//! Virtio 1.x devices: one transport type over PCI (x86) and MMIO (arm64),
//! the initialization sequence of 3.1.1, and the split virtqueue.

pub mod channel;
pub mod mmio;
pub mod pci;
pub mod queue;

use core::ffi::CStr;

use crate::bindings;
use crate::device::Device;
use crate::errno::{Result, EIO, ENODEV};

pub use channel::{Channel, Wait};
pub use queue::{Buf, Queue};

pub const F_VERSION_1: u64 = 1 << 32;
/// PCI configuration: the subsystem vendor id.
const REG_SUBSYSTEM_VENDOR: u8 = 0x2c;

const STATUS_ACKNOWLEDGE: u8 = 1;
const STATUS_DRIVER: u8 = 2;
const STATUS_DRIVER_OK: u8 = 4;
const STATUS_FEATURES_OK: u8 = 8;
const STATUS_FAILED: u8 = 128;
/// A reset takes effect when the status reads back 0 (PCI, 4.1.4.3.2).
const RESET_POLLS: u32 = 1_000_000;

/// The device types IR0 drives (virtio 1.x, 5).
pub const ID_NET: u32 = 1;
pub const ID_BLOCK: u32 = 2;
pub const ID_CONSOLE: u32 = 3;
pub const ID_9P: u32 = 9;
pub const ID_GPU: u32 = 16;
pub const ID_INPUT: u32 = 18;

/// Why a device interrupted, as far as the transport can tell.
#[derive(Clone, Copy)]
pub struct Cause {
    /// Its configuration changed, or may have.
    pub config: bool,
}

impl Cause {
    /// From the ISR status (4.1.4.5) or InterruptStatus (4.2.2): bit 0, a
    /// queue; bit 1, the configuration.
    fn of(status: u32) -> Option<Self> {
        (status != 0).then_some(Self { config: status & 2 != 0 })
    }
}

pub enum Transport {
    Pci(pci::PciTransport),
    Mmio(mmio::MmioTransport),
}

macro_rules! each {
    ($self:ident, $t:ident => $e:expr) => {
        match $self {
            Transport::Pci($t) => $e,
            Transport::Mmio($t) => $e,
        }
    };
}

impl Transport {
    pub fn device_id(&self) -> u32 {
        each!(self, t => t.device_id())
    }

    /// The vendor id of the virtio device: the PCI subsystem vendor, or
    /// the MMIO VendorID register.
    pub fn vendor_id(&self) -> u32 {
        match self {
            Transport::Pci(t) => t.function.read16(REG_SUBSYSTEM_VENDOR) as u32,
            Transport::Mmio(t) => t.vendor_id(),
        }
    }

    /// Add its virtioN device to /sys, below the PCI function that carries
    /// it (none for MMIO), driven by the transport's driver as Linux names it.
    pub fn add_device(&mut self) -> Option<Device> {
        let (parent, transport): (Option<Device>, &CStr) = match self {
            Transport::Pci(t) => (t.function.sysfs_device(), c"virtio-pci"),
            Transport::Mmio(_) => (None, c"virtio-mmio"),
        };
        // SAFETY: the parent is NULL or a registered device and the name a C
        // string; the C core returns NULL or a device it never frees.
        let dev = unsafe {
            Device::from_raw(bindings::virtio_device_register(
                parent.map_or(core::ptr::null_mut(), |p| p.as_raw()),
                self.device_id(),
                self.vendor_id(),
                transport.as_ptr(),
            ))
        };
        each!(self, t => t.sysfs = dev);
        dev
    }

    /// Its virtioN device in /sys, once add_device() made it.
    pub fn sysfs_device(&self) -> Option<Device> {
        each!(self, t => t.sysfs)
    }

    /// The IRQ the device raises; the driver requests a handler on it.
    pub fn irq(&self) -> u32 {
        each!(self, t => t.irq())
    }

    pub fn config_read32(&self, off: usize) -> u32 {
        each!(self, t => t.config_read32(off))
    }

    pub fn config_read8(&self, off: usize) -> u8 {
        each!(self, t => t.config_read8(off))
    }

    /// Device configuration that selects what the rest of it shows
    /// (virtio-input's select and subsel).
    pub fn config_write8(&self, off: usize, value: u8) {
        each!(self, t => t.config_write8(off, value))
    }

    /// Device configuration the driver writes (virtio-gpu's events_clear).
    pub fn config_write32(&self, off: usize, value: u32) {
        each!(self, t => t.config_write32(off, value))
    }

    pub fn notify(&self, queue: &Queue) {
        each!(self, t => t.notify(queue.index()))
    }

    /// First thing in the interrupt handler. None: another device on the
    /// line raised it, there is nothing to do.
    #[must_use]
    pub fn ack_interrupt(&self) -> Option<Cause> {
        each!(self, t => t.ack_interrupt())
    }

    /// Before the first queue: an IRQ for configuration changes alone, so
    /// that the queues' never has to ask. None: both come on irq().
    fn split_config_irq(&mut self) -> Option<u32> {
        match self {
            Transport::Pci(t) => t.split_config_irq(),
            Transport::Mmio(_) => None,
        }
    }

    fn status(&self) -> u8 {
        each!(self, t => t.status())
    }

    fn set_status(&self, status: u8) {
        each!(self, t => t.set_status(status))
    }

    /// Reset the device and wait until it says so (virtio 1.2, 2.4).
    /// Afterwards it neither owns nor writes the buffers it was given.
    /// Linux `vp_reset()` does the same and waits for status 0.
    pub fn reset(&self) -> Result {
        self.set_status(0);
        let mut polls = 0;
        while self.status() != 0 {
            polls += 1;
            if polls >= RESET_POLLS {
                return Err(EIO);
            }
            core::hint::spin_loop();
        }
        Ok(())
    }

    /// Reset the device and agree on features: those of `wanted` that it
    /// offers, VERSION_1 always. Returns the agreed set (3.1.1 steps 1-6).
    pub fn negotiate(&self, wanted: u64) -> Result<u64> {
        self.reset()?;
        self.set_status(STATUS_ACKNOWLEDGE);
        self.set_status(STATUS_ACKNOWLEDGE | STATUS_DRIVER);
        let offered = each!(self, t => t.device_features());
        if offered & F_VERSION_1 == 0 {
            self.set_status(STATUS_FAILED);
            return Err(ENODEV);
        }
        let agreed = offered & (wanted | F_VERSION_1);
        each!(self, t => t.set_driver_features(agreed));
        self.set_status(STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK);
        if self.status() & STATUS_FEATURES_OK == 0 {
            self.set_status(STATUS_FAILED);
            return Err(ENODEV);
        }
        Ok(agreed)
    }

    /// Queue `index`, as large as the device allows up to `max`.
    pub fn queue(&self, index: u16, max: u16) -> Result<Queue> {
        let offered = each!(self, t => t.queue_max(index));
        if offered == 0 {
            return Err(ENODEV);
        }
        let size = 1 << (offered.min(max).min(queue::MAX_SIZE).ilog2());
        let queue = Queue::new(index, size)?;
        each!(self, t => t.queue_enable(index, size, queue.addresses()))?;
        Ok(queue)
    }

    /// The driver is ready (3.1.1 step 8).
    pub fn ready(&self) {
        self.set_status(
            STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK,
        );
    }

    /// Something went wrong after negotiate(): the device gives up on us.
    pub fn fail(&self) {
        self.set_status(STATUS_FAILED);
    }
}
