// SPDX-License-Identifier: GPL-3.0-only
//! USB host: PCI discovery, then one xHCI device descriptor.

use crate::clock;
use crate::klog;
use crate::mem;
use crate::mmio;
use crate::pci;
use crate::raw::Slot;
use crate::errno;

const MAX_HC: usize = 24;
const RING: usize = 64;
const TRB: usize = 16;

const TRB_LINK: u32 = 6;
const TRB_ENABLE_SLOT: u32 = 9;
const TRB_ADDRESS_DEV: u32 = 11;
const TRB_SETUP: u32 = 2;
const TRB_DATA: u32 = 3;
const TRB_STATUS: u32 = 4;
const TRB_CMD_COMP: u32 = 33;
const TRB_XFER: u32 = 32;

#[derive(Clone, Copy)]
struct Hc {
    bus: u16,
    slot: u8,
    func: u8,
    vendor: u16,
    device: u16,
    prog_if: u8,
    bar0: u32,
}

static HCS: Slot<[Hc; MAX_HC]> = Slot::new([Hc {
    bus: 0,
    slot: 0,
    func: 0,
    vendor: 0,
    device: 0,
    prog_if: 0,
    bar0: 0,
}; MAX_HC]);
static COUNT: Slot<i32> = Slot::new(0);
static ENUMERATED: Slot<i32> = Slot::new(0);
static DESC: Slot<[u8; 18]> = Slot::new([0; 18]);
static PORT: Slot<u32> = Slot::new(0);

struct Rings {
    dcbaa: *mut u8,
    cmd: *mut u8,
    evt: *mut u8,
    erst: *mut u8,
    input: *mut u8,
    output: *mut u8,
    ep0: *mut u8,
    data: *mut u8,
    cmd_i: usize,
    cmd_cycle: u32,
    evt_i: usize,
    evt_cycle: u32,
    ep_i: usize,
    ep_cycle: u32,
    csz: usize,
}

fn scan() -> i32 {
    *COUNT.get_mut() = 0;
    let mut bus = 0u16;
    while bus < 256 {
        let mut slot = 0u8;
        while slot < 32 {
            let mut func = 0u8;
            while func < 8 {
                let id = pci::config_read(bus as u8, slot, func, 0x00);
                if id != 0xffff_ffff && id != 0 {
                    let class_rev = pci::config_read(bus as u8, slot, func, 0x08);
                    let class = ((class_rev >> 24) & 0xff) as u8;
                    let subclass = ((class_rev >> 16) & 0xff) as u8;
                    if class == 0x0c && subclass == 0x03 {
                        let bar0 = pci::config_read(bus as u8, slot, func, 0x10);
                        let n = *COUNT.get();
                        if (n as usize) < MAX_HC {
                            HCS.get_mut()[n as usize] = Hc {
                                bus,
                                slot,
                                func,
                                vendor: (id & 0xffff) as u16,
                                device: ((id >> 16) & 0xffff) as u16,
                                prog_if: ((class_rev >> 8) & 0xff) as u8,
                                bar0,
                            };
                            *COUNT.get_mut() = n + 1;
                        }
                    }
                }
                func += 1;
            }
            slot += 1;
        }
        bus += 1;
    }
    *COUNT.get()
}

fn alloc_ring(bytes: usize) -> *mut u8 {
    mem::kmalloc(bytes + 64)
}

fn aligned(p: *mut u8) -> *mut u8 {
    let a = (p as usize + 63) & !63;
    a as *mut u8
}

fn store32(p: *mut u8, off: usize, v: u32) {
    let b = v.to_le_bytes();
    crate::raw::copy_to(crate::raw::ptr_add(p, off), &b);
}

fn load32(p: *mut u8, off: usize) -> u32 {
    let s = crate::raw::bytes(p, off + 4);
    u32::from_le_bytes([s[off], s[off + 1], s[off + 2], s[off + 3]])
}

