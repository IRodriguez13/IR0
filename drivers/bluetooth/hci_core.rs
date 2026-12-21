// SPDX-License-Identifier: GPL-3.0-only
//! HCI command and event handling.

use crate::clock;
use crate::klog;
use crate::mem;
use crate::errno;

const MAX_DEV: usize = 32;
const INQUIRY_REC: usize = 13;
const INQUIRY_RSSI_REC: usize = 14;

const OP_RESET: u16 = 0x0c03;
const OP_READ_BD_ADDR: u16 = 0x1009;
const OP_SET_EVENT_MASK: u16 = 0x0c01;
const OP_INQUIRY: u16 = 0x0401;
const OP_INQUIRY_CANCEL: u16 = 0x0402;

const EV_INQUIRY_COMPLETE: u8 = 0x01;
const EV_INQUIRY_RESULT: u8 = 0x02;
const EV_COMMAND_COMPLETE: u8 = 0x0e;
const EV_INQUIRY_RSSI: u8 = 0x22;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct bluetooth_device {
    pub bd_addr: [u8; 6],
    pub name: [u8; 248],
    pub device_class: [u8; 3],
    pub rssi: i8,
    pub discovered: bool,
    pub last_seen: u32,
}

#[repr(C)]
pub struct hci_device {
    pub bd_addr: [u8; 6],
    pub initialized: bool,
    pub scanning: bool,
}

const EMPTY_DEV: bluetooth_device = bluetooth_device {
    bd_addr: [0; 6],
    name: [0; 248],
    device_class: [0; 3],
    rssi: 0,
    discovered: false,
    last_seen: 0,
};

static HCI: crate::raw::Slot<*mut hci_device> = crate::raw::Slot::new(core::ptr::null_mut());
static DEVICES: crate::raw::Slot<[bluetooth_device; MAX_DEV]> = crate::raw::Slot::new([EMPTY_DEV; MAX_DEV]);
static NDEV: crate::raw::Slot<i32> = crate::raw::Slot::new(0);

fn uart_init() -> i32 {
    crate::hci_uart::hci_uart_init(0x3f8)
}
fn uart_send(cmd: &[u8]) -> i32 {
    crate::hci_uart::hci_uart_send_command(cmd.as_ptr(), cmd.len())
}
fn uart_recv(buf: &mut [u8]) -> i32 {
    crate::hci_uart::hci_uart_receive_event(buf.as_mut_ptr(), buf.len())
}
fn uart_ready() -> bool {
    crate::hci_uart::hci_uart_is_data_available()
}

fn hci() -> Option<&'static mut hci_device> {
    crate::raw::obj_mut(*HCI.get())
}

fn ingest(rec: &[u8], rssi: i8) {
    if rec.len() < 6 {
        return;
    }
    {
        let n = *NDEV.get();
        let mut i = 0;
        while i < n {
            let devices = DEVICES.get_mut();
            if devices[i as usize].bd_addr == rec[..6] {
                devices[i as usize].last_seen = clock::uptime_ms();
                if rec.len() >= 11 {
                    devices[i as usize].device_class.copy_from_slice(&rec[8..11]);
                }
                if rec.len() >= INQUIRY_RSSI_REC {
                    devices[i as usize].rssi = rssi;
                }
                return;
            }
            i += 1;
        }
        if (n as usize) < MAX_DEV {
            let d = &mut DEVICES.get_mut()[n as usize];
            *d = bluetooth_device {
                bd_addr: [0; 6],
                name: [0; 248],
                device_class: [0; 3],
                rssi: 0,
                discovered: true,
                last_seen: clock::uptime_ms(),
            };
            d.bd_addr.copy_from_slice(&rec[..6]);
            if rec.len() >= 11 {
                d.device_class.copy_from_slice(&rec[8..11]);
            }
            d.rssi = rssi;
            *NDEV.get_mut() = n + 1;
        }
    }
}

fn handle(code: u8, params: &[u8]) {
    let Some(dev) = hci() else {
        return;
    };
    if code == EV_INQUIRY_COMPLETE {
        dev.scanning = false;
        klog::info(c"BLUETOOTH", c"Inquiry complete");
    } else if code == EV_INQUIRY_RESULT || code == EV_INQUIRY_RSSI {
        if params.is_empty() {
            return;
        }
        let n = params[0] as usize;
        let rec_len = if code == EV_INQUIRY_RSSI {
            INQUIRY_RSSI_REC
        } else {
            INQUIRY_REC
        };
        let mut i = 0;
        let mut off = 1;
        while i < n {
            if off + rec_len > params.len() {
                break;
            }
            let rssi = if code == EV_INQUIRY_RSSI {
                params[off + 13] as i8
            } else {
                0
            };
            ingest(&params[off..off + rec_len], rssi);
            off += rec_len;
            i += 1;
        }
    }
}

