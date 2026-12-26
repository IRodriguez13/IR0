// SPDX-License-Identifier: GPL-3.0-only
//! Devices of a bus that come and go: each has a directory in /sys with the
//! text files of its type, a link in /sys/bus/<bus>/devices and, if it asks
//! for one, a node in /dev that reads as its blob.
//!
//! The memory of a device is used again and never freed: a `Device` handle
//! and an open file may outlive it.

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_void, CStr};
use core::fmt::{self, Write};

use crate::bindings;
use crate::device::Device;
use crate::errno::{from_c, Result, EFAULT, EINVAL, ENAMETOOLONG, ENODEV, ENOMEM};
use crate::heap::{leak, HeapArray, KVec};
use crate::sync::Mutex;
use crate::text::Text;

const NAME_LEN: usize = 32;
const S_IFCHR: u32 = 0o020000;
/// How much of a blob is copied to userspace at a time.
const CHUNK: usize = 256;

/// What a text file says. An error: this device does not have the file.
pub type Show<T> = fn(&T, &mut Text<'_>) -> Result;

/// What the devices of a bus are.
pub trait Object: Send + Sync + 'static {
    const FILES: &'static [(&'static CStr, Show<Self>)];
    /// The file with the blob.
    const BLOB: &'static CStr;

    /// Its lines of a uevent, after those of its node.
    fn uevent(&self, out: &mut Text<'_>) -> Result;
    /// Empty: it has none.
    fn blob(&self) -> &[u8];
}

/// A node in /dev: its number and its name there.
pub struct NodeName<'a> {
    pub major: u32,
    pub minor: u32,
    pub mode: u32,
    pub name: fmt::Arguments<'a>,
}

#[repr(C)]
struct File<T: Object> {
    /// First: C gives show() a pointer to it.
    attr: bindings::attribute,
    show: Show<T>,
}

/// What C needs to know of the files, made once.
struct Tables {
    /// Of a device with a blob, and of one without.
    groups: [[*const bindings::attribute_group; 2]; 2],
}

struct Slot<T: Object> {
    dev: UnsafeCell<bindings::device>,
    node: UnsafeCell<bindings::devfs_node_t>,
    name: UnsafeCell<[u8; NAME_LEN]>,
    node_name: UnsafeCell<[u8; NAME_LEN]>,
    /// How many devices were here before, and the one here now.
    object: Mutex<(usize, Option<T>)>,
}

// SAFETY: the cells are written while no device is registered here, by the
// one that took the slot from the free list; the object has a lock.
unsafe impl<T: Object> Sync for Slot<T> {}

struct State<T: Object> {
    tables: Option<&'static Tables>,
    free: KVec<&'static Slot<T>>,
    /// All that there are.
    slots: usize,
}

// SAFETY: the pointers in the tables are to memory that is never freed nor
// written again.
unsafe impl<T: Object> Send for State<T> {}

/// /sys/bus/<name>.
pub struct Bus<T: Object> {
    raw: UnsafeCell<bindings::bus_type>,
    state: Mutex<State<T>>,
}

// SAFETY: only the C core changes raw, and register() has a lock.
unsafe impl<T: Object> Sync for Bus<T> {}

/// A device on a bus. Dropping it takes it out of /sys and /dev, which may
/// sleep.
pub struct Entry<T: Object> {
    bus: &'static Bus<T>,
    slot: &'static Slot<T>,
    has_node: bool,
}

/// `args` in `buf`, whole.
fn set_name(buf: &mut [u8; NAME_LEN], args: fmt::Arguments<'_>) -> Result {
    let mut text = Text::new(buf);

    let _ = text.write_fmt(args);
    if text.len() == NAME_LEN - 1 {
        return Err(ENAMETOOLONG);
    }
    Ok(())
}

impl Tables {
    fn new<T: Object>() -> Result<&'static Self> {
        let files = HeapArray::new(T::FILES.len(), |i| File {
            attr: bindings::attribute {
                name: T::FILES[i].0.as_ptr(),
                mode: 0o444,
                show: Some(show::<T>),
                store: None,
            },
            show: T::FILES[i].1,
        })?
        .leak();
        // One more: the lists end with a NULL.
        let list = HeapArray::new(files.len() + 1, |i| {
            files.get(i).map_or(core::ptr::null(), |file| (file as *const File<T>).cast::<bindings::attribute>())
        })?
        .leak();
        let blob = leak(bindings::bin_attribute {
            name: T::BLOB.as_ptr(),
            mode: 0o444,
            size: 0,
            read: Some(read_blob::<T>),
            private: core::ptr::null_mut(),
        })?;
        let blobs = leak([blob as *const bindings::bin_attribute, core::ptr::null()])?;
        let group = |bin_attrs| {
            leak(bindings::attribute_group {
                name: core::ptr::null(),
                attrs: list.as_ptr(),
                bin_attrs,
                is_visible: Some(is_visible::<T>),
            })
        };

