// SPDX-License-Identifier: GPL-3.0-only
//! virtio-gpu (virtio 1.x, 5.7), 2D: the control queue and the display
//! modes the host offers. The DRM core drives scanout through it.

use core::sync::atomic::{AtomicBool, Ordering};

use crate::dma::DmaBuf;
use crate::drm;
use crate::errno::{Result, EIO, ENODEV, ENOSPC};
use crate::klog;
use crate::sync::Mutex;
use crate::virtio::{Buf, Channel, Transport, Wait};

const QUEUE_SIZE: u16 = 64;
/// The host answers each command or the device is gone.
const TIMEOUT_NS: u64 = 5_000_000_000;
const CONFIG_NUM_SCANOUTS: usize = 8;
const MAX_SCANOUTS: usize = 16;
/// A command and its response each fit one page.
const MSG_MAX: usize = 4096;

/// struct virtio_gpu_ctrl_hdr.
const HDR_LEN: usize = 24;
const CMD_GET_DISPLAY_INFO: u32 = 0x0100;
const RESP_OK_DISPLAY_INFO: u32 = 0x1101;
/// struct virtio_gpu_display_one: rect (x, y, width, height), enabled, flags.
const DISPLAY_ONE_LEN: usize = 24;

#[derive(Clone, Copy, Default)]
pub struct Mode {
    pub width: u32,
    pub height: u32,
}

struct Messages {
    command: DmaBuf,
    response: DmaBuf,
}

struct Gpu {
    channel: Channel,
    messages: Mutex<Option<Messages>>,
    scanouts: Mutex<[Option<Mode>; MAX_SCANOUTS]>,
}

static GPU: Gpu = Gpu {
    channel: Channel::new(),
    messages: Mutex::new(None),
    scanouts: Mutex::new([None; MAX_SCANOUTS]),
};
static BOUND: AtomicBool = AtomicBool::new(false);

/// Linux drivers/gpu/drm/virtio: name, desc and version as it reports them.
static DRIVER: drm::Driver = drm::Driver::new(
    c"virtio_gpu",
    c"virtio GPU",
    c"0",
    (0, 1, 0),
    drm::DRIVER_MODESET | drm::DRIVER_GEM,
);
static CARD: drm::Device = drm::Device::new(&DRIVER);
/// One output per scanout, up to the core's CRTC count.
const MAX_OUTPUTS: usize = 4;
static OUTPUTS: [drm::Output; MAX_OUTPUTS] = [const { drm::Output::new() }; MAX_OUTPUTS];
/// Linux virtio_gpu_formats: the host's XRGB8888.
static FORMATS: [u32; 1] = [drm::FORMAT_XRGB8888];

/// Send the command `fill` writes (its length returned) and check that
/// the response is `expect`; `read` then parses it.
fn command<R>(
    fill: impl FnOnce(&mut DmaBuf) -> usize,
    expect: u32,
    response_len: usize,
    read: impl FnOnce(&DmaBuf) -> R,
) -> Result<R> {
    let mut guard = GPU.messages.lock();
    let msgs = guard.as_mut().ok_or(ENODEV)?;
    let len = fill(&mut msgs.command);
    let out = Buf { phys: msgs.command.phys(0), len: len as u32, device_writes: false };
    let back = Buf { phys: msgs.response.phys(0), len: response_len as u32, device_writes: true };
    GPU.channel.call(&[out, back], Wait::Timeout(TIMEOUT_NS))?;
    if msgs.response.read32(0) != expect {
        return Err(EIO);
    }
    Ok(read(&msgs.response))
}

fn header(buf: &mut DmaBuf, kind: u32) {
    buf.write32(0, kind);
    buf.write32(4, 0);
    buf.write64(8, 0);
    buf.write32(16, 0);
    buf.write32(20, 0);
}

fn read_display_info(count: usize) -> Result {
    let modes = command(
        |c| {
            header(c, CMD_GET_DISPLAY_INFO);
            HDR_LEN
        },
        RESP_OK_DISPLAY_INFO,
        HDR_LEN + MAX_SCANOUTS * DISPLAY_ONE_LEN,
        |r| {
            let mut modes = [None; MAX_SCANOUTS];
            for (i, slot) in modes.iter_mut().enumerate().take(count) {
                let at = HDR_LEN + i * DISPLAY_ONE_LEN;
                if r.read32(at + 16) != 0 {
                    *slot = Some(Mode { width: r.read32(at + 8), height: r.read32(at + 12) });
                }
            }
            modes
        },
    )?;
    *GPU.scanouts.lock() = modes;
    Ok(())
}

/// The mode the host offers on `scanout`, if that output is connected.
pub fn mode(scanout: usize) -> Option<Mode> {
    GPU.scanouts.lock().get(scanout).copied().flatten()
}

/// The one virtio-gpu IR0 drives; a second device is refused.
pub fn probe(transport: Transport) -> Result {
    if BOUND.swap(true, Ordering::AcqRel) {
        return Err(ENOSPC);
    }
    let setup = || -> Result<Messages> {
        transport.negotiate(0)?;
        Ok(Messages { command: DmaBuf::zeroed(MSG_MAX)?, response: DmaBuf::zeroed(MSG_MAX)? })
    };
    let messages = match setup() {
        Ok(m) => m,
        Err(err) => {
            transport.fail();
            BOUND.store(false, Ordering::Release);
            return Err(err);
        }
    };
    let count = (transport.config_read32(CONFIG_NUM_SCANOUTS) as usize).min(MAX_SCANOUTS);
    *GPU.messages.lock() = Some(messages);
    GPU.channel.start(transport, QUEUE_SIZE, c"virtio-gpu")?;
    read_display_info(count)?;
    for (i, output) in OUTPUTS.iter().enumerate().take(count.min(MAX_OUTPUTS)) {
        CARD.add_output(output, &FORMATS)?;
        let m = mode(i).unwrap_or_default();
        output.set_mode(m.width, m.height);
        if m.width != 0 {
            klog::info(c"VIRTIO", format_args!("gpu: scanout {i} {}x{}", m.width, m.height));
        }
    }
    CARD.register()?;
    klog::info(c"VIRTIO", format_args!("gpu: /dev/dri/card{}", CARD.index()));
    Ok(())
}
