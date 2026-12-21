// SPDX-License-Identifier: GPL-3.0-only
//! Bluetooth sysfs readers.

use crate::hci_core;
use crate::klog;
use crate::mem;
use crate::errno;

#[no_mangle]
pub extern "C" fn bt_sysfs_hci0_address_read(buf: *mut u8, count: usize) -> i32 {
    if buf.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    let dev = hci_core::hci_get_device();
    if dev.is_null() {
        return -errno::ENODEV;
    }
    let Some(hdev) = crate::raw::obj_mut(dev) else {
        return -errno::ENODEV;
    };
    let addr = hdev.bd_addr;
    let out = crate::raw::bytes_mut(buf, count);
    let n = klog::snprintf_u(
        out,
        c"%02X:%02X:%02X:%02X:%02X:%02X\n",
        [
            addr[5] as u64,
            addr[4] as u64,
            addr[3] as u64,
            addr[2] as u64,
            addr[1] as u64,
            addr[0] as u64,
            0,
        ],
    );
    if n < 0 {
        return -errno::EINVAL;
    }
    if n as usize >= count {
        return (count - 1) as i32;
    }
    n
}

#[no_mangle]
pub extern "C" fn bt_sysfs_hci0_state_read(buf: *mut u8, count: usize) -> i32 {
    if buf.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    let dev = hci_core::hci_get_device();
    let up = crate::raw::obj_mut(dev).map(|h| h.initialized).unwrap_or(false);
    let text: &[u8] = if up { b"UP\n" } else { b"DOWN\n" };
    let mut len = text.len();
    if len >= count {
        len = count - 1;
    }
    crate::raw::copy_to(buf, &text[..len]);
    crate::raw::bytes_mut(buf, count)[len] = 0;
    len as i32
}

#[no_mangle]
pub extern "C" fn bt_sysfs_topology_neighbors_read(buf: *mut u8, count: usize) -> i32 {
    if buf.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    let devices = mem::kcalloc(32, core::mem::size_of::<hci_core::bluetooth_device>())
        as *mut hci_core::bluetooth_device;
    if devices.is_null() {
        return -errno::ENOMEM;
    }
    let mut num = hci_core::hci_get_discovered_devices(devices, 32);
    if num < 0 {
        num = 0;
    }
    let out = crate::raw::bytes_mut(buf, count);
    let mut off = 0usize;
    let mut i = 0;
    while i < num && off < count {
        let d = crate::raw::at(devices, i as usize);
        if d.discovered {
            let n = klog::snprintf_u(
                &mut out[off..],
                c"%02X:%02X:%02X:%02X:%02X:%02X %u (unknown)\n",
                [
                    d.bd_addr[5] as u64,
                    d.bd_addr[4] as u64,
                    d.bd_addr[3] as u64,
                    d.bd_addr[2] as u64,
                    d.bd_addr[1] as u64,
                    d.bd_addr[0] as u64,
                    d.rssi as u8 as u64,
                ],
            );
            if n <= 0 {
                break;
            }
            if n as usize >= count - off {
                off = count - 1;
                break;
            }
            off += n as usize;
        }
        i += 1;
    }
    if off < count {
        out[off] = 0;
    }
    mem::kfree(devices as *mut u8);
    off as i32
}

#[no_mangle]
pub extern "C" fn bt_sysfs_sessions_read(buf: *mut u8, count: usize) -> i32 {
    if buf.is_null() || count == 0 {
        return -errno::EINVAL;
    }
    let out = crate::raw::bytes_mut(buf, count);
    let n = klog::snprintf_u(out, c"unsupported: no ACL/L2CAP session layer\n", [0; 7]);
    if n < 0 {
        return -errno::EINVAL;
    }
    if n as usize >= count {
        return (count - 1) as i32;
    }
    n
}
