// SPDX-License-Identifier: GPL-3.0-only
//! Character devices of a class: a node in /dev, a device in
//! /sys/class/<class> and the file operations between C and the driver.
//! Waiting is done here: a driver says when a call would block, never sleeps
//! for it.

use core::cell::UnsafeCell;
use core::ffi::{c_uint, c_void, CStr};
use core::fmt::{self, Write};
use core::marker::PhantomData;
use core::sync::atomic::{AtomicBool, Ordering};

use crate::bindings;
use crate::device::Device;
use crate::errno::{from_c, Result, EAGAIN, EBUSY, ENAMETOOLONG, ENODEV, ENOTTY, ERESTARTSYS};
use crate::sync::{SpinLock, WaitQueue};
use crate::text::Text;
use crate::uio::Iter;

pub use bindings::{POLLHUP, POLLIN, POLLOUT, POLLRDNORM, RTC_DEV_MAJOR, VIRTIO_PORTS_MAJOR};

const NAME_LEN: usize = 32;
const S_IFCHR: u32 = 0o020000;

/// /sys/class/<name>, there once it has a device.
pub struct Class(UnsafeCell<bindings::class>);

// SAFETY: only the C core changes it, when the first device registers.
unsafe impl Sync for Class {}

impl Class {
    pub const fn new(name: &'static CStr) -> Self {
        Self(UnsafeCell::new(bindings::class {
            name: name.as_ptr(),
            dev_uevent: None,
            kobj: core::ptr::null_mut(),
            namespace: None,
        }))
    }
}

/// What a call that may block waits for.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Dir {
    Read,
    Write,
}

