// SPDX-License-Identifier: GPL-3.0-only
//! H4 receive reassembly. Bytes come from the serial facade.

use crate::mem;
use crate::serial;
use crate::errno;

const ASM_MAX: usize = 260;
const EVENT: u8 = 0x04;
const COMMAND: u8 = 0x01;

struct Uart {
    initialized: bool,
    asm: [u8; ASM_MAX],
    asm_len: usize,
    asm_need: usize,
}

static UART: crate::raw::Slot<*mut Uart> = crate::raw::Slot::new(core::ptr::null_mut());

fn uart() -> Option<&'static mut Uart> {
    crate::raw::obj_mut(*UART.get())
}

fn reset(u: &mut Uart) {
    u.asm_len = 0;
    u.asm_need = 0;
}

fn pump(u: &mut Uart) -> i32 {
    while u.asm_len < u.asm_need || u.asm_need == 0 {
        let Some(byte) = serial::try_read() else {
            break;
        };
        if u.asm_need == 0 {
            if byte != EVENT {
                continue;
            }
            u.asm_len = 0;
            u.asm_need = 2;
            continue;
        }
        if u.asm_len >= ASM_MAX {
            reset(u);
            return -errno::EINVAL;
        }
        u.asm[u.asm_len] = byte;
        u.asm_len += 1;
        if u.asm_len == 2 {
            let total = 2 + u.asm[1] as usize;
            if total > ASM_MAX {
                reset(u);
                return -errno::EINVAL;
            }
            u.asm_need = total;
        }
    }
    if u.asm_need > 0 && u.asm_len >= u.asm_need {
        1
    } else {
        0
    }
}

#[no_mangle]
pub extern "C" fn hci_uart_init(_uart_base: u16) -> i32 {
    if uart().is_some() {
        return 0;
    }
    let p = mem::kmalloc(core::mem::size_of::<Uart>()) as *mut Uart;
    if p.is_null() {
        return -errno::ENOMEM;
    }
    crate::raw::zero(p);
    if let Some(u) = crate::raw::obj_mut(p) {
        u.initialized = true;
    }
    *UART.get_mut() = p;
    0
}

#[no_mangle]
pub extern "C" fn hci_uart_send_command(cmd: *const u8, len: usize) -> i32 {
    let Some(u) = uart() else {
        return -errno::ENODEV;
    };
    if !u.initialized || cmd.is_null() || len == 0 {
        return if cmd.is_null() || len == 0 {
            -errno::EINVAL
        } else {
            -errno::ENODEV
        };
    }
    serial::putchar(COMMAND);
    let bytes = crate::raw::bytes(cmd, len);
    for b in bytes {
        serial::putchar(*b);
    }
    len as i32
}

#[no_mangle]
pub extern "C" fn hci_uart_receive_event(event: *mut u8, max_len: usize) -> i32 {
    let Some(u) = uart() else {
        return -errno::ENODEV;
    };
    if !u.initialized || event.is_null() || max_len == 0 {
        return -errno::EINVAL;
    }
    let pumped = pump(u);
    if pumped <= 0 {
        return pumped;
    }
    let mut n = u.asm_len;
    if n > max_len {
        n = max_len;
    }
    crate::raw::copy_to(event, &u.asm[..n]);
    reset(u);
    n as i32
}

#[no_mangle]
pub extern "C" fn hci_uart_is_data_available() -> bool {
    let Some(u) = uart() else {
        return false;
    };
    if !u.initialized {
        return false;
    }
    if u.asm_need > 0 && u.asm_len < u.asm_need {
        return true;
    }
    serial::rx_ready()
}
