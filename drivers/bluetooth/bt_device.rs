// SPDX-License-Identifier: GPL-3.0-only
//! Bluetooth device manager and the text commands of /dev/bluetooth/hci0.

use crate::clock;
use crate::hci_core;
use crate::klog;
use crate::mem;
use crate::errno;

struct Manager {
    scan_active: i32,
    scan_start: u32,
}

static MANAGER: crate::raw::Slot<*mut Manager> = crate::raw::Slot::new(core::ptr::null_mut());
static OPENS: crate::raw::Slot<i32> = crate::raw::Slot::new(0);

fn manager() -> Option<&'static mut Manager> {
    crate::raw::obj_mut(*MANAGER.get())
}

#[no_mangle]
pub extern "C" fn bt_device_init() -> i32 {
    if manager().is_some() {
        return 0;
    }
    let ret = hci_core::hci_core_init();
    if ret < 0 {
        return ret;
    }
    let p = mem::kmalloc(core::mem::size_of::<Manager>()) as *mut Manager;
    if p.is_null() {
        return -errno::ENOMEM;
    }
    if let Some(m) = crate::raw::obj_mut(p) {
        m.scan_active = 0;
        m.scan_start = 0;
    }
    *MANAGER.get_mut() = p;
    0
}

#[no_mangle]
pub extern "C" fn bt_device_cleanup() {
    if let Some(m) = manager() {
        if m.scan_active != 0 {
            hci_core::hci_inquiry_cancel();
        }
        mem::kfree(*MANAGER.get() as *mut u8);
        *MANAGER.get_mut() = core::ptr::null_mut();
    }
}

#[no_mangle]
pub extern "C" fn bt_scan_state_sync() {
    let Some(m) = manager() else {
        return;
    };
    let dev = hci_core::hci_get_device();
    if dev.is_null() {
        return;
    }
    if let Some(h) = crate::raw::obj_mut(dev) {
        if m.scan_active != 0 && !h.scanning {
            m.scan_active = 0;
        }
    }
}

#[no_mangle]
pub extern "C" fn bt_hci_open() -> i32 {
    if manager().is_none() {
        let ret = bt_device_init();
        if ret < 0 {
            return ret;
        }
    }
    let opens = *OPENS.get();
    if opens > 0 {
        *OPENS.get_mut() = opens + 1;
        return 0;
    }
    *OPENS.get_mut() = opens + 1;
    let dev = hci_core::hci_get_device();
    let ready = crate::raw::obj_mut(dev).map(|h| h.initialized).unwrap_or(false);
    if !ready {
        hci_core::hci_reset();
    }
    0
}

#[no_mangle]
pub extern "C" fn bt_hci_is_open() -> bool {
    *OPENS.get() > 0
}

#[no_mangle]
pub extern "C" fn bt_hci_close() -> i32 {
    let opens = *OPENS.get() - 1;
    *OPENS.get_mut() = opens;
    if opens > 0 {
        return 0;
    }
    if let Some(m) = manager() {
        if m.scan_active != 0 {
            hci_core::hci_inquiry_cancel();
            m.scan_active = 0;
        }
    }
    0
}

fn process_if_open() {
    if bt_hci_is_open() {
        hci_core::hci_process_events();
    }
}

#[no_mangle]
pub extern "C" fn bt_hci_read(buffer: *mut u8, count: usize) -> i32 {
    if buffer.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    process_if_open();
    if count < 64 {
        return -errno::EINVAL;
    }
    let buf = crate::raw::bytes_mut(buffer, count);
    let mut off = 0usize;
    if let Some(m) = manager() {
        let n = if m.scan_active != 0 {
            let elapsed = clock::uptime_ms().wrapping_sub(m.scan_start);
            klog::snprintf_u(
                &mut buf[off..],
                c"HCI Status: Scanning (elapsed: %u ms)\n",
                [elapsed as u64, 0, 0, 0, 0, 0, 0],
            )
        } else {
            klog::snprintf_u(
                &mut buf[off..],
                c"HCI Status: Ready\n",
                [0, 0, 0, 0, 0, 0, 0],
            )
        };
        if n > 0 {
            off += n as usize;
        }
        let n = klog::snprintf_u(
            &mut buf[off..],
            c"Discovered devices: %u\n",
            [hci_core::hci_discovered_count() as u64, 0, 0, 0, 0, 0, 0],
        );
        if n > 0 {
            off += n as usize;
        }
    } else {
        let n = klog::snprintf_u(
            &mut buf[off..],
            c"HCI Status: Not initialized\n",
            [0, 0, 0, 0, 0, 0, 0],
        );
        if n > 0 {
            off += n as usize;
        }
    }
    off as i32
}

fn start_inquiry(duration: u8, max: u8) -> i32 {
    let Some(m) = manager() else {
        return -errno::ENODEV;
    };
    if m.scan_active != 0 {
        return -errno::EBUSY;
    }
    let ret = hci_core::hci_inquiry(duration, max);
    if ret == 0 {
        m.scan_active = 1;
        m.scan_start = clock::uptime_ms();
    }
    ret
}

