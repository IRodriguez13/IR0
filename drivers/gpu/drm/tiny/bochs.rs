// SPDX-License-Identifier: GPL-3.0-only
//! QEMU's standard VGA and bochs-display: the Bochs "dispi" interface
//! (Linux drivers/gpu/drm/tiny/bochs.c). One output, no cursor; the core's
//! framebuffers live in system memory and are copied into VRAM, which the
//! device scans out from offset 0 (Linux's shadow-plane bochs does the
//! same).

use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use crate::drm;
use crate::errno::{Result, EINVAL, ENODEV, ENOSPC};
use crate::klog;
use crate::mmio::Regs;
use crate::pci;
use crate::sync::Mutex;

/// BAR 2: the EDID blob, VGA ports at 0x400, dispi at 0x500, QEMU's
/// extended registers at 0x600.
const MMIO_BAR: u8 = 2;
const MMIO_SIZE: usize = 4096;
const VRAM_BAR: u8 = 0;
const EDID_LEN: usize = 128;
const EDID_EXTENSIONS: usize = 126;
const VGA_BASE: usize = 0x400;
const DISPI_BASE: usize = 0x500;
const QEXT_SIZE: usize = 0x600;
const QEXT_ENDIAN: usize = 0x604;
const QEXT_LITTLE_ENDIAN: u32 = 0x1e1e_1e1e;
/// The extended registers exist from PCI revision 2 on.
const QEXT_REVISION: u8 = 2;
const PCI_REVISION: u8 = 0x08;

/// VGA ports as offsets from 0x3c0 (include/video/vga.h).
const VGA_ATT_W: u16 = 0x3c0;
const VGA_MIS_W: u16 = 0x3c2;
const VGA_IS1_RC: u16 = 0x3da;
const VGA_MIS_COLOR: u8 = 0x01;
/// Attribute index bit 5: the palette drives the screen.
const VGA_AR_ENABLE_DISPLAY: u8 = 0x20;

const DISPI_INDEX_ID: u16 = 0x0;
const DISPI_INDEX_XRES: u16 = 0x1;
const DISPI_INDEX_YRES: u16 = 0x2;
const DISPI_INDEX_BPP: u16 = 0x3;
const DISPI_INDEX_ENABLE: u16 = 0x4;
const DISPI_INDEX_BANK: u16 = 0x5;
const DISPI_INDEX_VIRT_WIDTH: u16 = 0x6;
const DISPI_INDEX_VIRT_HEIGHT: u16 = 0x7;
const DISPI_INDEX_X_OFFSET: u16 = 0x8;
const DISPI_INDEX_Y_OFFSET: u16 = 0x9;
const DISPI_INDEX_VIDEO_MEMORY_64K: u16 = 0xa;
const DISPI_ID0: u16 = 0xb0c0;
const DISPI_ENABLED: u16 = 0x01;
const DISPI_LFB_ENABLED: u16 = 0x40;
const BPP: u16 = 32;
const CPP: u32 = 4;

/// Linux bochs defx/defy: the mode without an EDID.
const DEFAULT_MODE: (u32, u32) = (1024, 768);

/// What the scanout shows: the framebuffer (its driver data) and its
/// source rectangle, which sits at VRAM offset 0.
#[derive(Clone, Copy, PartialEq)]
struct Scanout {
    fb: usize,
    x: u32,
    y: u32,
    width: u32,
    height: u32,
}

struct Bochs {
    mmio: Regs,
    vram: Regs,
    vram_size: usize,
    /// The mode the registers hold, (0, 0) before the first.
    mode: (u32, u32),
    scanout: Option<Scanout>,
}

static BOCHS: Mutex<Option<Bochs>> = Mutex::new(None);
static BOUND: AtomicBool = AtomicBool::new(false);
/// Each framebuffer's name; 0 is none.
static NEXT_FB: AtomicU32 = AtomicU32::new(1);

/// Linux bochs DRIVER_NAME, DRIVER_DESC, DRIVER_DATE and version.
static DRIVER: drm::Driver = drm::Driver::new(
    c"bochs-drm",
    c"bochs dispi vga interface (qemu stdvga)",
    c"20130925",
    (1, 0, 0),
    drm::DRIVER_MODESET | drm::DRIVER_GEM | drm::DRIVER_ATOMIC,
    Some(&drm::KmsFuncs::<BochsKms>::TABLE),
);
static CARD: drm::Device = drm::Device::new(&DRIVER);
static OUTPUT: drm::Output = drm::Output::new();
static FORMATS: [u32; 1] = [drm::FORMAT_XRGB8888];

impl Bochs {
    fn dispi_read(&self, index: u16) -> u16 {
        self.mmio.read16(DISPI_BASE + ((index as usize) << 1))
    }

