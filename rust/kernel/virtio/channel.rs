// SPDX-License-Identifier: GPL-3.0-only
//! One virtqueue that carries one request at a time: the caller sleeps
//! until the device's interrupt hands the request back.

use core::ffi::CStr;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use crate::errno::{Result, EIO, ENODEV};
use crate::irq::{self, Handler, Registration};
use crate::klog;
use crate::sync::{Completion, Mutex, SpinLock};
use crate::virtio::{Buf, Queue, Transport};

struct Link {
    transport: Transport,
    queue: Queue,
    /// A request timed out: the device may still own its buffers.
    broken: bool,
}

pub struct Channel {
    io: Mutex<()>,
    link: SpinLock<Option<Link>>,
    irq: SpinLock<Option<Registration>>,
    done: Completion,
    written: AtomicU32,
    /// A killed caller left its request with the device.
    abandoned: AtomicBool,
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
            io: Mutex::new(()),
            link: SpinLock::new(None),
            irq: SpinLock::new(None),
            done: Completion::new(),
            written: AtomicU32::new(0),
            abandoned: AtomicBool::new(false),
        }
    }

    /// Take a negotiated device: queue 0 of up to `size` entries, its
    /// interrupt, then DRIVER_OK. On error the device is marked failed.
    pub fn start(&'static self, transport: Transport, size: u16, name: &'static CStr) -> Result {
        let queue = match transport.queue(0, size) {
            Ok(q) => q,
            Err(err) => {
                transport.fail();
                return Err(err);
            }
        };
        let irq = transport.irq();
        *self.link.lock() = Some(Link { transport, queue, broken: false });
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

    /// Offer `bufs` as one request and sleep until the device returns it.
    /// Returns how many bytes the device wrote.
    pub fn call(&self, bufs: &[Buf], wait: Wait) -> Result<u32> {
        let _io = self.io.lock();
        // The buffers of a killed caller's request are the device's until
        // it hands them back; only one request is in flight.
        if self.abandoned.load(Ordering::Acquire) {
            self.done.wait_killable()?;
            self.abandoned.store(false, Ordering::Release);
        }
        self.done.reinit();
        {
            let mut guard = self.link.lock();
            let link = guard.as_mut().ok_or(ENODEV)?;
            if link.broken {
                return Err(EIO);
            }
            link.queue.add(bufs)?;
            link.transport.notify(&link.queue);
        }
        match wait {
            Wait::Timeout(ns) => {
                if !self.done.wait_timeout(ns) {
                    if let Some(link) = self.link.lock().as_mut() {
                        link.broken = true;
                    }
                    klog::error(c"VIRTIO", format_args!("request timed out, device disabled"));
                    return Err(EIO);
                }
            }
            Wait::Killable => {
                if let Err(err) = self.done.wait_killable() {
                    self.abandoned.store(true, Ordering::Release);
                    return Err(err);
                }
            }
        }
        Ok(self.written.load(Ordering::Acquire))
    }
}

impl Handler for Channel {
    fn handle(&self) {
        let mut guard = self.link.lock();
        let Some(link) = guard.as_mut() else {
            return;
        };
        link.transport.ack_interrupt();
        while let Some((_, len)) = link.queue.pop_used() {
            self.written.store(len, Ordering::Release);
            self.done.complete();
        }
    }
}