fn build(opcode: u16, params: &[u8], buf: &mut [u8]) -> i32 {
    if buf.len() < 3 + params.len() {
        return -errno::EINVAL;
    }
    buf[0] = (opcode & 0xff) as u8;
    buf[1] = (opcode >> 8) as u8;
    buf[2] = params.len() as u8;
    buf[3..3 + params.len()].copy_from_slice(params);
    (3 + params.len()) as i32
}

fn wait_complete(opcode: u16, timeout_ms: u32, status: &mut u8) -> i32 {
    let start = clock::uptime_ms();
    let mut iterations = 0u32;
    loop {
        if timeout_ms > 0 && clock::uptime_ms().wrapping_sub(start) >= timeout_ms {
            return -errno::ETIMEDOUT;
        }
        iterations += 1;
        let limit = if timeout_ms > 0 { timeout_ms * 2 } else { 10000 };
        if iterations > limit {
            return -errno::ETIMEDOUT;
        }
        if !uart_ready() {
            continue;
        }
        let mut event = [0u8; 256];
        let ret = uart_recv(&mut event);
        if ret < 0 {
            return ret;
        }
        if ret == 0 {
            continue;
        }
        if (ret as usize) < 2 {
            continue;
        }
        let code = event[0];
        let plen = event[1] as usize;
        if (ret as usize) < 2 + plen {
            continue;
        }
        let params = &event[2..2 + plen];
        if code == EV_COMMAND_COMPLETE && plen >= 3 {
            let rsp = params[1] as u16 | ((params[2] as u16) << 8);
            if rsp == opcode {
                *status = if plen >= 4 { params[3] } else { 0xff };
                return 0;
            }
        }
        handle(code, params);
    }
}

fn set_event_mask() -> i32 {
    let mask = [0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x1f];
    let mut cmd = [0u8; 11];
    let len = build(OP_SET_EVENT_MASK, &mask, &mut cmd);
    if len < 0 {
        return len;
    }
    let ret = uart_send(&cmd[..len as usize]);
    if ret < 0 {
        return ret;
    }
    let mut status = 0;
    let ret = wait_complete(OP_SET_EVENT_MASK, 5000, &mut status);
    if ret < 0 {
        return ret;
    }
    if status != 0 {
        return -errno::EIO;
    }
    0
}

#[no_mangle]
pub extern "C" fn hci_core_init() -> i32 {
    if hci().is_some() {
        return 0;
    }
    let ret = uart_init();
    if ret < 0 {
        return ret;
    }
    let p = mem::kmalloc(core::mem::size_of::<hci_device>()) as *mut hci_device;
    if p.is_null() {
        return -errno::ENOMEM;
    }
    crate::raw::zero(p);
    *HCI.get_mut() = p;
    *NDEV.get_mut() = 0;
    0
}

#[no_mangle]
pub extern "C" fn hci_reset() -> i32 {
    if hci().is_none() {
        return -errno::ENODEV;
    }
    let mut cmd = [0u8; 3];
    let len = build(OP_RESET, &[], &mut cmd);
    if len < 0 {
        return len;
    }
    klog::info(c"BLUETOOTH", c"HCI Reset command sent");
    let ret = uart_send(&cmd[..len as usize]);
    if ret < 0 {
        return ret;
    }
    let mut status = 0xff;
    let ret = wait_complete(OP_RESET, 100, &mut status);
    if ret < 0 {
        klog::info(c"BLUETOOTH", c"HCI Reset: no reply (timeout or no hardware)");
        return ret;
    }
    if status != 0 {
        klog::info(c"BLUETOOTH", c"HCI Reset failed (controller status)");
        return -errno::EIO;
    }
    klog::info(c"BLUETOOTH", c"HCI Reset complete");
    let ret = set_event_mask();
    if ret < 0 {
        return ret;
    }
    let mut addr = [0u8; 6];
    if hci_read_bd_addr(addr.as_mut_ptr()) == 0 {
        if let Some(dev) = hci() {
            dev.bd_addr = addr;
        }
    }
    if let Some(dev) = hci() {
        dev.initialized = true;
    }
    0
}

