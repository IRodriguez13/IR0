// SPDX-License-Identifier: GPL-3.0-only
//! A device of the C device model (`<ir0/device.h>`): its place in /sys.

use core::ffi::{c_char, CStr};
use core::ptr::{null_mut, NonNull};

use crate::bindings;
use crate::chrdev::Class;
use crate::errno::{from_c, Result, ENODEV};
use crate::heap;
use crate::text::Text;

/// A registered device; the C core never frees one.
#[derive(Clone, Copy)]
pub struct Device(NonNull<bindings::device>);

// SAFETY: the device lives for ever and the C calls on it take their locks.
unsafe impl Send for Device {}
// SAFETY: as Send.
unsafe impl Sync for Device {}

/// A read-only text file of a device's directory: what `show(ctx)` writes.
#[repr(C)]
struct TextFile {
    attr: bindings::attribute,
    show: fn(usize, &mut Text<'_>) -> Result,
    ctx: usize,
}

impl Device {
    /// A device of `class` below `parent` that has no node in /dev.
    pub fn create(class: &'static Class, parent: Option<Device>, name: &CStr) -> Result<Self> {
        // SAFETY: the class and the parent are the C core's, which copies
        // the name and never frees the device.
        unsafe {
            let parent = parent.map_or(null_mut(), |p| p.as_raw());
            Self::from_raw(bindings::device_create(class.as_raw(), parent, 0, null_mut(), name.as_ptr()))
        }
        .ok_or(ENODEV)
    }

    /// Add the file `name` to its directory, for ever.
    pub fn add_file(&self, name: &'static CStr, ctx: usize, show: fn(usize, &mut Text<'_>) -> Result) -> Result {
        let attr = bindings::attribute {
            name: name.as_ptr(),
            mode: 0o444,
            show: Some(show_text),
            store: None,
        };
        let file: &'static TextFile = heap::leak(TextFile { attr, show, ctx })?;
        // SAFETY: a registered device, and an attribute that lives for ever.
        from_c(unsafe {
            bindings::sysfs_create_file(core::ptr::addr_of_mut!((*self.as_raw()).kobj), &file.attr)
        })
    }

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

extern "C" fn show_text(
    _kobj: *mut bindings::kobject,
    attr: *const bindings::attribute,
    buf: *mut c_char,
) -> isize {
    // SAFETY: attr is the first field of the TextFile that add_file() made
    // (repr(C)), and sysfs shows it into a page of its own.
    let (file, buf) = unsafe {
        (
            &*attr.cast::<TextFile>(),
            core::slice::from_raw_parts_mut(buf.cast::<u8>(), bindings::SYSFS_ATTR_SIZE as usize),
        )
    };
    let mut text = Text::new(buf);
    match (file.show)(file.ctx, &mut text) {
        Ok(()) => text.len() as _,
        Err(err) => err.to_c() as _,
    }
}