    fn dispi_write(&self, index: u16, value: u16) {
        self.mmio.write16(DISPI_BASE + ((index as usize) << 1), value)
    }

    fn vga_write(&self, port: u16, value: u8) {
        self.mmio.write8(VGA_BASE + (port - VGA_ATT_W) as usize, value)
    }

    fn vga_read(&self, port: u16) -> u8 {
        self.mmio.read8(VGA_BASE + (port - VGA_ATT_W) as usize)
    }

    /// Linux bochs_hw_blank(): the attribute controller's index register
    /// turns the screen off or on.
    fn blank(&self, blank: bool) {
        self.vga_write(VGA_MIS_W, VGA_MIS_COLOR);
        // Reading input status 1 resets the attribute flip-flop to index.
        let _ = self.vga_read(VGA_IS1_RC);
        self.vga_write(VGA_ATT_W, if blank { 0 } else { VGA_AR_ENABLE_DISPLAY });
    }

    /// Linux bochs_hw_setmode(): `width` x `height` at 32 bpp, scanned out
    /// from VRAM offset 0.
    fn set_mode(&mut self, width: u32, height: u32) {
        let stride = (width * CPP) as usize;
        let virt_height = (self.vram_size / stride).min(u16::MAX as usize) as u16;
        self.dispi_write(DISPI_INDEX_ENABLE, 0);
        self.dispi_write(DISPI_INDEX_BPP, BPP);
        self.dispi_write(DISPI_INDEX_XRES, width as u16);
        self.dispi_write(DISPI_INDEX_YRES, height as u16);
        self.dispi_write(DISPI_INDEX_BANK, 0);
        self.dispi_write(DISPI_INDEX_VIRT_WIDTH, width as u16);
        self.dispi_write(DISPI_INDEX_VIRT_HEIGHT, virt_height);
        self.dispi_write(DISPI_INDEX_X_OFFSET, 0);
        self.dispi_write(DISPI_INDEX_Y_OFFSET, 0);
        self.dispi_write(DISPI_INDEX_ENABLE, DISPI_ENABLED | DISPI_LFB_ENABLED);
        self.mode = (width, height);
    }

    /// Copy `clip` (framebuffer coordinates) of `fb` where the scanout
    /// shows it, the part inside the scanout's source rectangle.
    fn copy(&self, fb: &drm::Framebuffer, s: &Scanout, clip: drm::Rect) -> Result {
        let x1 = (clip.x1 as u32).max(s.x);
        let y1 = (clip.y1 as u32).max(s.y);
        let x2 = (clip.x2 as u32).min(s.x + s.width).min(fb.width());
        let y2 = (clip.y2 as u32).min(s.y + s.height).min(fb.height());
        if x1 >= x2 || y1 >= y2 {
            return Ok(());
        }
        let pitch = (s.width * CPP) as usize;
        let at = (y1 - s.y) as usize * pitch + ((x1 - s.x) * CPP) as usize;
        let rect = drm::Rect { x1: x1 as u16, y1: y1 as u16, x2: x2 as u16, y2: y2 as u16 };
        fb.copy_to(&self.vram, at, pitch, rect)
    }
}

/// Read QEMU's EDID into `edid`: the base block and the extensions it
/// counts. Returns their length (Linux bochs_get_edid_block()).
fn read_edid(mmio: &Regs, edid: &mut [u8; VGA_BASE]) -> usize {
    for i in 0..EDID_LEN {
        edid[i] = mmio.read8(i);
    }
    let len = ((edid[EDID_EXTENSIONS] as usize + 1) * EDID_LEN).min(edid.len());
    for i in EDID_LEN..len {
        edid[i] = mmio.read8(i);
    }
    len
}

/// The preferred mode of an EDID 1.x base block: its first detailed timing.
fn edid_mode(edid: &[u8]) -> Option<(u32, u32)> {
    if edid[..8] != [0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00] {
        return None;
    }
    let d = &edid[54..72];
    if d[0] == 0 && d[1] == 0 {
        return None;
    }
    let width = d[2] as u32 | ((d[4] as u32 & 0xf0) << 4);
    let height = d[5] as u32 | ((d[7] as u32 & 0xf0) << 4);
    (width != 0 && height != 0).then_some((width, height))
}

