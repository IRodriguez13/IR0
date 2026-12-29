// SPDX-License-Identifier: GPL-3.0-only
//! virtio-gpu (virtio 1.x, 5.7): the control queue, the display modes
//! the host offers, the cursor queue, and the 3D capsets when VIRGL is
//! negotiated. The DRM core drives scanout and the cursor through it.

use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use crate::dma::DmaBuf;
use crate::drm;
use crate::errno::{Result, EINVAL, EIO, ENODEV, ENOMEM, ENOSPC};
use crate::klog;
use crate::sync::Mutex;
use crate::task;
use crate::virtio::{Buf, Channel, Transport, Wait};

/// VIRTIO_GPU_F_VIRGL: 3D commands (virtio spec 5.7.3). Bit 0.
const F_VIRGL: u64 = 1;
/// VIRTIO_GPU_F_EDID: CMD_GET_EDID. Bit 1.
const F_EDID: u64 = 2;
const QUEUE_SIZE: u16 = 64;
const CURSOR_QUEUE_SIZE: u16 = 16;
/// controlq and cursorq (5.7.2).
const CONTROLQ: usize = 0;
const CURSORQ: usize = 1;
/// The host answers each command or the device is gone.
const TIMEOUT_NS: u64 = 5_000_000_000;
/// struct virtio_gpu_config: events_read, events_clear, num_scanouts.
const CONFIG_EVENTS_READ: usize = 0;
const CONFIG_EVENTS_CLEAR: usize = 4;
const CONFIG_NUM_SCANOUTS: usize = 8;
/// struct virtio_gpu_config.num_capsets (virtio 5.7.4).
const CONFIG_NUM_CAPSETS: usize = 12;
/// The host's displays changed: a window of another size, for one.
const EVENT_DISPLAY: u32 = 1;
const MAX_SCANOUTS: usize = 16;
/// A command and its response each fit one page.
const MSG_MAX: usize = 4096;

/// struct virtio_gpu_ctrl_hdr.
const HDR_LEN: usize = 24;
const CMD_GET_DISPLAY_INFO: u32 = 0x0100;
const CMD_RESOURCE_CREATE_2D: u32 = 0x0101;
const CMD_RESOURCE_UNREF: u32 = 0x0102;
const CMD_SET_SCANOUT: u32 = 0x0103;
const CMD_RESOURCE_FLUSH: u32 = 0x0104;
const CMD_TRANSFER_TO_HOST_2D: u32 = 0x0105;
const CMD_RESOURCE_ATTACH_BACKING: u32 = 0x0106;
const CMD_GET_CAPSET_INFO: u32 = 0x0108;
const CMD_GET_CAPSET: u32 = 0x0109;
const CMD_GET_EDID: u32 = 0x010a;
const CMD_CTX_CREATE: u32 = 0x0200;
const CMD_CTX_DESTROY: u32 = 0x0201;
const CMD_CTX_ATTACH_RESOURCE: u32 = 0x0202;
const CMD_CTX_DETACH_RESOURCE: u32 = 0x0203;
const CMD_RESOURCE_CREATE_3D: u32 = 0x0204;
const CMD_TRANSFER_TO_HOST_3D: u32 = 0x0205;
const CMD_TRANSFER_FROM_HOST_3D: u32 = 0x0206;
const CMD_SUBMIT_3D: u32 = 0x0207;
const CMD_UPDATE_CURSOR: u32 = 0x0300;
const CMD_MOVE_CURSOR: u32 = 0x0301;
/// struct virtio_gpu_update_cursor: header, pos (scanout, x, y, padding),
/// resource, hot_x, hot_y, padding.
const CURSOR_CMD_LEN: usize = HDR_LEN + 32;
const RESP_OK_NODATA: u32 = 0x1100;
const RESP_OK_DISPLAY_INFO: u32 = 0x1101;
const RESP_OK_CAPSET_INFO: u32 = 0x1102;
const RESP_OK_CAPSET: u32 = 0x1103;
const RESP_OK_EDID: u32 = 0x1104;
/// struct virtio_gpu_resp_edid: header, size, padding, edid.
const EDID_MAX: usize = 1024;
/// Linux virtio_gpu_get_capsets() reads at most this many.
const MAX_CAPSETS: usize = 16;
/// Same cap as C virtgpu_add_capset().
const CAPSET_BYTES_MAX: usize = 256 * 1024;
/// enum virtio_gpu_formats for DRM's little-endian XRGB8888 and ARGB8888.
const FORMAT_B8G8R8X8_UNORM: u32 = 2;
const FORMAT_B8G8R8A8_UNORM: u32 = 1;
/// struct virtio_gpu_mem_entry: addr, length, padding.
const MEM_ENTRY_LEN: usize = 16;
const PAGE: usize = 4096;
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