/// A character device. `file` is what open() returned for that open file.
/// read() and write() answer EAGAIN when they would block; a file without
/// O_NONBLOCK then sleeps on wait_queue() until ready() and tries again.
pub trait CharDevice: Sync + 'static {
    fn open(&self) -> Result<usize>;
    fn release(&self, file: usize);
    fn read(&self, file: usize, to: &mut Iter<'_>) -> Result<usize>;
    fn write(&self, file: usize, from: &mut Iter<'_>) -> Result<usize>;
    /// A command of ioctl(2): `arg` is its value, or an address of the caller.
    fn ioctl(&self, _file: usize, _cmd: u32, _arg: u64) -> Result<i32> {
        Err(ENOTTY)
    }
    /// Whether a call in that direction would not block now.
    fn ready(&self, file: usize, dir: Dir) -> bool;
    /// Its poll(2) events now.
    fn poll(&self, file: usize) -> u32;
    /// Woken whenever ready() or poll() may have changed.
    fn wait_queue(&self) -> &WaitQueue;
}

/// A text file of the device's directory in /sys (Linux DEVICE_ATTR_RO).
pub trait Attribute: CharDevice {
    const NAME: &'static CStr;
    fn show(&self, out: &mut Text<'_>) -> Result;
}

/// The place of one device in /dev and /sys. It is a static, or never
/// freed: an open file keeps pointing at it after remove().
pub struct Node<T: CharDevice> {
    node: UnsafeCell<bindings::devfs_node_t>,
    name: UnsafeCell<[u8; NAME_LEN]>,
    added: AtomicBool,
    /// Its device in /sys while added.
    kdev: SpinLock<Option<Device>>,
    dev: PhantomData<&'static T>,
}

// SAFETY: add() writes the cells before C sees them, and `added` lets one
// caller do it.
unsafe impl<T: CharDevice> Sync for Node<T> {}
// SAFETY: as above.
unsafe impl<T: CharDevice> Send for Node<T> {}

impl<T: CharDevice> Node<T> {
    const OPS: bindings::file_operations = bindings::file_operations {
        type_: bindings::file_type_FILE_DEVFS,
        name: c"chrdev".as_ptr(),
        open: Some(open::<T>),
        read_iter: Some(read_iter::<T>),
        write_iter: Some(write_iter::<T>),
        poll: Some(poll::<T>),
        ioctl: Some(ioctl::<T>),
        release: Some(release::<T>),
        // SAFETY: the rest are integers and Option<fn>: all zeros is none.
        ..unsafe { core::mem::zeroed() }
    };

    pub const fn new() -> Self {
        Self {
            // SAFETY: integers and pointers: all zeros is a node of nothing.
            node: UnsafeCell::new(unsafe { core::mem::zeroed() }),
            name: UnsafeCell::new([0; NAME_LEN]),
            added: AtomicBool::new(false),
            kdev: SpinLock::new_leaf(None),
            dev: PhantomData,
        }
    }

    /// Show `dev` as /dev/<name>, `mode`, and as a device of `class` below
    /// `parent`, with the number `major`:`minor`.
    pub fn add(
        &'static self,
        dev: &'static T,
        class: &'static Class,
        parent: Option<Device>,
        (major, minor): (u32, u32),
        mode: u32,
        name: fmt::Arguments<'_>,
    ) -> Result {
        if self.added.swap(true, Ordering::AcqRel) {
            return Err(EBUSY);
        }
        let added = self.register(dev, class, parent, (major, minor), mode, name);
        match added {
            Ok(kdev) => *self.kdev.lock() = Some(kdev),
            Err(_) => self.added.store(false, Ordering::Release),
        }
        added.map(|_| ())
    }

    fn register(
        &'static self,
        dev: &'static T,
        class: &'static Class,
        parent: Option<Device>,
        (major, minor): (u32, u32),
        mode: u32,
        name: fmt::Arguments<'_>,
    ) -> Result<Device> {
        let data = (dev as *const T).cast_mut().cast::<c_void>();
        // SAFETY: `added` makes this the only writer, and C reads the cells
        // of a node that is not registered only through an old open file,
        // which looks at entry.driver_data: always the same.
        let (node, name) = unsafe {
            let bytes = &mut *self.name.get();
            let mut text = Text::new(bytes);
            let _ = text.write_fmt(name);
            if text.len() == NAME_LEN - 1 {
                return Err(ENAMETOOLONG);
            }
            let node = &mut *self.node.get();
            node.entry.name = self.name.get().cast();
            node.entry.mode = S_IFCHR | mode;
            node.entry.rdev = bindings::ir0_rust_mkdev(major, minor);
            // The number is unique, and above the ids C hands out by hand.
            node.entry.device_id = node.entry.rdev;
            node.entry.driver_data = data;
            node.file_ops = &Self::OPS;
            (self.node.get(), self.name.get())
        };
        // SAFETY: a complete node that lives for ever; the class and the
        // parent are the C core's, the name NUL-terminated.
        unsafe {
            from_c(bindings::devfs_register_node(node))?;
            let kdev = bindings::device_create(
                class.0.get(),
                parent.map_or(core::ptr::null_mut(), |p| p.as_raw()),
                (*node).entry.rdev,
                data,
                name.cast(),
            );
            if let Some(dev) = Device::from_raw(kdev) {
                return Ok(dev);
            }
            bindings::devfs_unregister_node(node);
        }
        Err(ENODEV)
    }

    /// Take it out of /dev and /sys. Files open on it stay open: the driver
    /// answers them.
    pub fn remove(&'static self, class: &'static Class) {
        if !self.added.load(Ordering::Acquire) {
            return;
        }
        *self.kdev.lock() = None;
        // SAFETY: registered by add() and not since removed.
        unsafe {
            bindings::device_destroy(class.0.get(), (*self.node.get()).entry.rdev);
            bindings::devfs_unregister_node(self.node.get());
        }
        self.added.store(false, Ordering::Release);
    }

    /// SIGIO for its O_ASYNC files. Any context, no lock of the driver held.
    pub fn notify_async(&self) {
        if self.added.load(Ordering::Acquire) {
            // SAFETY: the id was written before `added`.
            unsafe { bindings::io_async_notify_device((*self.node.get()).entry.device_id) }
        }
    }
}

impl<T: Attribute> Node<T> {
    const ATTR: bindings::attribute = bindings::attribute {
        name: T::NAME.as_ptr(),
        mode: 0o444,
        show: Some(show::<T>),
        store: None,
    };

    /// Add T's file to the directory of the device, which is returned.
    pub fn create_file(&'static self) -> Result<Device> {
        let dev = (*self.kdev.lock()).ok_or(ENODEV)?;
        // SAFETY: a registered device whose driver_data is the T that show()
        // reads, and an attribute that lives for ever.
        from_c(unsafe {
            bindings::sysfs_create_file(core::ptr::addr_of_mut!((*dev.as_raw()).kobj), &Self::ATTR)
        })?;
        Ok(dev)
    }
}

extern "C" fn show<T: Attribute>(
    kobj: *mut bindings::kobject,
    _attr: *const bindings::attribute,
    buf: *mut core::ffi::c_char,
) -> isize {
    // SAFETY: sysfs shows the kobject of a device that add() made, whose
    // driver_data is a &'static T, into a page of its own.
    let (dev, buf) = unsafe {
        let dev = kobj.cast::<u8>().sub(core::mem::offset_of!(bindings::device, kobj));
        (
            &*(*dev.cast::<bindings::device>()).driver_data.cast::<T>(),
            core::slice::from_raw_parts_mut(buf.cast::<u8>(), bindings::SYSFS_ATTR_SIZE as usize),
        )
    };
    let mut text = Text::new(buf);
    match dev.show(&mut text) {
        Ok(()) => text.len() as _,
        Err(err) => err.to_c() as _,
    }
}

/// The device and the open() value of `f`.
///
/// # Safety
///
/// `f` is an open file of a Node<T>.
unsafe fn target<'a, T: CharDevice>(f: *mut bindings::file) -> (&'a T, usize) {
    // SAFETY: the node of an open file is never freed and its driver_data is
    // a &'static T.
    unsafe { (&*(*(*f).dev_node).entry.driver_data.cast::<T>(), (*f).private_data as usize) }
}

extern "C" fn open<T: CharDevice>(f: *mut bindings::file) -> i32 {
    // SAFETY: devfs opens a file of this node, still private to it.
    unsafe {
        match target::<T>(f).0.open() {
            Ok(file) => {
                (*f).private_data = file as *mut c_void;
                0
            }
            Err(err) => err.to_c(),
        }
    }
}

extern "C" fn release<T: CharDevice>(f: *mut bindings::file) {
    // SAFETY: the last reference to an open file of this node.
    let (dev, file) = unsafe { target::<T>(f) };
    dev.release(file);
}

struct Waiter<'a, T> {
    dev: &'a T,
    file: usize,
    dir: Dir,
    raw: *mut bindings::file,
}