#[no_mangle]
pub extern "C" fn hci_read_bd_addr(addr: *mut u8) -> i32 {
    if hci().is_none() || addr.is_null() {
        return -errno::EINVAL;
    }
    let mut cmd = [0u8; 3];
    let len = build(OP_READ_BD_ADDR, &[], &mut cmd);
    if len < 0 {
        return len;
    }
    let ret = uart_send(&cmd[..len as usize]);
    if ret < 0 {
        return ret;
    }
    let start = clock::uptime_ms();
    while clock::uptime_ms().wrapping_sub(start) < 5000 {
        if !uart_ready() {
            continue;
        }
        let mut event = [0u8; 256];
        let n = uart_recv(&mut event);
        if n >= 12 && event[0] == EV_COMMAND_COMPLETE {
            let op = event[3] as u16 | ((event[4] as u16) << 8);
            if op == OP_READ_BD_ADDR && event[5] == 0 {
                crate::raw::copy_to(addr, &event[6..12]);
                return 0;
            }
        }
    }
    crate::raw::copy_to(addr, &[0; 6]);
    -errno::ETIMEDOUT
}

#[no_mangle]
pub extern "C" fn hci_inquiry(mut duration: u8, num_responses: u8) -> i32 {
    let Some(dev) = hci() else {
        return -errno::ENODEV;
    };
    if dev.scanning {
        return -errno::EBUSY;
    }
    if duration == 0 || duration > 61 {
        duration = 8;
    }
    let params = [0x33, 0x8b, 0x9e, duration, num_responses];
    let mut cmd = [0u8; 8];
    let len = build(OP_INQUIRY, &params, &mut cmd);
    if len < 0 {
        return len;
    }
    let ret = uart_send(&cmd[..len as usize]);
    if ret < 0 {
        return ret;
    }
    dev.scanning = true;
    hci_process_events();
    0
}

#[no_mangle]
pub extern "C" fn hci_inquiry_cancel() -> i32 {
    let Some(dev) = hci() else {
        return -errno::ENODEV;
    };
    if !dev.scanning {
        return 0;
    }
    let mut cmd = [0u8; 3];
    let len = build(OP_INQUIRY_CANCEL, &[], &mut cmd);
    if len < 0 {
        return len;
    }
    let ret = uart_send(&cmd[..len as usize]);
    if ret < 0 {
        return ret;
    }
    let mut status = 0;
    let ret = wait_complete(OP_INQUIRY_CANCEL, 5000, &mut status);
    if ret < 0 {
        return ret;
    }
    if status != 0 {
        return -errno::EIO;
    }
    if let Some(dev) = hci() {
        dev.scanning = false;
    }
    klog::info(c"BLUETOOTH", c"Inquiry cancelled");
    0
}

#[no_mangle]
pub extern "C" fn hci_get_discovered_devices(devices: *mut bluetooth_device, max: i32) -> i32 {
    if devices.is_null() || max <= 0 {
        return -errno::EINVAL;
    }
    let n = *NDEV.get();
    let count = if n < max { n } else { max };
    let mut i = 0;
    while i < count {
        let src = DEVICES.get()[i as usize];
        if let Some(dst) = crate::raw::obj_mut(crate::raw::ptr_add(devices, i as usize)) {
            *dst = src;
        }
        i += 1;
    }
    count
}

#[no_mangle]
pub extern "C" fn hci_discovered_count() -> i32 {
    *NDEV.get()
}

#[no_mangle]
pub extern "C" fn hci_get_device() -> *mut hci_device {
    *HCI.get()
}

#[no_mangle]
pub extern "C" fn hci_process_events() -> i32 {
    if hci().is_none() {
        return 0;
    }
    let mut n = 0;
    while uart_ready() {
        let mut event = [0u8; 256];
        let ret = uart_recv(&mut event);
        if ret <= 0 {
            break;
        }
        if (ret as usize) < 2 {
            continue;
        }
        let plen = event[1] as usize;
        if (ret as usize) < 2 + plen {
            continue;
        }
        n += 1;
        handle(event[0], &event[2..2 + plen]);
    }
    n
}

#[no_mangle]
pub extern "C" fn hci_clear_discovered_devices() -> i32 {
    *DEVICES.get_mut() = [EMPTY_DEV; MAX_DEV];
    *NDEV.get_mut() = 0;
    0
}
