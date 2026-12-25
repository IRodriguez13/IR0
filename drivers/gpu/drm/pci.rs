// SPDX-License-Identifier: GPL-3.0-only
//! The DRM drivers of PCI display functions: each claims functions by vendor
//! and device id. A new driver is a new row.

use core::ffi::CStr;

use crate::bochs;
use crate::errno::Result;
use crate::pci;

/// Vendor, device, the driver's Linux name and its probe.
const DRIVERS: &[(u16, u16, &CStr, fn(pci::Function) -> Result)] = &[
    (0x1234, 0x1111, c"bochs-drm", bochs::probe),
];

c_fn! {
    /// Bind every PCI function that a DRM driver claims. Returns how many.
    fn drm_pci_probe() -> i32 {
        let mut bound = 0;
        for f in pci::functions() {
            let (vendor, device) = (f.vendor(), f.device());
            let Some((_, _, name, probe)) =
                DRIVERS.iter().find(|(v, d, _, _)| *v == vendor && *d == device)
            else {
                continue;
            };
            if probe(f).is_err() {
                continue;
            }
            if let Some(dev) = f.sysfs_device() {
                let _ = dev.bind_driver(name);
            }
            bound += 1;
        }
        bound
    }
}