/// What the host shows as a scanout's cursor.
#[derive(Clone, Copy, Default, PartialEq)]
struct Cursor {
    resource: u32,
    hot: (i32, i32),
}

struct Gpu {
    channel: Channel,
    messages: Mutex<Option<Messages>>,
    /// The cursor command; cursorq requests carry no response.
    cursor_msg: Mutex<Option<DmaBuf>>,
    scanouts: Mutex<[Option<Mode>; MAX_SCANOUTS]>,
    cursors: Mutex<[Cursor; MAX_OUTPUTS]>,
}

static GPU: Gpu = Gpu {
    channel: Channel::new(),
    messages: Mutex::new(None),
    cursor_msg: Mutex::new(None),
    scanouts: Mutex::new([None; MAX_SCANOUTS]),
    cursors: Mutex::new([Cursor { resource: 0, hot: (0, 0) }; MAX_OUTPUTS]),
};
static BOUND: AtomicBool = AtomicBool::new(false);
/// The device agreed to F_EDID.
static HAS_EDID: AtomicBool = AtomicBool::new(false);

/// Linux drivers/gpu/drm/virtio: name, desc and version as it reports them.
static DRIVER: drm::Driver = drm::Driver::new(
    c"virtio_gpu",
    c"virtio GPU",
    c"0",
    (0, 1, 0),
    drm::DRIVER_MODESET | drm::DRIVER_GEM | drm::DRIVER_RENDER | drm::DRIVER_ATOMIC | drm::DRIVER_CURSOR_HOTSPOT,
    Some(&drm::KmsFuncs::<GpuKms>::TABLE),
);
/// Resource ids name host-side images; 0 is none.
static NEXT_RESOURCE: AtomicU32 = AtomicU32::new(1);
static CARD: drm::Device = drm::Device::new(&DRIVER);
/// One output per scanout, up to the core's CRTC count.
const MAX_OUTPUTS: usize = 4;
static OUTPUTS: [drm::Output; MAX_OUTPUTS] = [const { drm::Output::new() }; MAX_OUTPUTS];
/// Linux virtio_gpu_formats: the host's XRGB8888.
static FORMATS: [u32; 1] = [drm::FORMAT_XRGB8888];
/// The cursor queue shows ARGB8888 images.
static CURSOR_FORMATS: [u32; 1] = [drm::FORMAT_ARGB8888];

/// Send the command `fill` writes (its length returned), with `extra`
/// after it when given, and check that the response is `expect`; `read`
/// then parses it.
fn command_with<R>(
    fill: impl FnOnce(&mut DmaBuf) -> usize,
    extra: Option<(&DmaBuf, usize)>,
    expect: u32,
    response_len: usize,
    read: impl FnOnce(&DmaBuf) -> R,
) -> Result<R> {
    let mut guard = GPU.messages.lock();
    let msgs = guard.as_mut().ok_or(ENODEV)?;
    let len = fill(&mut msgs.command);
    let out = Buf { phys: msgs.command.phys(0), len: len as u32, device_writes: false };
    let back = Buf { phys: msgs.response.phys(0), len: response_len as u32, device_writes: true };
    match extra {
        Some((buf, n)) => {
            let more = Buf { phys: buf.phys(0), len: n as u32, device_writes: false };
            GPU.channel.call_on(CONTROLQ, &[out, more, back], Wait::Timeout(TIMEOUT_NS))?;
        }
        None => {
            GPU.channel.call_on(CONTROLQ, &[out, back], Wait::Timeout(TIMEOUT_NS))?;
        }
    }
    if msgs.response.read32(0) != expect {
        return Err(EIO);
    }
    Ok(read(&msgs.response))
}

