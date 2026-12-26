// SPDX-License-Identifier: GPL-3.0-only
//! USB host controllers on PCI, and the first device behind an xHCI.

use core::fmt::Write;

use crate::errno::{Result, EINVAL, ENODEV};
use crate::klog;
use crate::pci;
use crate::sync::Mutex;
use crate::xhci;

const MAX_CONTROLLERS: usize = 24;
/// Class 0x0c (serial bus), subclass 0x03 (USB).
const CLASS_USB: u32 = 0x0c03;
const PROG_IF_XHCI: u32 = 0x30;

struct Host {
    controllers: [Option<pci::Function>; MAX_CONTROLLERS],
    device: Option<xhci::Device>,
}

static HOST: Mutex<Host> = Mutex::new(Host {
    controllers: [None; MAX_CONTROLLERS],
    device: None,
});

impl Host {
    fn controllers(&self) -> impl Iterator<Item = &pci::Function> {
        self.controllers.iter().flatten()
    }

    fn scan(&mut self) {
        let found = pci::functions().filter(|f| f.class() >> 8 == CLASS_USB);

        self.controllers = [None; MAX_CONTROLLERS];
        for (slot, function) in self.controllers.iter_mut().zip(found) {
            *slot = Some(function);
        }
        // Every one of them may have keyboards and pointers.
        let device = self
            .controllers()
            .filter(|f| f.class() & 0xff == PROG_IF_XHCI)
            .fold(None, |first, f| {
                let device = xhci::probe(f).ok();
                first.or(device)
            });
        self.device = device;
    }

    fn device(&self) -> Result<&xhci::Device> {
        self.device.as_ref().ok_or(ENODEV)
    }

    /// 16 bits of the device descriptor.
    fn field(&self, off: usize) -> Result<u16> {
        let desc = &self.device()?.descriptor;

        Ok(u16::from_le_bytes([desc[off], desc[off + 1]]))
    }
}

c_fn! {
    fn ir0_usb_host_init() -> i32 {
        let mut host = HOST.lock();

        host.scan();
        klog::info(
            c"USB",
            format_args!(
                "Host init: {} controller(s), device enumerated={}",
                host.controllers().count(),
                host.device.is_some() as u32
            ),
        );
        0
    }

    fn ir0_usb_host_controller_count() -> i32 {
        HOST.lock().controllers().count() as i32
    }

    fn ir0_usb_device_enumerated() -> i32 {
        HOST.lock().device.is_some() as i32
    }
}

c_show! {
    /// The port path of the device in sysfs.
    fn ir0_usb_topology_name(out) {
        let _ = write!(out, "1-{}", HOST.lock().device()?.port);
        Ok(())
    }

    fn ir0_usb_sysfs_id_vendor(out) {
        let _ = writeln!(out, "{:04x}", HOST.lock().field(8)?);
        Ok(())
    }

    fn ir0_usb_sysfs_id_product(out) {
        let _ = writeln!(out, "{:04x}", HOST.lock().field(10)?);
        Ok(())
    }

    fn ir0_usb_sysfs_busnum(out) {
        HOST.lock().device()?;
        let _ = writeln!(out, "1");
        Ok(())
    }

    fn ir0_usb_sysfs_devnum(out) {
        HOST.lock().device()?;
        let _ = writeln!(out, "1");
        Ok(())
    }
}

c_read! {
    fn ir0_usb_device_descriptor(out) {
        let host = HOST.lock();
        let desc = &host.device()?.descriptor;

        out.get_mut(..desc.len()).ok_or(EINVAL)?.copy_from_slice(desc);
        Ok(desc.len())
    }
}