fn trb(ring: *mut u8, i: usize, p0: u32, p1: u32, status: u32, control: u32) {
    let off = i * TRB;
    store32(ring, off, p0);
    store32(ring, off + 4, p1);
    store32(ring, off + 8, status);
    store32(ring, off + 12, control);
}

fn wait_ms(start: u32, limit: u32) -> bool {
    clock::uptime_ms().wrapping_sub(start) < limit
}

fn poll_event(base: *mut u8, op: usize, rt: usize, rings: &mut Rings) -> Option<(u32, u32, u32)> {
    let start = clock::uptime_ms();
    while wait_ms(start, 500) {
        let ctrl = load32(rings.evt, rings.evt_i * TRB + 12);
        if (ctrl & 1) == rings.evt_cycle {
            let st = load32(rings.evt, rings.evt_i * TRB + 8);
            let kind = (ctrl >> 10) & 0x3f;
            rings.evt_i += 1;
            if rings.evt_i == RING {
                rings.evt_i = 0;
                rings.evt_cycle ^= 1;
            }
            let erdp = mmio::virt_to_phys(crate::raw::ptr_add(rings.evt, rings.evt_i * TRB));
            mmio::write64(base, rt + 0x38, erdp | (1 << 3));
            let _ = op;
            return Some((kind, st, ctrl));
        }
    }
    None
}

fn cmd(base: *mut u8, db: usize, op: usize, rt: usize, rings: &mut Rings, p0: u32, p1: u32, control: u32) -> Option<u32> {
    trb(rings.cmd, rings.cmd_i, p0, p1, 0, control | rings.cmd_cycle);
    rings.cmd_i += 1;
    if rings.cmd_i == RING - 1 {
        let link = mmio::virt_to_phys(rings.cmd);
        trb(
            rings.cmd,
            RING - 1,
            link as u32,
            (link >> 32) as u32,
            0,
            (TRB_LINK << 10) | (1 << 1) | rings.cmd_cycle,
        );
        rings.cmd_i = 0;
        rings.cmd_cycle ^= 1;
    }
    mmio::write32(base, db, 0);
    loop {
        let ev = poll_event(base, op, rt, rings)?;
        if ev.0 != TRB_CMD_COMP {
            continue;
        }
        let code = (ev.1 >> 24) & 0xff;
        if code != 1 {
            return None;
        }
        return Some((ev.2 >> 24) & 0xff);
    }
}