        leak(Self {
            groups: [
                [group(core::ptr::null())?, core::ptr::null()],
                [group(blobs.as_ptr())?, core::ptr::null()],
            ],
        })
    }
}

impl<T: Object> Slot<T> {
    const OPS: bindings::file_operations = bindings::file_operations {
        type_: bindings::file_type_FILE_DEVFS,
        name: c"busdev".as_ptr(),
        open: Some(open::<T>),
        read: Some(bindings::file_pos_read),
        pread: Some(pread::<T>),
        // SAFETY: the rest are integers and Option<fn>: all zeros is none.
        ..unsafe { core::mem::zeroed() }
    };

    fn new() -> Self {
        Self {
            // SAFETY: integers, pointers and Option<fn>: all zeros is none.
            dev: UnsafeCell::new(unsafe { core::mem::zeroed() }),
            // SAFETY: as above.
            node: UnsafeCell::new(unsafe { core::mem::zeroed() }),
            name: UnsafeCell::new([0; NAME_LEN]),
            node_name: UnsafeCell::new([0; NAME_LEN]),
            object: Mutex::new((0, None)),
        }
    }

    /// Run `f` on the object of `dev`.
    ///
    /// # Safety
    ///
    /// `dev` is the device of a Slot<T>.
    unsafe fn with<R>(dev: *const bindings::device, f: impl FnOnce(&T) -> Result<R>) -> Result<R> {
        // SAFETY: driver_data is the slot, which is never freed.
        let slot = unsafe { &*(*dev).driver_data.cast::<Self>() };
        let object = slot.object.lock();

        f(object.1.as_ref().ok_or(ENODEV)?)
    }
}

/// The device of a kobject.
///
/// # Safety
///
/// `kobj` is in a device.
unsafe fn device_of(kobj: *mut bindings::kobject) -> *const bindings::device {
    // SAFETY: by contract the whole device is around it.
    unsafe { kobj.cast::<u8>().sub(core::mem::offset_of!(bindings::device, kobj)).cast() }
}

/// The text that `f` writes to `buf`: its length, or -errno.
///
/// # Safety
///
/// `buf` has `size` writable bytes, and at least one.
unsafe fn write_text(buf: *mut c_char, size: usize, f: impl FnOnce(&mut Text<'_>) -> Result) -> isize {
    // SAFETY: by contract.
    let mut text = Text::new(unsafe { core::slice::from_raw_parts_mut(buf.cast::<u8>(), size) });

    match f(&mut text) {
        Ok(()) => text.len() as isize,
        Err(err) => err.to_c() as isize,
    }
}

extern "C" fn show<T: Object>(
    kobj: *mut bindings::kobject,
    attr: *const bindings::attribute,
    buf: *mut c_char,
) -> isize {
    // SAFETY: sysfs shows a file that Tables::new::<T>() made, of a device of Slot<T>,
    // into a page of its own.
    unsafe {
        let show = (*attr.cast::<File<T>>()).show;
        write_text(buf, bindings::SYSFS_ATTR_SIZE as usize, |out| {
            Slot::<T>::with(device_of(kobj), |object| show(object, out))
        })
    }
}

extern "C" fn is_visible<T: Object>(kobj: *mut bindings::kobject, attr: *const bindings::attribute) -> u16 {
    let mut buf = [0u8; CHUNK];
    let mut text = Text::new(&mut buf);

    // SAFETY: as in show().
    unsafe {
        let show = (*attr.cast::<File<T>>()).show;
        let there = Slot::<T>::with(device_of(kobj), |object| show(object, &mut text)).is_ok();
        if there { (*attr).mode } else { 0 }
    }
}

/// The part of `blob` at `at` that fits in `out`: its length.
fn part(blob: &[u8], at: usize, out: &mut [u8]) -> usize {
    let rest = blob.get(at..).unwrap_or(&[]);
    let n = rest.len().min(out.len());

    out[..n].copy_from_slice(&rest[..n]);
    n
}

extern "C" fn read_blob<T: Object>(
    kobj: *mut bindings::kobject,
    _attr: *const bindings::bin_attribute,
    buf: *mut c_char,
    offset: bindings::off_t,
    count: usize,
) -> isize {
    let Ok(at) = usize::try_from(offset) else {
        return EINVAL.to_c() as isize;
    };
    // SAFETY: as in show(), into `count` bytes.
    let read = unsafe {
        let out = core::slice::from_raw_parts_mut(buf.cast::<u8>(), count);
        Slot::<T>::with(device_of(kobj), |object| Ok(part(object.blob(), at, out)))
    };
    match read {
        Ok(n) => n as isize,
        Err(err) => err.to_c() as isize,
    }
}

extern "C" fn uevent<T: Object>(dev: *mut bindings::device, buf: *mut c_char, size: usize) -> isize {
    if size == 0 {
        return ENOMEM.to_c() as isize;
    }
    // SAFETY: the core asks for a device of this bus, into its buffer.
    unsafe { write_text(buf, size, |out| Slot::<T>::with(dev, |object| object.uevent(out))) }
}

/// The slot of an open file.
///
/// # Safety
///
/// `f` is an open file of the node of a Slot<T>.
unsafe fn slot_of<T: Object>(f: *mut bindings::file) -> &'static Slot<T> {
    // SAFETY: the slot, its node included, is never freed.
    unsafe { &*(*(*f).dev_node).entry.driver_data.cast::<Slot<T>>() }
}

