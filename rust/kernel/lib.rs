// SPDX-License-Identifier: GPL-3.0-only
//! IR0 kernel abstractions. Subsystem `.rs` files call this crate only.
//!
//! C functions are black boxes: the wrapper returns what C returned and
//! does not reimplement the C algorithm.

#![no_std]
#![allow(non_camel_case_types)]

#[allow(
    dead_code,
    non_camel_case_types,
    non_snake_case,
    non_upper_case_globals,
    improper_ctypes,
    unnecessary_transmutes
)]
mod bindings {
    include!(concat!(env!("OUT_DIR"), "/bindings.rs"));
}

pub mod block;
pub mod raw;
pub mod clock;
pub mod errno;
pub mod klog;
pub mod mem;
pub mod mmio;
pub mod pci;
pub mod serial;

pub use bindings::{dev_t, ir0_driver_info_t, ir0_driver_ops_t};

/// Register a driver. The info and ops tables stay owned by the caller.
pub fn register_driver(info: &ir0_driver_info_t, ops: &ir0_driver_ops_t) -> bool {
    // SAFETY: info and ops are 'static tables built by the driver; C copies
    // what it needs during registration and returns NULL on failure.
    let handle = unsafe { bindings::ir0_register_driver(info, ops) };
    !handle.is_null()
}

/// Ask the idle loop to call `poll`.
pub fn idle_poll_register(poll: extern "C" fn()) {
    // SAFETY: poll is a 'static function with the C ABI the idle loop calls.
    unsafe { bindings::kernel_idle_poll_register(Some(poll)) }
}

/// The Bluetooth facade's poll takes the subsystem mutex. Init registers it.
pub extern "C" fn bluetooth_facade_poll() {
    extern "C" {
        fn ir0_bluetooth_poll();
    }
    // SAFETY: ir0_bluetooth_poll is the public facade; it takes no arguments.
    unsafe { ir0_bluetooth_poll() }
}

#[panic_handler]
fn panic(_info: &core::panic::PanicInfo) -> ! {
    // SAFETY: the helper enters the kernel panic path and does not return.
    unsafe { bindings::ir0_rust_panic(c"rust panic".as_ptr()) }
    loop {}
}

#[cfg(ir0_usb)]
#[path = "../../drivers/usb/usb_host.rs"]
mod usb_host;

#[cfg(ir0_bluetooth)]
#[path = "../../drivers/bluetooth/hci_uart.rs"]
mod hci_uart;

#[cfg(ir0_bluetooth)]
#[path = "../../drivers/bluetooth/hci_core.rs"]
mod hci_core;

#[cfg(ir0_bluetooth)]
#[path = "../../drivers/bluetooth/bt_device.rs"]
mod bt_device;

#[cfg(ir0_bluetooth)]
#[path = "../../drivers/bluetooth/bt_sysfs.rs"]
mod bt_sysfs;

#[cfg(ir0_bluetooth)]
#[path = "../../drivers/bluetooth/bluetooth_init.rs"]
mod bluetooth_init;

#[path = "../../drivers/storage/partition.rs"]
mod partition;
