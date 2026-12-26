// SPDX-License-Identifier: GPL-3.0-only
//! Input devices (Linux struct input_dev): a driver describes what its
//! device reports, registers it, and hands its events to the input core,
//! which passes them to evdev, mousedev and the console.

use core::ptr::NonNull;

use crate::bindings;
use crate::device::Device;
use crate::errno::{from_c, Result, ENOMEM};

/// Linux struct input_id.
#[derive(Clone, Copy, Default)]
pub struct Id {
    pub bustype: u16,
    pub vendor: u16,
    pub product: u16,
    pub version: u16,
}

/// An absolute axis (Linux struct input_absinfo, without its value).
#[derive(Clone, Copy, Default)]
pub struct AbsInfo {
    pub min: i32,
    pub max: i32,
    pub fuzz: i32,
    pub flat: i32,
    pub res: i32,
}

/// A device being described, not registered yet.
pub struct Builder {
    raw: NonNull<bindings::input_dev>,
    name: NonNull<u8>,
}

impl Builder {
    /// A device called `name` (its bytes, up to a NUL), below `parent` in
    /// /sys when there is one.
    pub fn new(name: &[u8], id: Id, parent: Option<Device>) -> Result<Self> {
        let len = name.iter().position(|&b| b == 0).unwrap_or(name.len());
        // SAFETY: kmalloc takes any size and returns NULL or a block.
        let copy = NonNull::new(unsafe { bindings::kmalloc(len + 1) }.cast::<u8>()).ok_or(ENOMEM)?;
        // SAFETY: the block has len + 1 bytes and does not overlap `name`.
        unsafe {
            core::ptr::copy_nonoverlapping(name.as_ptr(), copy.as_ptr(), len);
            copy.as_ptr().add(len).write(0);
        }
        // SAFETY: returns NULL or a device block the driver owns.
        let Some(raw) = NonNull::new(unsafe { bindings::input_allocate_device() }) else {
            // SAFETY: the copy came from kmalloc and nothing refers to it.
            unsafe { bindings::ir0_rust_kfree(copy.as_ptr().cast()) };
            return Err(ENOMEM);
        };
        // SAFETY: the block is a whole input_dev nobody else sees yet; all
        // zeroes is its empty description.
        unsafe {
            core::ptr::write_bytes(raw.as_ptr(), 0, 1);
            let dev = &mut *raw.as_ptr();
            dev.name = copy.as_ptr().cast();
            dev.id.bustype = id.bustype;
            dev.id.vendor = id.vendor;
            dev.id.product = id.product;
            dev.id.version = id.version;
            if let Some(p) = parent {
                dev.dev.parent = p.as_raw();
            }
        }
        Ok(Self { raw, name: copy })
    }

    /// It reports `code` of event `ty` (Linux input_set_capability()).
    pub fn capability(&mut self, ty: u16, code: u16) {
        // SAFETY: the device is ours until registered; the core checks codes.
        unsafe { bindings::input_set_capability(self.raw.as_ptr(), ty as u32, code as u32) }
    }

    /// An INPUT_PROP_* property of the device (Linux __set_bit() on propbit).
    pub fn property(&mut self, prop: u16) {
        let bits = usize::BITS as usize;
        let i = prop as usize;
        // SAFETY: the device is ours until registered.
        let dev = unsafe { &mut *self.raw.as_ptr() };
        if let Some(word) = dev.propbit.get_mut(i / bits) {
            *word |= 1 << (i % bits);
        }
    }

    /// The absolute `axis` and its range (Linux input_set_abs_params()).
    pub fn abs(&mut self, axis: u16, info: AbsInfo) {
        // SAFETY: the device is ours until registered; the core checks axes.
        unsafe {
            bindings::input_set_abs_params(self.raw.as_ptr(), axis as u32, info.min, info.max, info.fuzz, info.flat);
            bindings::input_abs_set_res(self.raw.as_ptr(), axis as u32, info.res);
        }
    }

    /// Hand it to the input core: from now on it is inputN.
    pub fn register(self) -> Result<InputDev> {
        let raw = self.raw;
        let name = self.name;
        core::mem::forget(self);
        // SAFETY: a described device registered once.
        let ret = from_c(unsafe { bindings::input_register_device(raw.as_ptr()) });
        if let Err(err) = ret {
            // SAFETY: never registered: the driver still owns both blocks.
            unsafe {
                bindings::input_free_device(raw.as_ptr());
                bindings::ir0_rust_kfree(name.as_ptr().cast());
            }
            return Err(err);
        }
        Ok(InputDev { raw, name })
    }
}

impl Drop for Builder {
    fn drop(&mut self) {
        // SAFETY: never registered: the driver owns both blocks.
        unsafe {
            bindings::input_free_device(self.raw.as_ptr());
            bindings::ir0_rust_kfree(self.name.as_ptr().cast());
        }
    }
}

/// A registered device. It stays until unregister(), even when this is
/// dropped.
pub struct InputDev {
    raw: NonNull<bindings::input_dev>,
    name: NonNull<u8>,
}

// SAFETY: input_event() takes the input core's lock; any context.
unsafe impl Send for InputDev {}
// SAFETY: as above.
unsafe impl Sync for InputDev {}

impl InputDev {
    /// One event (Linux input_event()); EV_SYN/SYN_REPORT ends a packet.
    /// Any context, interrupts included.
    pub fn event(&self, ty: u16, code: u16, value: i32) {
        // SAFETY: registered: only unregister() frees it, which takes self.
        unsafe { bindings::input_event(self.raw.as_ptr(), ty as u32, code as u32, value) }
    }

    /// Its device is gone: who reads its nodes gets ENODEV. Task context.
    pub fn unregister(self) {
        // SAFETY: registered, and nobody else has it. C frees the device and
        // does not read the name after that.
        unsafe {
            bindings::input_unregister_device(self.raw.as_ptr());
            bindings::ir0_rust_kfree(self.name.as_ptr().cast());
        }
    }
}
