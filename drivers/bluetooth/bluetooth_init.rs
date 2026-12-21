// SPDX-License-Identifier: GPL-3.0-only
//! Bluetooth subsystem init and driver registration.

use crate::bt_device;
use crate::hci_core;
use crate::klog;
use crate::raw::Slot;
use crate::{idle_poll_register, register_driver};

static INITIALIZED: Slot<bool> = Slot::new(false);

extern "C" fn driver_init() -> i32 {
    klog::info(c"BLUETOOTH", c"Initializing Bluetooth driver");
    if bluetooth_init() == 0 {
        0
    } else {
        -1
    }
}

extern "C" fn driver_shutdown() {
    klog::info(c"BLUETOOTH", c"Shutting down Bluetooth driver");
    if *INITIALIZED.get() {
        bt_device::bt_device_cleanup();
        *INITIALIZED.get_mut() = false;
    }
}

fn bluetooth_init() -> i32 {
    if *INITIALIZED.get() {
        klog::info(c"BLUETOOTH", c"Already initialized");
        return 0;
    }
    klog::info(c"BLUETOOTH", c"Starting Bluetooth subsystem initialization");
    let ret = bt_device::bt_device_init();
    if ret < 0 {
        klog::error(c"BLUETOOTH", c"Failed to initialize device management");
        return ret;
    }
    klog::info(c"BLUETOOTH", c"HCI reset deferred until first device open");
    *INITIALIZED.get_mut() = true;
    idle_poll_register(crate::bluetooth_facade_poll);
    klog::info(c"BLUETOOTH", c"Bluetooth subsystem initialized successfully");
    0
}

#[no_mangle]
pub extern "C" fn bluetooth_poll() {
    if !*INITIALIZED.get() || !bt_device::bt_hci_is_open() {
        return;
    }
    hci_core::hci_process_events();
    bt_device::bt_scan_state_sync();
}

#[no_mangle]
pub extern "C" fn bluetooth_register_driver() -> i32 {
    klog::info(c"BLUETOOTH", c"Registering Bluetooth driver");
    let info = crate::ir0_driver_info_t {
        name: c"bluetooth".as_ptr(),
        version: c"1.0.0".as_ptr(),
        author: c"IR0".as_ptr(),
        description: c"Bluetooth HCI subsystem with device discovery".as_ptr(),
        language: 2,
    };
    let ops = crate::ir0_driver_ops_t {
        init: Some(driver_init),
        probe: None,
        remove: None,
        shutdown: Some(driver_shutdown),
        read: None,
        write: None,
        ioctl: None,
        suspend: None,
        resume: None,
    };
    if !register_driver(&info, &ops) {
        klog::error(c"BLUETOOTH", c"Failed to register Bluetooth driver");
        return -1;
    }
    klog::info(c"BLUETOOTH", c"Bluetooth driver registered successfully");
    0
}
