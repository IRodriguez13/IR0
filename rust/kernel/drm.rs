// SPDX-License-Identifier: GPL-3.0-only
//! DRM devices for Rust drivers (the core is C: drivers/gpu/drm).

use core::cell::UnsafeCell;
use core::ffi::CStr;
use core::ptr;

use crate::bindings;
use crate::errno::{from_c, Result};

pub use bindings::{DRIVER_ATOMIC, DRIVER_GEM, DRIVER_MODESET, DRIVER_RENDER};

/// What the driver tells userspace about itself (DRM_IOCTL_VERSION) and
/// the features it has.
pub struct Driver(bindings::drm_driver);

// SAFETY: only read after construction; the strings are 'static.
unsafe impl Sync for Driver {}

impl Driver {
    pub const fn new(
        name: &'static CStr,
        desc: &'static CStr,
        date: &'static CStr,
        version: (i32, i32, i32),
        features: u32,
    ) -> Self {
        Self(bindings::drm_driver {
            name: name.as_ptr(),
            desc: desc.as_ptr(),
            date: date.as_ptr(),
            major: version.0,
            minor: version.1,
            patchlevel: version.2,
            driver_features: features,
        })
    }
}

/// One DRM device; the C core keeps a pointer to it once registered.
pub struct Device(UnsafeCell<bindings::drm_device>);

// SAFETY: the core writes `index` once, in register(), before any other
// user; nothing else changes after that.
unsafe impl Sync for Device {}

impl Device {
    pub const fn new(driver: &'static Driver) -> Self {
        Self(UnsafeCell::new(bindings::drm_device {
            driver: &driver.0,
            dev_private: ptr::null_mut(),
            bus: ptr::null(),
            parent: ptr::null(),
            index: -1,
        }))
    }

    /// Publish the device as /dev/dri/cardN.
    pub fn register(&'static self) -> Result {
        // SAFETY: the device lives for ever, as drm_dev_register() needs.
        from_c(unsafe { bindings::drm_dev_register(self.0.get()) })
    }

    /// N of /dev/dri/cardN, once registered.
    pub fn index(&self) -> i32 {
        // SAFETY: see the Sync impl.
        unsafe { (*self.0.get()).index }
    }
}
