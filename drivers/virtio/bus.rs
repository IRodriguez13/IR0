// SPDX-License-Identifier: GPL-3.0-only
//! The virtio bus: find devices on PCI or where the platform says they
//! are, and give each to the driver of its type.

use core::ffi::CStr;

use crate::errno::{Result, ENODEV};
use crate::mmio::Regs;
use crate::pci;
use crate::virtio::mmio::{self, MmioTransport};
use crate::virtio::pci::{device_type, PciTransport};
use crate::virtio::{Transport, ID_9P, ID_BLOCK, ID_CONSOLE, ID_GPU, ID_INPUT};
use crate::{virtio_blk, virtio_console, virtio_gpu, virtio_input, virtio_p9};
#[cfg(ir0_virtio_net)]
use crate::{virtio::ID_NET, virtio_net};

/// The driver of each device type, with its Linux name. A new driver is a
/// new row.
const DRIVERS: &[(u32, &CStr, fn(Transport) -> Result)] = &[
    (ID_BLOCK, c"virtio_blk", virtio_blk::probe),
    (ID_CONSOLE, c"virtio_console", virtio_console::probe),
    (ID_9P, c"9pnet_virtio", virtio_p9::probe),
    (ID_GPU, c"virtio_gpu", virtio_gpu::probe),
    (ID_INPUT, c"virtio_input", virtio_input::probe),
    #[cfg(ir0_virtio_net)]
    (ID_NET, c"virtio_net", virtio_net::probe),
];

/// Add the virtioN device below its transport's, then let the driver of
/// its type probe it.
fn bind(mut transport: Transport) -> Result {
    let id = transport.device_id();
    let (_, name, probe) = DRIVERS.iter().find(|(d, _, _)| *d == id).ok_or(ENODEV)?;
    let dev = transport.add_device();
    probe(transport)?;
    if let Some(dev) = dev {
        let _ = dev.bind_driver(name);
    }
    Ok(())
}

fn has_driver(id: u32) -> bool {
    DRIVERS.iter().any(|(d, _, _)| *d == id)
}

c_fn! {
    /// Bind every virtio PCI function that has a driver. Returns how many.
    fn virtio_pci_probe() -> i32 {
        let mut bound = 0;
        for f in pci::functions() {
            if !device_type(&f).is_some_and(has_driver) {
                continue;
            }
            if PciTransport::new(f).map(Transport::Pci).and_then(bind).is_ok() {
                bound += 1;
            }
        }
        bound
    }

    /// The platform found a virtio-mmio device: registers at `base`, `size`
    /// bytes, raising `irq`. 0, or a negative errno.
    fn virtio_mmio_add(base: u64, size: u64, irq: u32) -> i32 {
        let add = || -> Result {
            if size < mmio::MIN_SIZE as u64 {
                return Err(ENODEV);
            }
            let regs = Regs::map(base, size as usize)?;
            bind(Transport::Mmio(MmioTransport::new(regs, irq)?))
        };
        crate::errno::to_c(add())
    }
}