fn command<R>(
    fill: impl FnOnce(&mut DmaBuf) -> usize,
    expect: u32,
    response_len: usize,
    read: impl FnOnce(&DmaBuf) -> R,
) -> Result<R> {
    command_with(fill, None, expect, response_len, read)
}

/// A command answered with OK_NODATA.
fn simple(fill: impl FnOnce(&mut DmaBuf) -> usize) -> Result {
    command(fill, RESP_OK_NODATA, HDR_LEN, |_| ())
}

/// struct virtio_gpu_rect at `at`.
fn rect(c: &mut DmaBuf, at: usize, x: u32, y: u32, w: u32, h: u32) {
    c.write32(at, x);
    c.write32(at + 4, y);
    c.write32(at + 8, w);
    c.write32(at + 12, h);
}

fn header(buf: &mut DmaBuf, kind: u32) {
    header_ctx(buf, kind, 0);
}

fn header_ctx(buf: &mut DmaBuf, kind: u32, ctx_id: u32) {
    buf.write32(0, kind);
    buf.write32(4, 0);
    buf.write64(8, 0);
    buf.write32(16, ctx_id);
    buf.write32(20, 0);
}

/// Linux virtio_gpu_cmd_get_capset_info(): id, max version and max size
/// of capset index `idx`.
fn read_capset_info(idx: u32) -> Result<(u32, u32, u32)> {
    command(
        |c| {
            header(c, CMD_GET_CAPSET_INFO);
            c.write32(HDR_LEN, idx);
            c.write32(HDR_LEN + 4, 0);
            HDR_LEN + 8
        },
        RESP_OK_CAPSET_INFO,
        HDR_LEN + 16,
        |r| (r.read32(HDR_LEN), r.read32(HDR_LEN + 4), r.read32(HDR_LEN + 8)),
    )
}

/// Linux virtio_gpu_get_capsets(): ask the host for every capset it named.
fn load_capsets(count: usize) -> Result {
    for idx in 0..count.min(MAX_CAPSETS) {
        let (id, max_version, max_size) = read_capset_info(idx as u32)?;
        if max_size as usize > CAPSET_BYTES_MAX {
            return Err(EINVAL);
        }
        drm::add_capset(id, max_version, max_size)?;
        klog::info(
            c"VIRTIO",
            format_args!(
                "gpu: capset {idx} id {id} version {max_version} size {max_size}"
            ),
        );
    }
    Ok(())
}

