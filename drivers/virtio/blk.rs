// SPDX-License-Identifier: GPL-3.0-only
//! virtio-blk (virtio 1.x, 5.2): each disk is vda, vdb, ... in the order
//! the bus finds them. One request in flight per disk; its interrupt ends
//! the wait.

use core::sync::atomic::{AtomicUsize, Ordering};

use crate::block::{self, DmaTarget};
use crate::dma::DmaBuf;
use crate::errno::{Result, EINVAL, EIO, ENODEV, ENOSPC};
use crate::klog;
use crate::sync::Mutex;
use crate::virtio::{Buf, Channel, Transport, Wait};

const MAX_DISKS: usize = 8;
/// Header, data and status of one request.
const QUEUE_SIZE: u16 = 16;
const MAX_SECTORS: u32 = 128;
/// The Linux block layer's request timeout.
const TIMEOUT_NS: u64 = 30_000_000_000;
const F_FLUSH: u64 = 1 << 9;
const T_IN: u32 = 0;
const T_OUT: u32 = 1;
const T_FLUSH: u32 = 4;
/// struct virtio_blk_outhdr, then the status byte the device writes.
const HEADER_LEN: u32 = 16;
const STATUS_AT: usize = 16;
const REQUEST_LEN: usize = 32;
const STATUS_OK: u8 = 0;
const STATUS_NONE: u8 = 0xff;
const CONFIG_CAPACITY: usize = 0;

struct Request {
    header: DmaBuf,
    capacity: u64,
    flush: bool,
}

struct Disk {
    channel: Channel,
    /// Held across filling the header, the call and reading the status.
    request: Mutex<Option<Request>>,
}

impl Disk {
    const fn new() -> Self {
        Self {
            channel: Channel::new(),
            request: Mutex::new(None),
        }
    }

    fn submit(&self, kind: u32, lba: u64, data: Option<(DmaTarget, u32)>) -> Result {
        let mut guard = self.request.lock();
        let req = guard.as_mut().ok_or(ENODEV)?;
        if let Some((_, sectors)) = data {
            if sectors == 0 || sectors > MAX_SECTORS || lba > req.capacity
                || sectors as u64 > req.capacity - lba
            {
                return Err(EINVAL);
            }
        }
        req.header.write32(0, kind);
        req.header.write32(4, 0);
        req.header.write64(8, lba);
        req.header.write8(STATUS_AT, STATUS_NONE);
        let header = Buf { phys: req.header.phys(0), len: HEADER_LEN, device_writes: false };
        let status = Buf { phys: req.header.phys(STATUS_AT), len: 1, device_writes: true };
        match data {
            Some((t, _)) => {
                let body = Buf { phys: t.phys, len: t.len, device_writes: kind == T_IN };
                self.channel.call(&[header, body, status], Wait::Timeout(TIMEOUT_NS))?;
            }
            None => {
                self.channel.call(&[header, status], Wait::Timeout(TIMEOUT_NS))?;
            }
        }
        if req.header.read8(STATUS_AT) != STATUS_OK {
            return Err(EIO);
        }
        Ok(())
    }
}

impl block::Device for Disk {
    fn read(&self, lba: u64, sectors: u32, buf: DmaTarget) -> Result {
        self.submit(T_IN, lba, Some((buf, sectors)))
    }

    fn write(&self, lba: u64, sectors: u32, buf: DmaTarget) -> Result {
        self.submit(T_OUT, lba, Some((buf, sectors)))
    }

    fn flush(&self) -> Result {
        let flush = self.request.lock().as_ref().is_some_and(|r| r.flush);
        if flush {
            self.submit(T_FLUSH, 0, None)
        } else {
            Ok(())
        }
    }
}

static DISKS: [Disk; MAX_DISKS] = [const { Disk::new() }; MAX_DISKS];
static FOUND: AtomicUsize = AtomicUsize::new(0);

/// Set up the disk behind `transport` and offer it to the block layer.
pub fn probe(transport: Transport) -> Result {
    let n = FOUND.load(Ordering::Relaxed);
    if n >= MAX_DISKS {
        return Err(ENOSPC);
    }
    let disk = &DISKS[n];
    let features = transport.negotiate(F_FLUSH)?;
    let capacity = transport.config_read32(CONFIG_CAPACITY) as u64
        | (transport.config_read32(CONFIG_CAPACITY + 4) as u64) << 32;
    let header = match (capacity, DmaBuf::zeroed(REQUEST_LEN)) {
        (0, _) => Err(ENODEV),
        (_, h) => h,
    };
    let header = match header {
        Ok(h) => h,
        Err(err) => {
            transport.fail();
            return Err(err);
        }
    };
    *disk.request.lock() = Some(Request { header, capacity, flush: features & F_FLUSH != 0 });
    let parent = transport.sysfs_device();
    disk.channel.start(transport, &[QUEUE_SIZE], c"virtio-blk")?;
    let name = [b'v', b'd', b'a' + n as u8];
    let name = core::str::from_utf8(&name).map_err(|_| EINVAL)?;
    // Linux virtio_blk: a dynamic major, 16 minors per disk.
    let numbers = block::Numbers {
        major: 0,
        major_name: c"virtblk",
        first_minor: 0,
        minors: 16,
        parent,
    };
    let geometry = block::Geometry {
        sectors: capacity,
        max_sectors: MAX_SECTORS,
        rotational: true,
    };
    block::register(disk, name, geometry, numbers)?;
    FOUND.store(n + 1, Ordering::Relaxed);
    let irq = disk.channel.irq().unwrap_or(0);
    klog::info(c"VIRTIO", format_args!("{name}: {capacity} sectors, irq {irq}"));
    Ok(())
}
