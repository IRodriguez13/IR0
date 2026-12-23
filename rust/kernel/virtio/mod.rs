// SPDX-License-Identifier: GPL-3.0-only
//! Virtio 1.x devices: one transport type over PCI (x86) and MMIO (arm64),
//! the initialization sequence of 3.1.1, and the split virtqueue.

pub mod channel;
pub mod mmio;
pub mod pci;
pub mod queue;

use crate::errno::{Result, EIO, ENODEV};

pub use channel::{Channel, Wait};
pub use queue::{Buf, Queue};

pub const F_VERSION_1: u64 = 1 << 32;

const STATUS_ACKNOWLEDGE: u8 = 1;
const STATUS_DRIVER: u8 = 2;
const STATUS_DRIVER_OK: u8 = 4;
const STATUS_FEATURES_OK: u8 = 8;
const STATUS_FAILED: u8 = 128;
/// A reset takes effect when the status reads back 0 (PCI, 4.1.4.3.2).
const RESET_POLLS: u32 = 1_000_000;

/// The device types IR0 drives (virtio 1.x, 5).
pub const ID_BLOCK: u32 = 2;
pub const ID_9P: u32 = 9;
pub const ID_GPU: u32 = 16;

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

    /// The IRQ the device raises; the driver requests a handler on it.
    pub fn irq(&self) -> u32 {
        each!(self, t => t.irq())
    }

    pub fn config_read32(&self, off: usize) -> u32 {
        each!(self, t => t.config_read32(off))
    }

    pub fn notify(&self, queue: &Queue) {
        each!(self, t => t.notify(queue.index()))
    }

    /// First thing in the interrupt handler.
    pub fn ack_interrupt(&self) {
        each!(self, t => t.ack_interrupt())
    }

    fn status(&self) -> u8 {
        each!(self, t => t.status())
    }

    fn set_status(&self, status: u8) {
        each!(self, t => t.set_status(status))
    }

    /// Reset the device and agree on features: those of `wanted` that it
    /// offers, VERSION_1 always. Returns the agreed set (3.1.1 steps 1-6).
    pub fn negotiate(&self, wanted: u64) -> Result<u64> {
        self.set_status(0);
        let mut polls = 0;
        while self.status() != 0 {
            polls += 1;
            if polls >= RESET_POLLS {
                return Err(EIO);
            }
            core::hint::spin_loop();
        }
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