/// Linux virtio_gpu_cmd_get_capset(): fill `out` with the host blob.
pub(crate) fn get_capset(id: u32, version: u32, out: &mut [u8]) -> Result<usize> {
    if out.is_empty() || out.len() > CAPSET_BYTES_MAX {
        return Err(EINVAL);
    }
    let resp_len = HDR_LEN + out.len();
    let resp = DmaBuf::zeroed(resp_len)?;
    let mut guard = GPU.messages.lock();
    let msgs = guard.as_mut().ok_or(ENODEV)?;
    header(&mut msgs.command, CMD_GET_CAPSET);
    msgs.command.write32(HDR_LEN, id);
    msgs.command.write32(HDR_LEN + 4, version);
    let cmd = Buf {
        phys: msgs.command.phys(0),
        len: (HDR_LEN + 8) as u32,
        device_writes: false,
    };
    let back = Buf {
        phys: resp.phys(0),
        len: resp_len as u32,
        device_writes: true,
    };
    GPU.channel
        .call_on(CONTROLQ, &[cmd, back], Wait::Timeout(TIMEOUT_NS))?;
    if resp.read32(0) != RESP_OK_CAPSET {
        return Err(EIO);
    }
    let n = out.len();
    resp.read_bytes(HDR_LEN, &mut out[..n]);
    Ok(n)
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

/// The EDID of `scanout` in `edid`: its length (Linux virtio_gpu_cmd_get_edids()).
fn read_edid(scanout: usize, edid: &mut [u8; EDID_MAX]) -> Result<usize> {
    command(
        |c| {
            header(c, CMD_GET_EDID);
            c.write32(HDR_LEN, scanout as u32);
            c.write32(HDR_LEN + 4, 0);
            HDR_LEN + 8
        },
        RESP_OK_EDID,
        HDR_LEN + 8 + EDID_MAX,
        |r| {
            let len = (r.read32(HDR_LEN) as usize).min(EDID_MAX);
            r.read_bytes(HDR_LEN + 8, &mut edid[..len]);
            len
        },
    )
}

/// What the host offers on each output: its mode first, then any other size.
fn update_outputs(count: usize) {
    for (i, output) in OUTPUTS.iter().enumerate().take(count.min(MAX_OUTPUTS)) {
        let m = mode(i).unwrap_or_default();
        output.set_mode(m.width, m.height);
        output.add_standard_modes();
        if HAS_EDID.load(Ordering::Relaxed) {
            let mut edid = [0u8; EDID_MAX];
            let len = read_edid(i, &mut edid).unwrap_or(0);
            if output.set_edid(&edid[..len]).is_err() {
                klog::error(c"VIRTIO", format_args!("gpu: scanout {i}: damaged EDID"));
            }
        }
        if m.width != 0 {
            klog::info(c"VIRTIO", format_args!("gpu: scanout {i} {}x{}", m.width, m.height));
        }
    }
}

/// The host's displays changed (Linux virtio_gpu_config_changed_work_func()).
/// The event is cleared before the question, so one that comes meanwhile
/// asks again.
fn display_changed() -> Result {
    if GPU.channel.config_read32(CONFIG_EVENTS_READ)? & EVENT_DISPLAY == 0 {
        return Ok(());
    }
    GPU.channel.config_write32(CONFIG_EVENTS_CLEAR, EVENT_DISPLAY)?;
    let count = (GPU.channel.config_read32(CONFIG_NUM_SCANOUTS)? as usize).min(MAX_SCANOUTS);
    read_display_info(count)?;
    update_outputs(count);
    CARD.hotplug_event()
}

extern "C" fn config_worker() {
    loop {
        if let Err(err) = display_changed() {
            klog::error(c"VIRTIO", format_args!("gpu: display change: error {}", err.to_c()));
        }
        GPU.channel.wait_config_change();
    }
}

/// The one virtio-gpu IR0 drives; a second device is refused.
pub fn probe(transport: Transport) -> Result {
    if BOUND.swap(true, Ordering::AcqRel) {
        return Err(ENOSPC);
    }
    let setup = || -> Result<(Messages, bool)> {
        // The device keeps what it offers of these (Linux virtgpu_drv.c
        // features[]). Blob and CONTEXT_INIT stay off: this
        // host's QEMU did not offer them to a Linux guest.
        let agreed = transport.negotiate(F_VIRGL | F_EDID)?;
        HAS_EDID.store(agreed & F_EDID != 0, Ordering::Relaxed);
        let virgl = agreed & F_VIRGL != 0;
        drm::set_virgl(virgl);
        *GPU.cursor_msg.lock() = Some(DmaBuf::zeroed(CURSOR_CMD_LEN)?);
        Ok((
            Messages {
                command: DmaBuf::zeroed(MSG_MAX)?,
                response: DmaBuf::zeroed(MSG_MAX)?,
            },
            virgl,
        ))
    };
    let (messages, virgl) = match setup() {
        Ok(m) => m,
        Err(err) => {
            transport.fail();
            BOUND.store(false, Ordering::Release);
            return Err(err);
        }
    };
    let count = (transport.config_read32(CONFIG_NUM_SCANOUTS) as usize).min(MAX_SCANOUTS);
    let num_capsets = transport.config_read32(CONFIG_NUM_CAPSETS) as usize;
    CARD.set_parent(transport.sysfs_device());
    *GPU.messages.lock() = Some(messages);
    GPU.channel.start_with_config(transport, &[QUEUE_SIZE, CURSOR_QUEUE_SIZE], c"virtio-gpu")?;
    read_display_info(count)?;
    if num_capsets != 0 {
        load_capsets(num_capsets)?;
    }
    for output in OUTPUTS.iter().take(count.min(MAX_OUTPUTS)) {
        CARD.add_output(output, &FORMATS, &CURSOR_FORMATS)?;
    }
    update_outputs(count);
    CARD.register()?;
    klog::info(
        c"VIRTIO",
        format_args!(
            "gpu: /dev/dri/card{} virgl {}",
            CARD.index(),
            if virgl { "on" } else { "off" }
        ),
    );
    // Without fbdev emulation the card still works for KMS clients.
    let _ = CARD.client_setup();
    // Without the thread it works too, with the modes it has now.
    if task::spawn_kernel(c"virtio_gpu", config_worker).is_err() {
        klog::error(c"VIRTIO", format_args!("gpu: display changes are not followed"));
    }
    Ok(())
}

fn resource_create(id: u32, format: u32, width: u32, height: u32) -> Result {
    simple(|c| {
        header(c, CMD_RESOURCE_CREATE_2D);
        c.write32(HDR_LEN, id);
        c.write32(HDR_LEN + 4, format);
        c.write32(HDR_LEN + 8, width);
        c.write32(HDR_LEN + 12, height);
        HDR_LEN + 16
    })
}

fn resource_unref(id: u32) -> Result {
    simple(|c| {
        header(c, CMD_RESOURCE_UNREF);
        c.write32(HDR_LEN, id);
        c.write32(HDR_LEN + 4, 0);
        HDR_LEN + 8
    })
}

/// Linux virtio_gpu_cmd_context_create(): context_init stays 0; Venus is off.
pub(crate) fn ctx_create(ctx_id: u32) -> Result {
    if ctx_id == 0 {
        return Err(EINVAL);
    }
    simple(|c| {
        header_ctx(c, CMD_CTX_CREATE, ctx_id);
        c.write32(HDR_LEN, 0);
        c.write32(HDR_LEN + 4, 0);
        let mut i = 0usize;
        while i < 64 {
            c.write32(HDR_LEN + 8 + i, 0);
            i += 4;
        }
        HDR_LEN + 8 + 64
    })
}

pub(crate) fn ctx_destroy(ctx_id: u32) -> Result {
    if ctx_id == 0 {
        return Err(EINVAL);
    }
    simple(|c| {
        header_ctx(c, CMD_CTX_DESTROY, ctx_id);
        HDR_LEN
    })
}

fn ctx_resource(kind: u32, ctx_id: u32, res_id: u32) -> Result {
    if ctx_id == 0 || res_id == 0 {
        return Err(EINVAL);
    }
    simple(|c| {
        header_ctx(c, kind, ctx_id);
        c.write32(HDR_LEN, res_id);
        c.write32(HDR_LEN + 4, 0);
        HDR_LEN + 8
    })
}

pub(crate) fn ctx_attach(ctx_id: u32, res_id: u32) -> Result {
    ctx_resource(CMD_CTX_ATTACH_RESOURCE, ctx_id, res_id)
}

pub(crate) fn ctx_detach(ctx_id: u32, res_id: u32) -> Result {
    ctx_resource(CMD_CTX_DETACH_RESOURCE, ctx_id, res_id)
}

pub(crate) fn resource_unref_id(id: u32) -> Result {
    if id == 0 {
        return Err(EINVAL);
    }
    resource_unref(id)
}

/// Linux virtio_gpu_cmd_resource_create_3d().
fn resource_create_3d(
    id: u32,
    target: u32,
    format: u32,
    bind: u32,
    width: u32,
    height: u32,
    depth: u32,
    array_size: u32,
    last_level: u32,
    nr_samples: u32,
    flags: u32,
) -> Result {
    simple(|c| {
        header(c, CMD_RESOURCE_CREATE_3D);
        c.write32(HDR_LEN, id);
        c.write32(HDR_LEN + 4, target);
        c.write32(HDR_LEN + 8, format);
        c.write32(HDR_LEN + 12, bind);
        c.write32(HDR_LEN + 16, width);
        c.write32(HDR_LEN + 20, height);
        c.write32(HDR_LEN + 24, depth);
        c.write32(HDR_LEN + 28, array_size);
        c.write32(HDR_LEN + 32, last_level);
        c.write32(HDR_LEN + 36, nr_samples);
        c.write32(HDR_LEN + 40, flags);
        c.write32(HDR_LEN + 44, 0);
        HDR_LEN + 48
    })
}

/// CREATE_2D or CREATE_3D, then ATTACH_BACKING of `pages`. Unrefs on attach
/// failure. Returns the host resource id.
pub(crate) fn resource_create_backed(
    virgl: bool,
    target: u32,
    format: u32,
    bind: u32,
    width: u32,
    height: u32,
    depth: u32,
    array_size: u32,
    last_level: u32,
    nr_samples: u32,
    flags: u32,
    pages: &[usize],
) -> Result<u32> {
    if pages.is_empty() || width == 0 || height == 0 {
        return Err(EINVAL);
    }
    let id = NEXT_RESOURCE.fetch_add(1, Ordering::Relaxed);
    if id == 0 {
        return Err(ENOMEM);
    }
    let created = if virgl {
        resource_create_3d(
            id, target, format, bind, width, height, depth, array_size, last_level,
            nr_samples, flags,
        )
    } else {
        resource_create(id, format, width, height)
    };
    created?;
    if let Err(err) = attach_backing(id, pages) {
        let _ = resource_unref(id);
        return Err(err);
    }
    Ok(id)
}

/// Linux virtio_gpu_cmd_submit(): SUBMIT_3D plus the command bytes.
/// The queue waits for OK_NODATA, so the host has finished the stream.
pub(crate) fn submit_3d(ctx_id: u32, cmd: &[u8]) -> Result {
    if ctx_id == 0 {
        return Err(EINVAL);
    }
    if cmd.is_empty() {
        return simple(|c| {
            header_ctx(c, CMD_SUBMIT_3D, ctx_id);
            c.write32(HDR_LEN, 0);
            c.write32(HDR_LEN + 4, 0);
            HDR_LEN + 8
        });
    }
    let mut payload = DmaBuf::zeroed(cmd.len())?;
    payload.write_bytes(0, cmd);
    command_with(
        |c| {
            header_ctx(c, CMD_SUBMIT_3D, ctx_id);
            c.write32(HDR_LEN, cmd.len() as u32);
            c.write32(HDR_LEN + 4, 0);
            HDR_LEN + 8
        },
        Some((&payload, cmd.len())),
        RESP_OK_NODATA,
        HDR_LEN,
        |_| (),
    )
}

/// Give the host the guest pages behind resource `id`, as few extents as
/// the frames allow.
fn attach_backing(id: u32, pages: &[usize]) -> Result {
    let mut entries = DmaBuf::zeroed(pages.len().max(1) * MEM_ENTRY_LEN)?;
    let mut count = 0usize;
    let mut i = 0usize;
    while i < pages.len() {
        let start = pages[i];
        let mut run = 1usize;
        while i + run < pages.len() && pages[i + run] == start + run * PAGE {
            run += 1;
        }
        let at = count * MEM_ENTRY_LEN;
        entries.write64(at, start as u64);
        entries.write32(at + 8, (run * PAGE) as u32);
        entries.write32(at + 12, 0);
        count += 1;
        i += run;
    }
    command_with(
        |c| {
            header(c, CMD_RESOURCE_ATTACH_BACKING);
            c.write32(HDR_LEN, id);
            c.write32(HDR_LEN + 4, count as u32);
            HDR_LEN + 8
        },
        Some((&entries, count * MEM_ENTRY_LEN)),
        RESP_OK_NODATA,
        HDR_LEN,
        |_| (),
    )
}

fn set_scanout(scanout: u32, id: u32, x: u32, y: u32, w: u32, h: u32) -> Result {
    simple(|c| {
        header(c, CMD_SET_SCANOUT);
        rect(c, HDR_LEN, x, y, w, h);
        c.write32(HDR_LEN + 16, scanout);
        c.write32(HDR_LEN + 20, id);
        HDR_LEN + 24
    })
}

/// Copy a rectangle of the guest pages into the host image.
fn transfer(id: u32, pitch: u32, x: u32, y: u32, w: u32, h: u32) -> Result {
    let offset = y as u64 * pitch as u64 + x as u64 * 4;
    transfer_to_host_2d(id, offset, x, y, w, h)
}

/// Linux virtio_gpu_cmd_transfer_to_host_2d(): guest pages at `offset`
/// into the host 2D resource. The queue waits for OK_NODATA.
pub(crate) fn transfer_to_host_2d(
    id: u32,
    offset: u64,
    x: u32,
    y: u32,
    w: u32,
    h: u32,
) -> Result {
    if id == 0 {
        return Err(EINVAL);
    }
    simple(|c| {
        header(c, CMD_TRANSFER_TO_HOST_2D);
        rect(c, HDR_LEN, x, y, w, h);
        c.write64(HDR_LEN + 16, offset);
        c.write32(HDR_LEN + 24, id);
        c.write32(HDR_LEN + 28, 0);
        HDR_LEN + 32
    })
}

/// Linux virtio_gpu_cmd_transfer_{to,from}_host_3d(). `from_host` picks
/// TRANSFER_FROM_HOST_3D; otherwise TRANSFER_TO_HOST_3D.
pub(crate) fn transfer_3d(
    from_host: bool,
    ctx_id: u32,
    res_id: u32,
    offset: u64,
    level: u32,
    stride: u32,
    layer_stride: u32,
    x: u32,
    y: u32,
    z: u32,
    w: u32,
    h: u32,
    d: u32,
) -> Result {
    if ctx_id == 0 || res_id == 0 {
        return Err(EINVAL);
    }
    let kind = if from_host {
        CMD_TRANSFER_FROM_HOST_3D
    } else {
        CMD_TRANSFER_TO_HOST_3D
    };
    simple(|c| {
        header_ctx(c, kind, ctx_id);
        c.write32(HDR_LEN, x);
        c.write32(HDR_LEN + 4, y);
        c.write32(HDR_LEN + 8, z);
        c.write32(HDR_LEN + 12, w);
        c.write32(HDR_LEN + 16, h);
        c.write32(HDR_LEN + 20, d);
        c.write64(HDR_LEN + 24, offset);
        c.write32(HDR_LEN + 32, res_id);
        c.write32(HDR_LEN + 36, level);
        c.write32(HDR_LEN + 40, stride);
        c.write32(HDR_LEN + 44, layer_stride);
        HDR_LEN + 48
    })
}

/// Bring a rectangle of a dumb buffer to the host. The image of a buffer that
/// is a host resource is there already, drawn or transferred by its client,
/// and the guest's pages may never have had it (Linux bo->dumb).
fn upload(fb: &drm::Framebuffer, x: u32, y: u32, w: u32, h: u32) -> Result {
    if fb.host_resource().is_some() {
        return Ok(());
    }
    transfer(fb.driver_data() as u32, fb.pitch(), x, y, w, h)
}

/// upload(), then show the rectangle.
fn upload_and_flush(fb: &drm::Framebuffer, x: u32, y: u32, w: u32, h: u32) -> Result {
    let id = fb.driver_data() as u32;
    upload(fb, x, y, w, h)?;
    simple(|c| {
        header(c, CMD_RESOURCE_FLUSH);
        rect(c, HDR_LEN, x, y, w, h);
        c.write32(HDR_LEN + 16, id);
        c.write32(HDR_LEN + 20, 0);
        HDR_LEN + 24
    })
}

/// UPDATE_CURSOR (a new image, resource 0 hides it) or MOVE_CURSOR on the
/// cursor queue (Linux virtio_gpu_cursor_ping()).
fn cursor_command(kind: u32, scanout: u32, pos: (i32, i32), cursor: Cursor) -> Result {
    let mut guard = GPU.cursor_msg.lock();
    let c = guard.as_mut().ok_or(ENODEV)?;
    header(c, kind);
    c.write32(HDR_LEN, scanout);
    c.write32(HDR_LEN + 4, pos.0 as u32);
    c.write32(HDR_LEN + 8, pos.1 as u32);
    c.write32(HDR_LEN + 12, 0);
    c.write32(HDR_LEN + 16, cursor.resource);
    c.write32(HDR_LEN + 20, cursor.hot.0 as u32);
    c.write32(HDR_LEN + 24, cursor.hot.1 as u32);
    c.write32(HDR_LEN + 28, 0);
    let out = Buf { phys: c.phys(0), len: CURSOR_CMD_LEN as u32, device_writes: false };
    GPU.channel.call_on(CURSORQ, &[out], Wait::Timeout(TIMEOUT_NS)).map(|_| ())
}

/// Show the cursor plane: a new image or hotspot needs its pixels on the
/// host and an update, a new position only a move.
fn cursor_update(plane: &drm::Plane) -> Result {
    let scanout = plane.possible_crtc();
    let slot = scanout as usize;
    if slot >= MAX_OUTPUTS {
        return Err(EINVAL);
    }
    let (want, pos) = match (plane.crtc_index(), plane.fb()) {
        (Some(_), Some(fb)) => {
            let cursor = Cursor { resource: fb.driver_data() as u32, hot: plane.hotspot() };
            (cursor, plane.position())
        }
        _ => (Cursor::default(), (0, 0)),
    };
    let mut cursors = GPU.cursors.lock();
    if cursors[slot] == want && want.resource != 0 {
        return cursor_command(CMD_MOVE_CURSOR, scanout, pos, want);
    }
    if let (true, Some(fb)) = (want.resource != 0, plane.fb()) {
        upload(&fb, 0, 0, fb.width(), fb.height())?;
    }
    cursor_command(CMD_UPDATE_CURSOR, scanout, pos, want)?;
    cursors[slot] = want;
    Ok(())
}

struct GpuKms;

impl drm::Kms for GpuKms {
    fn fb_create(fb: &drm::Framebuffer) -> Result {
        let format = match fb.format() {
            drm::FORMAT_XRGB8888 => FORMAT_B8G8R8X8_UNORM,
            drm::FORMAT_ARGB8888 => FORMAT_B8G8R8A8_UNORM,
            _ => return Err(EINVAL),
        };
        if let Some(id) = fb.host_resource() {
            fb.set_driver_data(id as usize);
            return Ok(());
        }
        // The host reads the backing with its own stride: width * 4.
        if fb.offset() != 0 || fb.pitch() != fb.width() * 4 {
            return Err(EINVAL);
        }
        let id = NEXT_RESOURCE.fetch_add(1, Ordering::Relaxed);
        resource_create(id, format, fb.width(), fb.height())?;
        if let Err(err) = attach_backing(id, fb.pages()) {
            let _ = resource_unref(id);
            return Err(err);
        }
        fb.set_driver_data(id as usize);
        Ok(())
    }

    fn fb_destroy(fb: &drm::Framebuffer) {
        let id = fb.driver_data() as u32;
        // A client's resource goes with its GEM object.
        if id != 0 && fb.host_resource().is_none() {
            let _ = resource_unref(id);
        }
    }

    fn plane_update(plane: &drm::Plane) {
        if plane.is_cursor() {
            if cursor_update(plane).is_err() {
                klog::error(c"VIRTIO", format_args!("gpu: cursor update failed"));
            }
            return;
        }
        let result = match (plane.crtc_index(), plane.fb()) {
            (Some(scanout), Some(fb)) => {
                let id = fb.driver_data() as u32;
                let (x, y, w, h) = plane.src();
                set_scanout(scanout, id, x, y, w, h)
                    .and_then(|_| upload_and_flush(&fb, x, y, w, h))
            }
            _ => set_scanout(plane.possible_crtc(), 0, 0, 0, 0, 0),
        };
        if result.is_err() {
            klog::error(c"VIRTIO", format_args!("gpu: scanout update failed"));
        }
    }

    fn fb_dirty(fb: &drm::Framebuffer, clips: &[drm::Rect]) {
        let whole = [drm::Rect { x1: 0, y1: 0, x2: fb.width() as u16, y2: fb.height() as u16 }];
        let clips = if clips.is_empty() { &whole[..] } else { clips };
        for r in clips {
            let x2 = (r.x2 as u32).min(fb.width());
            let y2 = (r.y2 as u32).min(fb.height());
            if x2 <= r.x1 as u32 || y2 <= r.y1 as u32 {
                continue;
            }
            let (x, y) = (r.x1 as u32, r.y1 as u32);
            if upload_and_flush(fb, x, y, x2 - x, y2 - y).is_err() {
                klog::error(c"VIRTIO", format_args!("gpu: flush failed"));
                return;
            }
        }
    }
}
