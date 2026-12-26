// SPDX-License-Identifier: GPL-3.0-only
//! A device's virtqueues, each carrying one request at a time: the caller
//! sleeps until the device's interrupt hands the request back.

use core::ffi::CStr;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use crate::errno::{Result, EINVAL, EIO, ENODEV};
use crate::irq::{self, Handler, Registration};
use crate::klog;
use crate::sync::{Completion, Mutex, SpinLock};
use crate::virtio::{Buf, Queue, Transport};

/// Queues of one device a channel drives (virtio-gpu: control and cursor).
const MAX_QUEUES: usize = 2;

struct Link {
    transport: Transport,
    queues: [Option<Queue>; MAX_QUEUES],
    /// The device was given up: it was reset, or it still owns a buffer.
    broken: bool,
}

/// One queue's request in flight: one at a time.
struct Lane {
    io: Mutex<()>,
    done: Completion,
    written: AtomicU32,
    /// A killed caller left its request with the device.
    abandoned: AtomicBool,
}

impl Lane {
    const fn new() -> Self {
        Self {
            io: Mutex::new(()),
            done: Completion::new(),
            written: AtomicU32::new(0),
            abandoned: AtomicBool::new(false),
        }
    }
}

/// A device's virtqueues and the interrupt they share (Linux
/// virtio_device and its vring_interrupt()s).
pub struct Channel {
    link: SpinLock<Option<Link>>,
    irq: SpinLock<Option<Registration>>,
    lanes: [Lane; MAX_QUEUES],
}

/// How long a caller waits for the device.
#[derive(Clone, Copy)]
pub enum Wait {
    /// Then the device is taken as dead (the Linux block layer's way).
    Timeout(u64),
    /// For ever, unless the caller is killed (Linux wait_event_killable()).
    Killable,
}

impl Channel {
    pub const fn new() -> Self {
        Self {
            link: SpinLock::new(None),
            irq: SpinLock::new(None),
            lanes: [const { Lane::new() }; MAX_QUEUES],
        }
    }

    /// Take a negotiated device: queue i of up to `sizes[i]` entries, the
    /// interrupt, then DRIVER_OK. On error the device is marked failed.
    pub fn start(&'static self, transport: Transport, sizes: &[u16], name: &'static CStr) -> Result {
        let mut queues = [const { None }; MAX_QUEUES];
        if sizes.is_empty() || sizes.len() > MAX_QUEUES {
            transport.fail();
            return Err(EINVAL);
        }
        for (i, &size) in sizes.iter().enumerate() {
            match transport.queue(i as u16, size) {
                Ok(q) => queues[i] = Some(q),
                Err(err) => {
                    transport.fail();
                    return Err(err);
                }
            }
        }
        let irq = transport.irq();
        *self.link.lock() = Some(Link { transport, queues, broken: false });
        match irq::request(irq, self, name) {
            Ok(r) => *self.irq.lock() = Some(r),
            Err(err) => {
                if let Some(link) = self.link.lock().take() {
                    link.transport.fail();
                }
                return Err(err);
            }
        }
        if let Some(link) = self.link.lock().as_ref() {
            link.transport.ready();
        }
        Ok(())
    }

    pub fn irq(&self) -> Option<u32> {
        self.link.lock().as_ref().map(|l| l.transport.irq())
    }

    /// Offer `bufs` as one request on queue 0 and sleep until the device
    /// returns it. Returns how many bytes the device wrote.
    pub fn call(&self, bufs: &[Buf], wait: Wait) -> Result<u32> {
        self.call_on(0, bufs, wait)
    }

    /// call() on queue `index`.
    pub fn call_on(&self, index: usize, bufs: &[Buf], wait: Wait) -> Result<u32> {
        let lane = self.lanes.get(index).ok_or(EINVAL)?;
        let _io = lane.io.lock();
        // The buffers of a killed caller's request are the device's until
        // it hands them back; only one request is in flight per queue.
        if lane.abandoned.load(Ordering::Acquire) {
            lane.done.wait_killable()?;
            lane.abandoned.store(false, Ordering::Release);
        }
        lane.done.reinit();
        {
            let mut guard = self.link.lock();
            let link = guard.as_mut().ok_or(ENODEV)?;
            if link.broken {
                return Err(EIO);
            }
            let queue = link.queues[index].as_mut().ok_or(EINVAL)?;
            queue.add(bufs)?;
            link.transport.notify(queue);
        }
        match wait {
            Wait::Timeout(ns) => {
                if !lane.done.wait_timeout(ns) {
                    // The caller takes its buffer back only once the device
                    // cannot write it. Reset does that (virtio 2.4.1). If the
                    // device will not reset, wait until it returns the request.
                    let reset = self
                        .link
                        .lock()
                        .as_ref()
                        .map(|link| link.transport.reset())
                        .unwrap_or(Err(EIO));
                    if reset.is_err() {
                        klog::error(
                            c"VIRTIO",
                            format_args!("request timed out and the device did not reset"),
                        );
                        while !lane.done.wait_timeout(ns) {}
                    }
                    if let Some(link) = self.link.lock().as_mut() {
                        link.broken = true;
                    }
                    klog::error(c"VIRTIO", format_args!("request timed out, device disabled"));
                    return Err(EIO);
                }
            }
            Wait::Killable => {
                if let Err(err) = lane.done.wait_killable() {
                    lane.abandoned.store(true, Ordering::Release);
                    return Err(err);
                }
            }
        }
        Ok(lane.written.load(Ordering::Acquire))
    }
}

impl Handler for Channel {
    fn handle(&self) {
        let mut guard = self.link.lock();
        let Some(link) = guard.as_mut() else {
            return;
        };
        if !link.transport.ack_interrupt() {
            return;
        }
        for (queue, lane) in link.queues.iter_mut().zip(self.lanes.iter()) {
            let Some(queue) = queue.as_mut() else {
                continue;
            };
            while let Some((_, len)) = queue.pop_used() {
                lane.written.store(len, Ordering::Release);
                lane.done.complete();
            }
        }
    }
}