fn xhci_descriptor(hc: Hc) -> bool {
    if hc.bar0 & 1 != 0 {
        return false;
    }
    let mut bar = (hc.bar0 & !0xf) as u64;
    if hc.bar0 & 0x4 != 0 {
        let hi = pci::config_read(hc.bus as u8, hc.slot, hc.func, 0x14);
        bar |= (hi as u64) << 32;
    }
    if bar == 0 {
        return false;
    }
    let cmdsts = pci::config_read(hc.bus as u8, hc.slot, hc.func, 0x04);
    pci::config_write(hc.bus as u8, hc.slot, hc.func, 0x04, cmdsts | 0x6);

    let base = mmio::map(bar, 0x10000);
    if base.is_null() {
        return false;
    }
    let caplen = mmio::read8(base, 0) as usize;
    let hcs1 = mmio::read32(base, 0x04);
    let hcc = mmio::read32(base, 0x10);
    let dboff = (mmio::read32(base, 0x14) & !0x3) as usize;
    let rtsoff = (mmio::read32(base, 0x18) & !0x1f) as usize;
    let max_ports = ((hcs1 >> 24) & 0xff) as usize;
    let csz = if hcc & (1 << 2) != 0 { 64 } else { 32 };
    let op = caplen;

    let mut usbcmd = mmio::read32(base, op);
    mmio::write32(base, op, usbcmd & !1);
    let start = clock::uptime_ms();
    while wait_ms(start, 200) {
        if mmio::read32(base, op + 4) & 1 != 0 {
            break;
        }
    }
    mmio::write32(base, op, mmio::read32(base, op) | (1 << 1));
    let start = clock::uptime_ms();
    while wait_ms(start, 500) {
        if mmio::read32(base, op) & (1 << 1) == 0 && mmio::read32(base, op + 4) & (1 << 11) == 0 {
            break;
        }
    }

    let mut rings = Rings {
        dcbaa: aligned(alloc_ring(256 * 8)),
        cmd: aligned(alloc_ring(RING * TRB)),
        evt: aligned(alloc_ring(RING * TRB)),
        erst: aligned(alloc_ring(64)),
        input: aligned(alloc_ring(csz * 33)),
        output: aligned(alloc_ring(csz * 32)),
        ep0: aligned(alloc_ring(RING * TRB)),
        data: aligned(alloc_ring(64)),
        cmd_i: 0,
        cmd_cycle: 1,
        evt_i: 0,
        evt_cycle: 1,
        ep_i: 0,
        ep_cycle: 1,
        csz,
    };
    if rings.dcbaa.is_null() || rings.cmd.is_null() || rings.evt.is_null() {
        return false;
    }
    crate::raw::zero_bytes(rings.dcbaa, 256 * 8);
    crate::raw::zero_bytes(rings.cmd, RING * TRB);
    crate::raw::zero_bytes(rings.evt, RING * TRB);
    crate::raw::zero_bytes(rings.erst, 16);
    crate::raw::zero_bytes(rings.input, csz * 33);
    crate::raw::zero_bytes(rings.output, csz * 32);
    crate::raw::zero_bytes(rings.ep0, RING * TRB);

    let cmd_phys = mmio::virt_to_phys(rings.cmd);
    trb(
        rings.cmd,
        RING - 1,
        cmd_phys as u32,
        (cmd_phys >> 32) as u32,
        0,
        (TRB_LINK << 10) | (1 << 1) | 1,
    );
    let evt_phys = mmio::virt_to_phys(rings.evt);
    store32(rings.erst, 0, evt_phys as u32);
    store32(rings.erst, 4, (evt_phys >> 32) as u32);
    store32(rings.erst, 8, RING as u32);

    mmio::write32(base, op + 0x38, 1);
    mmio::write64(base, op + 0x30, mmio::virt_to_phys(rings.dcbaa));
    mmio::write64(base, op + 0x18, cmd_phys | 1);
    mmio::write32(base, rtsoff + 0x28, 1);
    mmio::write64(base, rtsoff + 0x30, mmio::virt_to_phys(rings.erst));
    mmio::write64(base, rtsoff + 0x38, evt_phys);
    usbcmd = mmio::read32(base, op);
    mmio::write32(base, op, usbcmd | 1);

    let mut port = 0usize;
    let mut speed = 0u32;
    let mut found = false;
    let mut p = 1usize;
    while p <= max_ports && p <= 16 {
        let portsc = mmio::read32(base, op + 0x400 + (p - 1) * 0x10);
        if portsc & 1 != 0 {
            mmio::write32(base, op + 0x400 + (p - 1) * 0x10, (portsc & !(1 << 1)) | (1 << 4));
            let start = clock::uptime_ms();
            while wait_ms(start, 200) {
                let now = mmio::read32(base, op + 0x400 + (p - 1) * 0x10);
                if now & (1 << 21) != 0 {
                    mmio::write32(base, op + 0x400 + (p - 1) * 0x10, now | (1 << 21));
                    speed = (now >> 10) & 0xf;
                    port = p;
                    found = true;
                    break;
                }
            }
            if found {
                break;
            }
        }
        p += 1;
    }
    if !found {
        klog::info(c"USB", c"xHCI: no connected port");
        return false;
    }

    let slot = match cmd(base, dboff, op, rtsoff, &mut rings, 0, 0, TRB_ENABLE_SLOT << 10) {
        Some(s) if s != 0 => s,
        _ => {
            klog::info(c"USB", c"xHCI: Enable Slot failed");
            return false;
        }
    };

    let ctx = rings.csz;
    crate::raw::zero_bytes(rings.input, ctx * 33);
    store32(rings.input, ctx, (1 << 27) | (speed << 20));
    store32(rings.input, ctx + 4, (port as u32) << 16);
    let ep0 = ctx * 2;
    let mps = 8u32;
    store32(rings.input, ep0 + 4, (3 << 1) | (4 << 3) | (mps << 16));
    let ep_phys = mmio::virt_to_phys(rings.ep0);
    store32(rings.input, ep0 + 8, (ep_phys as u32) | 1);
    store32(rings.input, ep0 + 12, (ep_phys >> 32) as u32);
    store32(rings.input, ep0 + 16, 8);
    store32(rings.input, 4, 0x3);

    store64_dcbaa(rings.dcbaa, slot as usize, mmio::virt_to_phys(rings.output));
    let in_phys = mmio::virt_to_phys(rings.input);
    if cmd(
        base,
        dboff,
        op,
        rtsoff,
        &mut rings,
        in_phys as u32,
        (in_phys >> 32) as u32,
        (TRB_ADDRESS_DEV << 10) | (slot << 24),
    )
    .is_none()
    {
        klog::info(c"USB", c"xHCI: Address Device failed");
        return false;
    }

    // GET_DESCRIPTOR(Device), 18 bytes, on EP0 of the addressed slot.
    let setup: u64 = 0x80 | (0x06 << 8) | (0x0100 << 16) | (18u64 << 48);
    trb(
        rings.ep0,
        rings.ep_i,
        setup as u32,
        (setup >> 32) as u32,
        8,
        (TRB_SETUP << 10) | (1 << 6) | (3 << 16) | rings.ep_cycle,
    );
    rings.ep_i += 1;
    let data_phys = mmio::virt_to_phys(rings.data);
    trb(
        rings.ep0,
        rings.ep_i,
        data_phys as u32,
        (data_phys >> 32) as u32,
        18,
        (TRB_DATA << 10) | (1 << 16) | (1 << 2) | rings.ep_cycle,
    );
    rings.ep_i += 1;
    trb(
        rings.ep0,
        rings.ep_i,
        0,
        0,
        0,
        (TRB_STATUS << 10) | (1 << 5) | rings.ep_cycle,
    );
    rings.ep_i += 1;
    mmio::write32(base, dboff + (slot as usize) * 4, 1);
    let mut ev = match poll_event(base, op, rtsoff, &mut rings) {
        Some(e) => e,
        None => return false,
    };
    while ev.0 != TRB_XFER {
        ev = match poll_event(base, op, rtsoff, &mut rings) {
            Some(e) => e,
            None => return false,
        };
    }
    let code = (ev.1 >> 24) & 0xff;
    if code != 1 && code != 13 {
        return false;
    }
    let got = crate::raw::bytes(rings.data, 18);
    if got[0] < 18 || got[1] != 1 {
        klog::info(c"USB", c"xHCI: device descriptor missing");
        return false;
    }
    let mut i = 0;
    while i < 18 {
        DESC.get_mut()[i] = got[i];
        i += 1;
    }
    *PORT.get_mut() = port as u32;
    true
}