extern "C" fn is_ready<T: CharDevice>(arg: *mut c_void, pt: *mut bindings::poll_table) -> i32 {
    // SAFETY: arg is the Waiter of transfer(), alive for the wait; the file
    // and the device's queue outlive it too.
    unsafe {
        let w = &*arg.cast::<Waiter<'_, T>>();
        bindings::ir0_rust_poll_wait(w.raw, w.dev.wait_queue().as_raw(), pt);
        w.dev.ready(w.file, w.dir) as i32
    }
}

fn transfer<T: CharDevice>(
    f: *mut bindings::file,
    dir: Dir,
    mut call: impl FnMut(&T, usize) -> Result<usize>,
) -> i64 {
    // SAFETY: C calls with an open file of this node, referenced for the call.
    let ((dev, file), nonblock) =
        unsafe { (target::<T>(f), (*f).flags & bindings::O_NONBLOCK as i32 != 0) };
    loop {
        match call(dev, file) {
            Ok(n) => return n as i64,
            Err(EAGAIN) if !nonblock => {}
            Err(err) => return err.to_c() as i64,
        }
        let mut waiter = Waiter { dev, file, dir, raw: f };
        let arg = (&mut waiter as *mut Waiter<'_, T>).cast::<c_void>();
        // SAFETY: is_ready::<T> takes this Waiter, which outlives the wait.
        if unsafe { bindings::poll_wait_until(Some(is_ready::<T>), arg, u64::MAX) } < 0 {
            return ERESTARTSYS.to_c() as i64;
        }
    }
}

extern "C" fn read_iter<T: CharDevice>(f: *mut bindings::file, to: *mut bindings::iov_iter) -> i64 {
    // SAFETY: C lends the iterator for the call.
    let mut to = unsafe { Iter::from_raw(to) };
    transfer::<T>(f, Dir::Read, |dev, file| dev.read(file, &mut to))
}

extern "C" fn write_iter<T: CharDevice>(f: *mut bindings::file, from: *mut bindings::iov_iter) -> i64 {
    // SAFETY: as in read_iter().
    let mut from = unsafe { Iter::from_raw(from) };
    transfer::<T>(f, Dir::Write, |dev, file| dev.write(file, &mut from))
}

extern "C" fn poll<T: CharDevice>(f: *mut bindings::file, pt: *mut bindings::poll_table) -> c_uint {
    // SAFETY: an open file of this node; its device's queue is never freed.
    unsafe {
        let (dev, file) = target::<T>(f);
        bindings::ir0_rust_poll_wait(f, dev.wait_queue().as_raw(), pt);
        dev.poll(file)
    }
}

extern "C" fn ioctl<T: CharDevice>(f: *mut bindings::file, cmd: u32, arg: *mut c_void) -> i64 {
    // SAFETY: C calls with an open file of this node, referenced for the call.
    let (dev, file) = unsafe { target::<T>(f) };
    match dev.ioctl(file, cmd, arg as usize as u64) {
        Ok(ret) => ret as i64,
        Err(err) => err.to_c() as i64,
    }
}