/// The file is of the device that is there now, and of none after it.
extern "C" fn open<T: Object>(f: *mut bindings::file) -> i32 {
    // SAFETY: devfs opens a file of the node, still private to it.
    unsafe {
        let object = slot_of::<T>(f).object.lock();
        if object.1.is_none() {
            return ENODEV.to_c();
        }
        (*f).private_data = object.0 as *mut c_void;
    }
    0
}

extern "C" fn pread<T: Object>(f: *mut bindings::file, buf: *mut c_void, count: usize, pos: u64) -> i64 {
    // SAFETY: an open file of the node.
    let (slot, opened) = unsafe { (slot_of::<T>(f), (*f).private_data as usize) };
    let Ok(pos) = usize::try_from(pos) else {
        return 0;
    };
    let mut done = 0;

    while done < count {
        let mut chunk = [0u8; CHUNK];
        let room = (count - done).min(CHUNK);
        // Not under the lock: the copy to userspace may fault and sleep.
        let n = {
            let object = slot.object.lock();
            match &object.1 {
                Some(now) if object.0 == opened => part(now.blob(), pos.saturating_add(done), &mut chunk[..room]),
                _ => return ENODEV.to_c() as i64,
            }
        };
        if n == 0 {
            break;
        }
        // SAFETY: n bytes of chunk; C checks the user's address.
        if unsafe { bindings::copy_to_user(buf.cast::<u8>().wrapping_add(done).cast(), chunk.as_ptr().cast(), n) } != 0 {
            return if done > 0 { done as i64 } else { EFAULT.to_c() as i64 };
        }
        done += n;
    }
    done as i64
}

impl<T: Object> Bus<T> {
    pub const fn new(name: &'static CStr) -> Self {
        Self {
            raw: UnsafeCell::new(bindings::bus_type {
                name: name.as_ptr(),
                uevent: Some(uevent::<T>),
                devices_kobj: core::ptr::null_mut(),
                drivers_kobj: core::ptr::null_mut(),
            }),
            state: Mutex::new(State { tables: None, free: KVec::new(), slots: 0 }),
        }
    }

    /// Show the bus, which may have no devices.
    pub fn register(&self) -> Result {
        let _state = self.state.lock();

        // SAFETY: one caller at a time; C keeps the kobjects it makes.
        unsafe {
            if !(*self.raw.get()).devices_kobj.is_null() {
                return Ok(());
            }
            from_c(bindings::bus_register(self.raw.get()))
        }
    }

