// SPDX-License-Identifier: GPL-3.0-only
//! DRM devices for Rust drivers (the core is C: drivers/gpu/drm).

use core::cell::UnsafeCell;
use core::ffi::CStr;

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

/// DRM_FORMAT_XRGB8888 (drm_fourcc.h: fourcc_code('X', 'R', '2', '4')).
pub const FORMAT_XRGB8888: u32 = u32::from_le_bytes(*b"XR24");

impl Device {
    pub const fn new(driver: &'static Driver) -> Self {
        // SAFETY: drm_device is plain C data; all zeroes is its empty state.
        let mut raw: bindings::drm_device = unsafe { core::mem::zeroed() };
        raw.driver = &driver.0;
        raw.index = -1;
        Self(UnsafeCell::new(raw))
    }

    /// Add `output` (before register()): its primary plane scans out
    /// `formats`.
    pub fn add_output(&'static self, output: &'static Output, formats: &'static [u32]) -> Result {
        // SAFETY: both live for ever; registration has not happened, so the
        // core is not reading the device yet.
        from_c(unsafe {
            bindings::drm_output_init(self.0.get(), output.0.get(), formats.as_ptr(), formats.len() as u32)
        })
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

/// A CRTC with its planes, encoder and connector (struct drm_output).
pub struct Output(UnsafeCell<bindings::drm_output>);

// SAFETY: the C core owns the contents once added; Rust only passes it on.
unsafe impl Sync for Output {}

impl Output {
    pub const fn new() -> Self {
        // SAFETY: plain C data, empty when zeroed.
        Self(UnsafeCell::new(unsafe { core::mem::zeroed() }))
    }

    /// The host offers `width` x `height` here (0 x 0: disconnected).
    pub fn set_mode(&self, width: u32, height: u32) {
        // SAFETY: the connector is part of this output, which lives for ever.
        unsafe { bindings::drm_connector_set_mode(&mut (*self.0.get()).connector, width, height) }
    }
}
