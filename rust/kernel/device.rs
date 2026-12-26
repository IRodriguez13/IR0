// SPDX-License-Identifier: GPL-3.0-only
//! A device of the C device model (`<ir0/device.h>`): its place in /sys.

use core::ffi::CStr;
use core::ptr::NonNull;

use crate::bindings;
use crate::errno::{from_c, Result};

/// A registered device; the C core never frees one.
#[derive(Clone, Copy)]
pub struct Device(NonNull<bindings::device>);

// SAFETY: the device lives for ever and the C calls on it take their locks.
unsafe impl Send for Device {}
// SAFETY: as Send.
unsafe impl Sync for Device {}

impl Device {
    /// # Safety
    ///
    /// `raw` is NULL or a registered device, which lives for ever.
    pub unsafe fn from_raw(raw: *mut bindings::device) -> Option<Self> {
        NonNull::new(raw).map(Self)
    }

    pub(crate) fn as_raw(&self) -> *mut bindings::device {
        self.0.as_ptr()
    }

    /// Tell userspace that it changed (Linux KOBJ_CHANGE): udev reads its
    /// attributes again.
    pub fn changed(&self) -> Result {
        // SAFETY: a registered device; its kobject is the one in /sys.
        from_c(unsafe {
            bindings::kobject_uevent(
                core::ptr::addr_of_mut!((*self.as_raw()).kobj),
                bindings::kobject_action_KOBJ_CHANGE,
            )
        })
    }

    /// `driver` drives this device: its driver link in /sys.
    pub fn bind_driver(&self, driver: &CStr) -> Result {
        // SAFETY: a registered device and a NUL-terminated name.
        from_c(unsafe { bindings::device_bind_driver(self.as_raw(), driver.as_ptr()) })
    }
}
