// SPDX-License-Identifier: GPL-3.0-only
//! The Bluetooth controller as the rest of the kernel sees it:
//! `<ir0/bluetooth.h>` and the operations of /dev/bluetooth/hci0.

use core::fmt::Write;

use crate::clock;
use crate::driver::{self, Driver};
use crate::errno::{self, EINVAL, ENODEV};
use crate::hci_core::{Address, Controller, INQUIRY_DURATION_DEFAULT};
use crate::sync::{Guard, Mutex};
use crate::text::Text;

struct Bluetooth {
    controller: Controller,
    /// Files open on the node.
    opens: u32,
}

static BLUETOOTH: Mutex<Bluetooth> = Mutex::new(Bluetooth {
    controller: Controller::new(),
    opens: 0,
});

static DRIVER: Driver = Driver {
    name: c"bluetooth",
    description: c"Bluetooth HCI subsystem with device discovery",
    init: driver_init,
    shutdown: driver_shutdown,
};

extern "C" fn driver_init() -> i32 {
    // The reset waits for the first open: there may be no controller.
    driver::idle_poll_register(ir0_bluetooth_poll);
    0
}

extern "C" fn driver_shutdown() {
    let _ = BLUETOOTH.lock().controller.inquiry_cancel();
}

/// The controller, with the events that arrived while it is in use.
fn updated() -> Guard<'static, Bluetooth> {
    let mut bt = BLUETOOTH.lock();

    if bt.opens > 0 {
        bt.controller.poll();
    }
    bt
}

/// Most significant byte first, as people write it.
fn write_address(out: &mut Text, address: &Address) {
    let [a, b, c, d, e, f] = address;
    let _ = write!(out, "{f:02X}:{e:02X}:{d:02X}:{c:02X}:{b:02X}:{a:02X}");
}

c_fn! {
    fn ir0_bluetooth_register_driver() -> i32 {
        errno::to_c(driver::register(&DRIVER))
    }

    /// From the idle task, which must not sleep: whoever holds the lock
    /// polls anyway.
    fn ir0_bluetooth_poll() {
        if let Some(mut bt) = BLUETOOTH.try_lock() {
            if bt.opens > 0 {
                bt.controller.poll();
            }
        }
    }

    fn ir0_bt_hci_controller_open() -> i32 {
        let mut bt = BLUETOOTH.lock();

        if !bt.controller.up && bt.controller.reset().is_err() {
            return ENODEV.to_c();
        }
        0
    }

    fn ir0_bt_hci_inquiry_start() -> i32 {
        errno::to_c(BLUETOOTH.lock().controller.inquiry(INQUIRY_DURATION_DEFAULT, 0))
    }

    /// Opens without a controller too: a reset may find it later.
    fn bt_open() -> i32 {
        let mut bt = BLUETOOTH.lock();

        if bt.opens == 0 && !bt.controller.up {
            let _ = bt.controller.reset();
        }
        bt.opens += 1;
        0
    }

    fn bt_close() {
        let mut bt = BLUETOOTH.lock();

        bt.opens = bt.opens.saturating_sub(1);
        if bt.opens == 0 {
            let _ = bt.controller.inquiry_cancel();
        }
    }

    fn bt_reset() -> i32 {
        errno::to_c(BLUETOOTH.lock().controller.reset())
    }

    fn bt_read_address(address: Option<&mut Address>) -> i32 {
        let read = BLUETOOTH.lock().controller.read_address();

        errno::to_c(read.and_then(|read| {
            *address.ok_or(EINVAL)? = read;
            Ok(())
        }))
    }

    fn bt_inquiry_start(duration: u8, max_responses: u8) -> i32 {
        errno::to_c(BLUETOOTH.lock().controller.inquiry(duration, max_responses))
    }

    fn bt_inquiry_stop() -> i32 {
        errno::to_c(BLUETOOTH.lock().controller.inquiry_cancel())
    }

    fn bt_devices_clear() {
        BLUETOOTH.lock().controller.forget_devices();
    }

    fn bt_devices_count() -> i32 {
        BLUETOOTH.lock().controller.devices().count() as i32
    }
}

c_store! {
    /// A command as text: reset, scan or stop.
    fn bt_command(data) {
        let controller = &mut BLUETOOTH.lock().controller;

        if data.starts_with(b"reset") {
            controller.reset()
        } else if data.starts_with(b"scan") {
            controller.inquiry(INQUIRY_DURATION_DEFAULT, 0)
        } else if data.starts_with(b"stop") {
            controller.inquiry_cancel()
        } else {
            Err(EINVAL)
        }
    }
}

c_show! {
    fn bt_status_show(out) {
        let bt = updated();

        let _ = match bt.controller.scan_start {
            Some(start) => writeln!(
                out,
                "HCI Status: Scanning (elapsed: {} ms)",
                clock::since(start)
            ),
            None => writeln!(out, "HCI Status: Ready"),
        };
        let _ = writeln!(out, "Discovered devices: {}", bt.controller.devices().count());
        Ok(())
    }

    fn ir0_bt_proc_devices_read(out) {
        let bt = updated();

        let _ = writeln!(out, "Bluetooth Devices:");
        for device in bt.controller.devices() {
            let [a, b, c] = device.class;

            write_address(out, &device.address);
            let _ = writeln!(
                out,
                " (Class: {c:02X}:{b:02X}:{a:02X}, RSSI: {})",
                device.rssi
            );
        }
        if bt.controller.devices().next().is_none() {
            let _ = writeln!(out, "No devices discovered.");
        }
        Ok(())
    }

    fn ir0_bt_proc_scan_read(out) {
        let _ = match updated().controller.scan_start {
            Some(start) => writeln!(out, "Scanning... (elapsed: {} ms)", clock::since(start)),
            None => writeln!(out, "Not scanning"),
        };
        Ok(())
    }

    fn ir0_bt_sysfs_hci0_address_read(out) {
        write_address(out, &BLUETOOTH.lock().controller.address);
        let _ = writeln!(out);
        Ok(())
    }

    fn ir0_bt_sysfs_hci0_state_read(out) {
        let up = BLUETOOTH.lock().controller.up;
        let _ = writeln!(out, "{}", if up { "UP" } else { "DOWN" });
        Ok(())
    }

    fn ir0_bt_sysfs_topology_neighbors_read(out) {
        for device in BLUETOOTH.lock().controller.devices() {
            write_address(out, &device.address);
            let _ = writeln!(out, " {} (unknown)", device.rssi);
        }
        Ok(())
    }

    fn ir0_bt_sysfs_sessions_read(out) {
        let _ = writeln!(out, "unsupported: no ACL/L2CAP session layer");
        Ok(())
    }
}
