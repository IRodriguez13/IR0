// SPDX-License-Identifier: GPL-3.0-only
//! Block facade. Each call trusts the C return documented in `<ir0/blockdev.h>`
//! and `<ir0/buffer.h>`.

use core::ffi::{c_void, CStr};
use core::marker::PhantomData;

use crate::bindings;
use crate::errno::{from_c, to_c, Errno, Result, EINVAL, ENODEV};

pub const SECTOR_SIZE: usize = 512;

/// A disk that is there.
pub struct Disk {
    dev: bindings::dev_t,
}

impl Disk {
    /// The disk in slot `disk_id`.
    pub fn open(disk_id: u8) -> Result<Self> {
        // SAFETY: C returns a static name, or NULL for an empty slot.
        let name = unsafe { bindings::ir0_block_disk_name(disk_id) };

        if name.is_null() {
            return Err(ENODEV);
        }
        // SAFETY: name is the string C just returned; both take any device.
        let (dev, present) = unsafe {
            let dev = bindings::ir0_block_lookup_by_name(name);
            (dev, bindings::ir0_block_is_present(dev))
        };
        present.then_some(Self { dev }).ok_or(ENODEV)
    }

    /// Sector `lba`, through the disk cache.
    pub fn read_sector(&self, lba: u64) -> Result<[u8; SECTOR_SIZE]> {
        let mut sector = [0; SECTOR_SIZE];

        // SAFETY: C writes one sector, the size of the array.
        from_c(unsafe { bindings::bdev_read(self.dev, lba, 1, sector.as_mut_ptr().cast()) })?;
        Ok(sector)
    }
}

/// The caller's buffer of one transfer, as the device addresses it: the
/// block layer hands DMA-capable disks a physically contiguous buffer.
#[derive(Clone, Copy)]
pub struct DmaTarget {
    pub phys: u64,
    pub len: u32,
}

/// A disk that a driver serves. Calls come from task context, or from boot
/// before the first task; each may sleep until its device is done.
pub trait Device: Sync + 'static {
    fn read(&self, lba: u64, sectors: u32, buf: DmaTarget) -> Result;
    fn write(&self, lba: u64, sectors: u32, buf: DmaTarget) -> Result;
    fn flush(&self) -> Result;
}

fn target(buf: *const c_void, sectors: u32) -> core::result::Result<DmaTarget, Errno> {
    let len = sectors.checked_mul(SECTOR_SIZE as u32).ok_or(EINVAL)?;
    if buf.is_null() || len == 0 {
        return Err(EINVAL);
    }
    // SAFETY: buf is the block layer's kernel buffer for this call.
    let phys = unsafe { bindings::ir0_rust_virt_to_phys(buf) } as u64;
    Ok(DmaTarget { phys, len })
}

fn device<T>(ctx: *mut c_void) -> &'static T {
    // SAFETY: register() gave the block layer a &'static T as ctx.
    unsafe { &*(ctx as *const T) }
}

extern "C" fn read_op<T: Device>(ctx: *mut c_void, lba: u64, count: u32, buf: *mut c_void) -> i32 {
    to_c(target(buf, count).and_then(|t| device::<T>(ctx).read(lba, count, t)))
}

extern "C" fn write_op<T: Device>(ctx: *mut c_void, lba: u64, count: u32, buf: *const c_void) -> i32 {
    to_c(target(buf, count).and_then(|t| device::<T>(ctx).write(lba, count, t)))
}

extern "C" fn flush_op<T: Device>(ctx: *mut c_void) -> i32 {
    to_c(device::<T>(ctx).flush())
}

struct Ops<T>(PhantomData<T>);

impl<T: Device> Ops<T> {
    const OPS: bindings::ir0_block_ops = bindings::ir0_block_ops {
        read: Some(read_op::<T>),
        write: Some(write_op::<T>),
        flush: Some(flush_op::<T>),
    };
}

/// How a driver's disks are numbered and where they sit in /sys.
pub struct Numbers {
    /// The block major's name in /proc/devices ("virtblk"); the major is
    /// a free one, the same for every disk of the driver.
    pub major_name: &'static CStr,
    /// Minors per disk: the disk and its partitions.
    pub minors: u32,
    /// The device the disk sits on (its virtio device).
    pub parent: Option<crate::device::Device>,
}

/// Offer `disk` to the block layer as `name` ("vda"), `sectors` long,
/// `max_sectors` at most per transfer.
pub fn register<T: Device>(
    disk: &'static T,
    name: &str,
    sectors: u64,
    max_sectors: u32,
    numbers: Numbers,
) -> Result {
    let mut dev = bindings::ir0_block_device::default();
    // SAFETY: a NUL-terminated name; C keeps its own copy.
    let major = unsafe { bindings::register_blkdev(0, numbers.major_name.as_ptr()) };
    from_c(major)?;
    dev.major = major as u32;
    dev.minors = numbers.minors;
    dev.parent = numbers.parent.map_or(core::ptr::null_mut(), |p| p.as_raw());
    if name.len() >= dev.info.name.len() {
        return Err(EINVAL);
    }
    for (to, from) in dev.info.name.iter_mut().zip(name.bytes()) {
        *to = from as _;
    }
    dev.ctx = disk as *const T as *mut c_void;
    dev.ops = &Ops::<T>::OPS;
    dev.info.sector_size = SECTOR_SIZE as u32;
    dev.info.max_sectors_per_io = max_sectors;
    dev.info.sector_count = sectors;
    dev.info.flags = bindings::IR0_BLOCK_FLAG_DMA_CAPABLE;
    // SAFETY: C copies the device; ctx and ops live for ever.
    from_c(unsafe { bindings::ir0_block_register(&mut dev) })
}