/// The dispi device at PCI function `f`: map it, offer its mode and
/// publish the card. Only the first one is driven.
pub fn probe(f: pci::Function) -> Result {
    if BOUND.swap(true, Ordering::AcqRel) {
        return Err(ENOSPC);
    }
    let setup = || -> Result<Bochs> {
        // Without the MMIO BAR the registers are I/O ports, which only
        // the legacy VGA has; QEMU gives both models the BAR.
        let mmio = Regs::map(f.bar(MMIO_BAR).ok_or(ENODEV)?, MMIO_SIZE)?;
        f.enable();
        let mut dev = Bochs { mmio, vram: mmio, vram_size: 0, mode: (0, 0), scanout: None };
        let id = dev.dispi_read(DISPI_INDEX_ID);
        if id & 0xfff0 != DISPI_ID0 {
            return Err(ENODEV);
        }
        dev.vram_size = dev.dispi_read(DISPI_INDEX_VIDEO_MEMORY_64K) as usize * 64 * 1024;
        if dev.vram_size == 0 {
            return Err(ENODEV);
        }
        dev.vram = Regs::map_wc(f.bar(VRAM_BAR).ok_or(ENODEV)?, dev.vram_size)?;
        if f.read8(PCI_REVISION) >= QEXT_REVISION {
            let size = mmio.read32(QEXT_SIZE) as usize;
            if (QEXT_ENDIAN - QEXT_SIZE + 4..=MMIO_SIZE).contains(&size) {
                mmio.write32(QEXT_ENDIAN, QEXT_LITTLE_ENDIAN);
            }
        }
        let kib = dev.vram_size / 1024;
        klog::info(c"DRM", format_args!("bochs: dispi {id:#x}, {kib} KiB of VRAM"));
        Ok(dev)
    };
    let dev = match setup() {
        Ok(dev) => dev,
        Err(err) => {
            BOUND.store(false, Ordering::Release);
            return Err(err);
        }
    };
    let fits = |(w, h): (u32, u32)| (w * CPP) as usize * h as usize <= dev.vram_size;
    let mut edid = [0u8; VGA_BASE];
    let edid_len = read_edid(&dev.mmio, &mut edid);
    let (width, height) = edid_mode(&edid).filter(|&m| fits(m)).unwrap_or(DEFAULT_MODE);
    *BOCHS.lock() = Some(dev);
    CARD.set_parent(f.sysfs_device());
    CARD.add_output(&OUTPUT, &FORMATS, &[])?;
    OUTPUT.set_mode(width, height);
    // Without a good one /sys shows none.
    let _ = OUTPUT.set_edid(&edid[..edid_len]);
    CARD.register()?;
    klog::info(c"DRM", format_args!("bochs: /dev/dri/card{} {width}x{height}", CARD.index()));
    // Without fbdev emulation the card still works for KMS clients.
    let _ = CARD.client_setup();
    Ok(())
}

struct BochsKms;

impl drm::Kms for BochsKms {
    fn fb_create(fb: &drm::Framebuffer) -> Result {
        // The copy moves whole 32-bit pixels.
        if fb.pitch() % CPP != 0 || fb.offset() % CPP != 0 {
            return Err(EINVAL);
        }
        fb.set_driver_data(NEXT_FB.fetch_add(1, Ordering::Relaxed) as usize);
        Ok(())
    }

    fn fb_destroy(fb: &drm::Framebuffer) {
        let mut guard = BOCHS.lock();
        if let Some(dev) = guard.as_mut() {
            if dev.scanout.is_some_and(|s| s.fb == fb.driver_data()) {
                dev.scanout = None;
            }
        }
    }

    fn plane_update(plane: &drm::Plane) {
        let mut guard = BOCHS.lock();
        let Some(dev) = guard.as_mut() else {
            return;
        };
        let (Some(_), Some(fb)) = (plane.crtc_index(), plane.fb()) else {
            dev.scanout = None;
            dev.blank(true);
            return;
        };
        let (x, y, width, height) = plane.src();
        if width == 0 || height == 0 || (width * CPP) as usize * height as usize > dev.vram_size {
            klog::error(c"DRM", format_args!("bochs: no room for {width}x{height}"));
            return;
        }
        if dev.mode != (width, height) {
            dev.set_mode(width, height);
        }
        let s = Scanout { fb: fb.driver_data(), x, y, width, height };
        dev.scanout = Some(s);
        let (x2, y2) = ((x + width) as u16, (y + height) as u16);
        let all = drm::Rect { x1: x as u16, y1: y as u16, x2, y2 };
        if dev.copy(&fb, &s, all).is_err() {
            klog::error(c"DRM", format_args!("bochs: scanout copy failed"));
        }
        dev.blank(false);
    }

    fn fb_dirty(fb: &drm::Framebuffer, clips: &[drm::Rect]) {
        let guard = BOCHS.lock();
        let Some(dev) = guard.as_ref() else {
            return;
        };
        let Some(s) = dev.scanout.filter(|s| s.fb == fb.driver_data()) else {
            return;
        };
        let whole = [drm::Rect { x1: 0, y1: 0, x2: fb.width() as u16, y2: fb.height() as u16 }];
        let clips = if clips.is_empty() { &whole[..] } else { clips };
        for &clip in clips {
            if dev.copy(fb, &s, clip).is_err() {
                klog::error(c"DRM", format_args!("bochs: flush failed"));
                return;
            }
        }
    }
}