fn store64_dcbaa(dcbaa: *mut u8, slot: usize, phys: u64) {
    store32(dcbaa, slot * 8, phys as u32);
    store32(dcbaa, slot * 8 + 4, (phys >> 32) as u32);
}

fn enumerate() {
    *ENUMERATED.get_mut() = 0;
    let n = *COUNT.get();
    let mut i = 0;
    while i < n {
        let hc = HCS.get()[i as usize];
        if hc.prog_if == 0x30 && xhci_descriptor(hc) {
            *ENUMERATED.get_mut() = 1;
            return;
        }
        i += 1;
    }
}

fn show_hex4(buf: *mut u8, len: usize, value: u16) -> i32 {
    if buf.is_null() || len == 0 {
        return -errno::EINVAL;
    }
    let n = klog::snprintf_u(
        crate::raw::bytes_mut(buf, len),
        c"%04x\n",
        [value as u64, 0, 0, 0, 0, 0, 0],
    );
    if n < 0 || n as usize >= len {
        return -errno::ENOMEM;
    }
    n
}

fn show_dec(buf: *mut u8, len: usize, value: u32) -> i32 {
    if buf.is_null() || len == 0 {
        return -errno::EINVAL;
    }
    let n = klog::snprintf_u(
        crate::raw::bytes_mut(buf, len),
        c"%u\n",
        [value as u64, 0, 0, 0, 0, 0, 0],
    );
    if n < 0 || n as usize >= len {
        return -errno::ENOMEM;
    }
    n
}