fn stop_inquiry() -> i32 {
    let Some(m) = manager() else {
        return 0;
    };
    if m.scan_active == 0 {
        return 0;
    }
    let ret = hci_core::hci_inquiry_cancel();
    if ret == 0 {
        m.scan_active = 0;
    }
    ret
}

#[no_mangle]
pub extern "C" fn bt_hci_write(buffer: *const u8, count: usize) -> i32 {
    if buffer.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    let n = if count < 255 { count } else { 255 };
    let bytes = crate::raw::bytes(buffer, n);
    if bytes.starts_with(b"reset") {
        return hci_core::hci_reset();
    }
    if bytes.starts_with(b"scan") {
        return start_inquiry(8, 0);
    }
    if bytes.starts_with(b"stop") {
        return stop_inquiry();
    }
    -errno::EINVAL
}

#[no_mangle]
pub extern "C" fn bt_hci_read_addr(addr: *mut u8) -> i32 {
    hci_core::hci_read_bd_addr(addr)
}

#[repr(C)]
pub struct bt_inquiry_params {
    pub duration: u8,
    pub max_responses: u8,
}

#[no_mangle]
pub extern "C" fn bt_hci_start_inquiry(params: *const bt_inquiry_params) -> i32 {
    if params.is_null() {
        return -errno::EINVAL;
    }
    let Some(p) = crate::raw::obj_mut(params as *mut bt_inquiry_params) else {
        return -errno::EINVAL;
    };
    start_inquiry(p.duration, p.max_responses)
}

#[no_mangle]
pub extern "C" fn bt_hci_command(cmd: u32) -> i32 {
    match cmd {
        0x1000 => hci_core::hci_reset(),
        0x1003 => stop_inquiry(),
        0x1004 => hci_core::hci_clear_discovered_devices(),
        0x1005 => hci_core::hci_discovered_count(),
        _ => -errno::ENOTTY,
    }
}

fn addr_msb(addr: &[u8; 6]) -> [u64; 6] {
    [
        addr[5] as u64,
        addr[4] as u64,
        addr[3] as u64,
        addr[2] as u64,
        addr[1] as u64,
        addr[0] as u64,
    ]
}

#[no_mangle]
pub extern "C" fn bt_proc_devices_read(buffer: *mut u8, count: usize) -> i32 {
    if buffer.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    process_if_open();
    let devices = mem::kcalloc(32, core::mem::size_of::<hci_core::bluetooth_device>())
        as *mut hci_core::bluetooth_device;
    if devices.is_null() {
        return -errno::ENOMEM;
    }
    let num = hci_core::hci_get_discovered_devices(devices, 32);
    let buf = crate::raw::bytes_mut(buffer, count);
    let mut off = 0usize;
    let n = klog::snprintf_u(&mut buf[off..], c"Bluetooth Devices:\n", [0; 7]);
    if n > 0 && (n as usize) < count - off {
        off += n as usize;
    }
    if num <= 0 {
        let n = klog::snprintf_u(&mut buf[off..], c"No devices discovered.\n", [0; 7]);
        if n > 0 && off < count && (n as usize) < count - off {
            off += n as usize;
        }
        mem::kfree(devices as *mut u8);
        return off as i32;
    }
    let mut i = 0;
    while i < num {
        let d = crate::raw::at(devices, i as usize);
        if d.discovered {
            let a = addr_msb(&d.bd_addr);
            let n = klog::snprintf_u(
                &mut buf[off..],
                c"%02X:%02X:%02X:%02X:%02X:%02X",
                [a[0], a[1], a[2], a[3], a[4], a[5], 0],
            );
            if n > 0 && off < count && (n as usize) < count - off {
                off += n as usize;
            }
            let n = klog::snprintf_u(
                &mut buf[off..],
                c" (Class: %02X:%02X:%02X, RSSI: %u)\n",
                [
                    d.device_class[2] as u64,
                    d.device_class[1] as u64,
                    d.device_class[0] as u64,
                    d.rssi as u8 as u64,
                    0,
                    0,
                    0,
                ],
            );
            if n > 0 && off < count && (n as usize) < count - off {
                off += n as usize;
            }
        }
        i += 1;
    }
    if off < count {
        buf[off] = 0;
    }
    mem::kfree(devices as *mut u8);
    off as i32
}

#[no_mangle]
pub extern "C" fn bt_proc_scan_read(buffer: *mut u8, count: usize) -> i32 {
    if buffer.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    process_if_open();
    bt_scan_state_sync();
    let buf = crate::raw::bytes_mut(buffer, count);
    let Some(m) = manager() else {
        return klog::snprintf_u(buf, c"Bluetooth not initialized\n", [0; 7]);
    };
    if m.scan_active != 0 {
        let elapsed = clock::uptime_ms().wrapping_sub(m.scan_start);
        klog::snprintf_u(
            buf,
            c"Scanning... (elapsed: %u ms)\n",
            [elapsed as u64, 0, 0, 0, 0, 0, 0],
        )
    } else {
        klog::snprintf_u(buf, c"Not scanning\n", [0; 7])
    }
}
