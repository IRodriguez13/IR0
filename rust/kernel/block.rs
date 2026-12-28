// SPDX-License-Identifier: GPL-3.0-only
//! Block facade. Each call trusts the C return documented in `<ir0/blockdev.h>`
//! and `<ir0/buffer.h>`.

use core::ffi::{c_void, CStr};
use core::marker::PhantomData;

use crate::bindings;
use crate::dma::DmaBuf;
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
        from_c(unsafe {
            bindings::bdev_read(
                self.dev,
                lba * SECTOR_SIZE as u64,
                sector.as_mut_ptr().cast(),
                SECTOR_SIZE,
            )
        })?;
        Ok(sector)
    }
}

/// The caller's buffer of one transfer, as the device addresses it: the
/// block layer hands disks a physically contiguous buffer.
#[derive(Clone, Copy)]
pub struct DmaTarget<'a> {
    pub phys: u64,
    pub len: u32,
    kernel: *mut u8,
    /// The device fills it: a read.
    writable: bool,
    call: PhantomData<&'a ()>,
}

impl DmaTarget<'_> {
    fn at(&self, off: usize, len: usize) -> *mut u8 {
        assert!(off <= self.len as usize && len <= self.len as usize - off);
        self.kernel.wrapping_add(off)
    }

    /// Copy it to the start of `to`, for a device that cannot reach it.
    pub fn copy_to(&self, to: &mut DmaBuf) {
        let len = self.len as usize;
        let from = self.at(0, len);
        // SAFETY: the block layer's buffer is len bytes for this call.
        unsafe { core::ptr::copy_nonoverlapping(from, to.bytes_mut(0, len).as_mut_ptr(), len) }
    }

    /// The other way, after a read.
    pub fn copy_from(&self, from: &DmaBuf) {
        self.write_bytes(0, from.bytes(0, self.len as usize));
    }

    pub fn read_bytes(&self, off: usize, out: &mut [u8]) {
        let from = self.at(off, out.len());
        // SAFETY: at() keeps it inside the caller's buffer.
        unsafe { core::ptr::copy_nonoverlapping(from, out.as_mut_ptr(), out.len()) }
    }

    pub fn write_bytes(&self, off: usize, data: &[u8]) {
        assert!(self.writable);
        let to = self.at(off, data.len());
        // SAFETY: at() keeps it inside the caller's buffer, writable here.
        unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), to, data.len()) }
    }
}

/// A disk that a driver serves. Calls come from task context, or from boot
/// before the first task; each may sleep until its device is done.
pub trait Device: Sync + 'static {
    fn read(&self, lba: u64, sectors: u32, buf: DmaTarget) -> Result;
    fn write(&self, lba: u64, sectors: u32, buf: DmaTarget) -> Result;
    fn flush(&self) -> Result;
}

fn target<'a>(
    buf: *mut c_void,
    sectors: u32,
    writable: bool,
) -> core::result::Result<DmaTarget<'a>, Errno> {
    let len = sectors.checked_mul(SECTOR_SIZE as u32).ok_or(EINVAL)?;
    if buf.is_null() || len == 0 {
        return Err(EINVAL);
    }
    // SAFETY: buf is the block layer's kernel buffer for this call.
    let phys = unsafe { bindings::ir0_rust_virt_to_phys(buf) } as u64;
    Ok(DmaTarget { phys, len, kernel: buf.cast(), writable, call: PhantomData })
}

fn device<T>(ctx: *mut c_void) -> &'static T {
    // SAFETY: register() gave the block layer a &'static T as ctx.
    unsafe { &*(ctx as *const T) }
}

extern "C" fn read_op<T: Device>(ctx: *mut c_void, lba: u64, count: u32, buf: *mut c_void) -> i32 {
    to_c(target(buf, count, true).and_then(|t| device::<T>(ctx).read(lba, count, t)))
}

extern "C" fn write_op<T: Device>(ctx: *mut c_void, lba: u64, count: u32, buf: *const c_void) -> i32 {
    to_c(target(buf.cast_mut(), count, false).and_then(|t| device::<T>(ctx).write(lba, count, t)))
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
        shutdown: None,
    };
}

/// How a driver's disks are numbered and where they sit in /sys.
pub struct Numbers {
    /// The block major, or 0 for a free one, the same for every disk of
    /// the driver.
    pub major: u32,
    /// Its name in /proc/devices ("virtblk").
    pub major_name: &'static CStr,
    /// The disk's own first minor, or 0 for the first free range (IDE's
    /// second drive is always 64).
    pub first_minor: u32,
    /// Minors per disk: the disk and its partitions.
    pub minors: u32,
    /// The device the disk sits on (its virtio device).
    pub parent: Option<crate::device::Device>,
}

pub struct Geometry {
    pub sectors: u64,
    /// The most one call moves.
    pub max_sectors: u32,
    /// Seeks cost time: queue/rotational in /sys.
    pub rotational: bool,
}

/// Offer `disk` to the block layer as `name` ("vda").
pub fn register<T: Device>(
    disk: &'static T,
    name: &str,
    geometry: Geometry,
    numbers: Numbers,
) -> Result {
    let mut dev = bindings::ir0_block_device::default();
    // SAFETY: a NUL-terminated name; C keeps its own copy.
    let major = unsafe { bindings::register_blkdev(numbers.major, numbers.major_name.as_ptr()) };
    from_c(major)?;
    // Linux register_blkdev(): 0 for a major that was asked for.
    dev.major = if numbers.major != 0 { numbers.major } else { major as u32 };
    dev.first_minor = numbers.first_minor;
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
    dev.info.max_sectors_per_io = geometry.max_sectors;
    dev.info.sector_count = geometry.sectors;
    dev.info.flags = bindings::IR0_BLOCK_FLAG_DMA_CAPABLE;
    if !geometry.rotational {
        dev.info.flags |= bindings::IR0_BLOCK_FLAG_NONROT;
    }
    // SAFETY: C copies the device; ctx and ops live for ever.
    from_c(unsafe { bindings::ir0_block_register(&mut dev) })
}