#[no_mangle]
pub extern "C" fn ir0_usb_host_init() -> i32 {
    let count = scan();
    enumerate();
    let mut buf = [0u8; 80];
    let n = klog::snprintf_u(
        &mut buf,
        c"Host init: %u controller(s), device enumerated=%u",
        [count as u64, *ENUMERATED.get() as u64, 0, 0, 0, 0, 0],
    );
    if n > 0 {
        if let Ok(msg) = core::ffi::CStr::from_bytes_until_nul(&buf) {
            klog::info(c"USB", msg);
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn ir0_usb_host_controller_count() -> i32 {
    *COUNT.get()
}

#[no_mangle]
pub extern "C" fn ir0_usb_host_describe(idx: i32, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -errno::EINVAL;
    }
    let count = *COUNT.get();
    if idx < 0 || idx >= count {
        return -errno::ENODEV;
    }
    let hc = HCS.get()[idx as usize];
    let n = klog::snprintf_u(
        crate::raw::bytes_mut(buf, len),
        c"%u:%u.%u %x:%x prog_if=0x%x BAR0=0x%x\n",
        [
            hc.bus as u64,
            hc.slot as u64,
            hc.func as u64,
            hc.vendor as u64,
            hc.device as u64,
            hc.prog_if as u64,
            hc.bar0 as u64,
        ],
    );
    if n < 0 || n as usize >= len {
        return -errno::ENOMEM;
    }
    0
}

#[no_mangle]
pub extern "C" fn ir0_usb_device_enumerated() -> i32 {
    *ENUMERATED.get()
}

#[no_mangle]
pub extern "C" fn ir0_usb_topology_name(buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 || *ENUMERATED.get() == 0 {
        return -errno::ENODEV;
    }
    let n = klog::snprintf_u(
        crate::raw::bytes_mut(buf, len),
        c"1-%u",
        [*PORT.get() as u64, 0, 0, 0, 0, 0, 0],
    );
    if n < 0 || n as usize >= len {
        return -errno::ENOMEM;
    }
    n
}

#[no_mangle]
pub extern "C" fn ir0_usb_sysfs_id_vendor(buf: *mut u8, len: usize) -> i32 {
    if *ENUMERATED.get() == 0 {
        return -errno::ENODEV;
    }
    let d = DESC.get();
    show_hex4(buf, len, u16::from_le_bytes([d[8], d[9]]))
}

#[no_mangle]
pub extern "C" fn ir0_usb_sysfs_id_product(buf: *mut u8, len: usize) -> i32 {
    if *ENUMERATED.get() == 0 {
        return -errno::ENODEV;
    }
    let d = DESC.get();
    show_hex4(buf, len, u16::from_le_bytes([d[10], d[11]]))
}

#[no_mangle]
pub extern "C" fn ir0_usb_sysfs_busnum(buf: *mut u8, len: usize) -> i32 {
    if *ENUMERATED.get() == 0 {
        return -errno::ENODEV;
    }
    show_dec(buf, len, 1)
}

#[no_mangle]
pub extern "C" fn ir0_usb_sysfs_devnum(buf: *mut u8, len: usize) -> i32 {
    if *ENUMERATED.get() == 0 {
        return -errno::ENODEV;
    }
    show_dec(buf, len, 1)
}

#[no_mangle]
pub extern "C" fn ir0_usb_device_descriptor(buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len < 18 || *ENUMERATED.get() == 0 {
        return -errno::ENODEV;
    }
    crate::raw::copy_to(buf, DESC.get());
    18
}
