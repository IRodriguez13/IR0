// SPDX-License-Identifier: GPL-3.0-only
//! virtio-9p (virtio 1.x, 5.11): the transport of the 9P client
//! (drivers/virtio/virtio_9p.c). Each exchange is one T-message out and
//! its R-message back; the device's interrupt ends the wait.

use core::sync::atomic::{AtomicBool, Ordering};

use crate::dma::DmaBuf;
use crate::errno::{Result, EINVAL, EIO, ENODEV, ENOSPC};
use crate::p9;
use crate::sync::Mutex;
use crate::virtio::{Buf, Channel, Transport};

/// The client's msize: no message is larger.
const MSG_MAX: usize = 8192;
const QUEUE_SIZE: u16 = 16;
/// A 9P server answers or the share is gone (Linux p9 waits forever).
const TIMEOUT_NS: u64 = 30_000_000_000;

struct Buffers {
    request: DmaBuf,
    response: DmaBuf,
}

struct Share {
    channel: Channel,
    buffers: Mutex<Option<Buffers>>,
}

static SHARE: Share = Share {
    channel: Channel::new(),
    buffers: Mutex::new(None),
};
static BOUND: AtomicBool = AtomicBool::new(false);

/// The one 9P share IR0 mounts; a second device is refused.
pub fn probe(transport: Transport) -> Result {
    if BOUND.swap(true, Ordering::AcqRel) {
        return Err(ENOSPC);
    }
    let setup = || -> Result<Buffers> {
        transport.negotiate(0)?;
        Ok(Buffers {
            request: DmaBuf::zeroed(MSG_MAX)?,
            response: DmaBuf::zeroed(MSG_MAX)?,
        })
    };
    let buffers = match setup() {
        Ok(b) => b,
        Err(err) => {
            transport.fail();
            BOUND.store(false, Ordering::Release);
            return Err(err);
        }
    };
    *SHARE.buffers.lock() = Some(buffers);
    SHARE.channel.start(transport, QUEUE_SIZE, c"virtio-9p")?;
    p9::client_start()
}

fn transfer(input: &[u8], output: &mut [u8]) -> Result<usize> {
    if input.is_empty() || input.len() > MSG_MAX {
        return Err(EINVAL);
    }
    let mut guard = SHARE.buffers.lock();
    let bufs = guard.as_mut().ok_or(ENODEV)?;
    bufs.request.write_bytes(0, input);
    let out = Buf { phys: bufs.request.phys(0), len: input.len() as u32, device_writes: false };
    let back = Buf { phys: bufs.response.phys(0), len: MSG_MAX as u32, device_writes: true };
    let written = SHARE.channel.call(&[out, back], TIMEOUT_NS)? as usize;
    if written > MSG_MAX {
        return Err(EIO);
    }
    let copied = written.min(output.len());
    bufs.response.read_bytes(0, &mut output[..copied]);
    Ok(written)
}

c_exchange! {
    /// The 9P client's transport: send `input`, receive the reply into
    /// `output`. Returns the reply's length, or a negative errno.
    fn virtio_9p_exchange(input, output) {
        transfer(input, output)
    }
}
