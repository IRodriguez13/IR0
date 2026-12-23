// SPDX-License-Identifier: GPL-3.0-only
//! virtio-blk (virtio 1.x, 5.2): each disk is vda, vdb, ... in the order
//! the bus finds them. One request in flight per disk; its interrupt ends
//! the wait.

use core::sync::atomic::{AtomicUsize, Ordering};

use crate::block::{self, DmaTarget};
use crate::dma::DmaBuf;
use crate::errno::{Result, EINVAL, EIO, ENODEV, ENOSPC};
use crate::irq::{self, Handler, Registration};
use crate::klog;
use crate::sync::{Completion, Mutex, SpinLock};
use crate::virtio::{Buf, Queue, Transport};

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

struct State {
    transport: Transport,
    queue: Queue,
    request: DmaBuf,
    capacity: u64,
    flush: bool,
    /// A request timed out: the device may still own its buffers.
    broken: bool,
}

struct Disk {
    io: Mutex<()>,
    state: SpinLock<Option<State>>,
    irq: SpinLock<Option<Registration>>,
    done: Completion,
}

impl Disk {
    const fn new() -> Self {
        Self {
            io: Mutex::new(()),
            state: SpinLock::new(None),
            irq: SpinLock::new(None),
            done: Completion::new(),
        }
    }

    fn submit(&self, kind: u32, lba: u64, data: Option<(DmaTarget, u32)>) -> Result {
        let _io = self.io.lock();
        self.done.reinit();
        {
            let mut guard = self.state.lock();
            let st = guard.as_mut().ok_or(ENODEV)?;
            if st.broken {
                return Err(EIO);
            }
            if let Some((_, sectors)) = data {
                if sectors == 0 || sectors > MAX_SECTORS || lba > st.capacity
                    || sectors as u64 > st.capacity - lba
                {
                    return Err(EINVAL);
                }
            }
            st.request.write32(0, kind);
            st.request.write32(4, 0);
            st.request.write64(8, lba);
            st.request.write8(STATUS_AT, STATUS_NONE);
            let header = Buf { phys: st.request.phys(0), len: HEADER_LEN, device_writes: false };
            let status = Buf { phys: st.request.phys(STATUS_AT), len: 1, device_writes: true };
            match data {
                Some((t, _)) => {
                    let body = Buf { phys: t.phys, len: t.len, device_writes: kind == T_IN };
                    st.queue.add(&[header, body, status])?;
                }
                None => {
                    st.queue.add(&[header, status])?;
                }
            }
            st.transport.notify(&st.queue);
        }
        let finished = self.done.wait_timeout(TIMEOUT_NS);
        let mut guard = self.state.lock();
        let st = guard.as_mut().ok_or(ENODEV)?;
        if !finished {
            st.broken = true;
            klog::error(c"VIRTIO", format_args!("blk: request timed out, disk disabled"));
            return Err(EIO);
        }
        if st.request.read8(STATUS_AT) != STATUS_OK {
            return Err(EIO);
        }
        Ok(())
    }
}

impl Handler for Disk {
    fn handle(&self) {
        let mut guard = self.state.lock();
        let Some(st) = guard.as_mut() else {
            return;
        };
        st.transport.ack_interrupt();
        while st.queue.pop_used().is_some() {
            self.done.complete();
        }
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
        let flush = self.state.lock().as_ref().is_some_and(|st| st.flush);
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
    let setup = (|| {
        if capacity == 0 {
            return Err(ENODEV);
        }
        let queue = transport.queue(0, QUEUE_SIZE)?;
        let request = DmaBuf::zeroed(REQUEST_LEN)?;
        Ok((queue, request))
    })();
    let (queue, request) = match setup {
        Ok(parts) => parts,
        Err(err) => {
            transport.fail();
            return Err(err);
        }
    };
    let irq = transport.irq();
    *disk.state.lock() = Some(State {
        transport,
        queue,
        request,
        capacity,
        flush: features & F_FLUSH != 0,
        broken: false,
    });
    let registration = match irq::request(irq, disk, c"virtio-blk") {
        Ok(r) => r,
        Err(err) => {
            if let Some(st) = disk.state.lock().take() {
                st.transport.fail();
            }
            return Err(err);
        }
    };
    *disk.irq.lock() = Some(registration);
    if let Some(st) = disk.state.lock().as_ref() {
        st.transport.ready();
    }
    let name = [b'v', b'd', b'a' + n as u8];
    let name = core::str::from_utf8(&name).map_err(|_| EINVAL)?;
    block::register(disk, name, capacity, MAX_SECTORS)?;
    FOUND.store(n + 1, Ordering::Relaxed);
    klog::info(c"VIRTIO", format_args!("{name}: {capacity} sectors, irq {irq}"));
    Ok(())
}
