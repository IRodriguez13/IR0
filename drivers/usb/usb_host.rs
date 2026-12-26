// SPDX-License-Identifier: GPL-3.0-only
//! USB host controllers on PCI: the xHCI ones are driven.

use crate::klog;
use crate::pci;
use crate::usb_core;
use crate::xhci;

/// Class 0x0c (serial bus), subclass 0x03 (USB).
const CLASS_USB: u32 = 0x0c03;
const PROG_IF_XHCI: u32 = 0x30;

fn controllers() -> impl Iterator<Item = pci::Function> {
    pci::functions().filter(|f| f.class() >> 8 == CLASS_USB)
}

c_fn! {
    fn ir0_usb_host_init() -> i32 {
        if let Err(err) = usb_core::register() {
            return err.to_c();
        }
        let driven = controllers()
            .filter(|f| f.class() & 0xff == PROG_IF_XHCI && xhci::probe(f).is_ok())
            .count();
        klog::info(
            c"USB",
            format_args!("Host init: {} controller(s), {driven} driven", controllers().count()),
        );
        if driven == 0 {
            return 0;
        }
        xhci::start_thread().map_or_else(|err| err.to_c(), |_| 0)
    }

    fn ir0_usb_host_controller_count() -> i32 {
        controllers().count() as i32
    }
}