    /// Show `object` as the device `name` below `parent`.
    pub fn add(
        &'static self,
        object: T,
        parent: Option<Device>,
        name: fmt::Arguments<'_>,
        node: Option<NodeName<'_>>,
    ) -> Result<Entry<T>> {
        let (tables, slot) = {
            let mut state = self.state.lock();
            let tables = match state.tables {
                Some(tables) => tables,
                None => *state.tables.insert(Tables::new::<T>()?),
            };
            let last = state.free.len().wrapping_sub(1);
            let slot = match state.free.remove(last) {
                Some(slot) => slot,
                None => {
                    // The list, now empty, has room for every slot to come
                    // back: that may not fail.
                    let slots = state.slots + 1;
                    state.free.reserve(slots)?;
                    let slot = leak(Slot::new())?;
                    state.slots = slots;
                    slot
                }
            };
            (tables, slot)
        };
        let blob = !object.blob().is_empty();
        let mut entry = Entry { bus: self, slot, has_node: false };

        slot.object.lock().1 = Some(object);
        // SAFETY: the slot was free: no device and no node is registered
        // here, and an open file of an old node only reads driver_data, which
        // is always the same.
        let done = unsafe { Self::register_slot(self, slot, &tables.groups[blob as usize], parent, name, node) };
        match done {
            Ok(has_node) => {
                entry.has_node = has_node;
                Ok(entry)
            }
            Err(err) => {
                entry.forget();
                core::mem::forget(entry);
                Err(err)
            }
        }
    }

    /// # Safety
    ///
    /// Nothing is registered in `slot`, and nobody else has it.
    unsafe fn register_slot(
        &'static self,
        slot: &'static Slot<T>,
        groups: &'static [*const bindings::attribute_group; 2],
        parent: Option<Device>,
        name: fmt::Arguments<'_>,
        node: Option<NodeName<'_>>,
    ) -> Result<bool> {
        let data = (slot as *const Slot<T>).cast_mut().cast::<c_void>();

        // SAFETY: by contract nobody else reads or writes the cells, and all
        // that C keeps of them is never freed.
        unsafe {
            set_name(&mut *slot.name.get(), name)?;
            let dev = slot.dev.get();
            dev.write(core::mem::zeroed());
            (*dev).init_name = slot.name.get().cast();
            (*dev).bus = self.raw.get();
            (*dev).parent = parent.map_or(core::ptr::null_mut(), |p| p.as_raw());
            (*dev).groups = groups.as_ptr();
            (*dev).driver_data = data;
            if let Some(name) = &node {
                set_name(&mut *slot.node_name.get(), name.name)?;
                let entry = &mut (*slot.node.get()).entry;
                entry.name = slot.node_name.get().cast();
                entry.mode = S_IFCHR | name.mode;
                entry.rdev = bindings::ir0_rust_mkdev(name.major, name.minor);
                // Unique, and above the ids that C hands out by hand.
                entry.device_id = entry.rdev;
                entry.driver_data = data;
                (*dev).devt = entry.rdev;
                (*dev).devname = slot.node_name.get().cast();
                (*slot.node.get()).file_ops = &Slot::<T>::OPS;
                // First: who hears of the device finds its node.
                from_c(bindings::devfs_register_node(slot.node.get()))?;
            }
            if let Err(err) = from_c(bindings::device_register(dev)) {
                if node.is_some() {
                    bindings::devfs_unregister_node(slot.node.get());
                }
                return Err(err);
            }
        }
        Ok(node.is_some())
    }
}

impl<T: Object> Entry<T> {
    pub fn device(&self) -> Option<Device> {
        // SAFETY: registered, and its memory is never freed.
        unsafe { Device::from_raw(self.slot.dev.get()) }
    }

    pub fn update(&self, f: impl FnOnce(&mut T)) {
        if let Some(object) = self.slot.object.lock().1.as_mut() {
            f(object);
        }
    }

    /// Leave the slot to the next device.
    fn forget(&self) {
        let gone = {
            let mut object = self.slot.object.lock();
            object.0 = object.0.wrapping_add(1);
            object.1.take()
        };

        drop(gone);
        // add() made room for every slot that there is.
        let _ = self.bus.state.lock().free.push(self.slot);
    }
}

impl<T: Object> Drop for Entry<T> {
    fn drop(&mut self) {
        // SAFETY: add() registered both, once. No file of the device is
        // being read when device_unregister() returns.
        unsafe {
            bindings::device_unregister(self.slot.dev.get());
            if self.has_node {
                bindings::devfs_unregister_node(self.slot.node.get());
            }
        }
        self.forget();
    }
}
