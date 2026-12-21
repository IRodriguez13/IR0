// SPDX-License-Identifier: GPL-3.0-only
//! The HCI controller: commands, events and the devices it found.

use crate::clock;
use crate::errno::{Result, EBUSY, EIO, ENODEV, ETIMEDOUT};
use crate::hci_uart::{Event, Uart};
use crate::klog;

const DEVICES_MAX: usize = 32;

const OP_INQUIRY: u16 = 0x0401;
const OP_INQUIRY_CANCEL: u16 = 0x0402;
const OP_SET_EVENT_MASK: u16 = 0x0c01;
const OP_RESET: u16 = 0x0c03;
const OP_READ_BD_ADDR: u16 = 0x1009;

const EV_INQUIRY_COMPLETE: u8 = 0x01;
const EV_INQUIRY_RESULT: u8 = 0x02;
const EV_COMMAND_COMPLETE: u8 = 0x0e;
const EV_INQUIRY_RESULT_RSSI: u8 = 0x22;

const EVENT_MASK: [u8; 8] = [0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x1f];
/// General inquiry access code 0x9e8b33, low byte first.
const INQUIRY_LAP: [u8; 3] = [0x33, 0x8b, 0x9e];
const INQUIRY_DURATION_MAX: u8 = 0x30;
pub const INQUIRY_DURATION_DEFAULT: u8 = 8;

/// A response is 14 bytes in both events (Linux struct inquiry_info and
/// struct inquiry_info_with_rssi); the class starts one byte later without
/// RSSI, which takes the last byte.
const RESPONSE_SIZE: usize = 14;
const CLASS_AT: usize = 9;
const CLASS_AT_RSSI: usize = 8;
const RSSI_AT: usize = 13;

const RESET_TIMEOUT_MS: u32 = 100;
const COMMAND_TIMEOUT_MS: u32 = 5000;

pub type Address = [u8; 6];

#[derive(Clone, Copy)]
pub struct Device {
    pub address: Address,
    pub class: [u8; 3],
    pub rssi: i8,
}

pub struct Controller {
    uart: Uart,
    pub address: Address,
    pub up: bool,
    /// When the inquiry that is running started.
    pub scan_start: Option<u32>,
    devices: [Option<Device>; DEVICES_MAX],
}

impl Controller {
    pub const fn new() -> Self {
        Self {
            uart: Uart::new(),
            address: [0; 6],
            up: false,
            scan_start: None,
            devices: [None; DEVICES_MAX],
        }
    }

    /// Those found, in order.
    pub fn devices(&self) -> impl Iterator<Item = &Device> {
        self.devices.iter().flatten()
    }

    pub fn forget_devices(&mut self) {
        self.devices = [None; DEVICES_MAX];
    }

    fn found(&mut self, device: Device) {
        let known = |d: &Option<Device>| d.is_none_or(|d| d.address == device.address);

        if let Some(slot) = self.devices.iter_mut().find(|d| known(d)) {
            *slot = Some(device);
        }
    }

    fn handle(&mut self, event: &Event) {
        let with_rssi = event.code() == EV_INQUIRY_RESULT_RSSI;

        match event.code() {
            EV_INQUIRY_COMPLETE => {
                self.scan_start = None;
                klog::info(c"BLUETOOTH", format_args!("Inquiry complete"));
            }
            EV_INQUIRY_RESULT | EV_INQUIRY_RESULT_RSSI => {
                let Some((&count, responses)) = event.params().split_first() else {
                    return;
                };
                let class_at = if with_rssi { CLASS_AT_RSSI } else { CLASS_AT };

                for r in responses.chunks_exact(RESPONSE_SIZE).take(count as usize) {
                    self.found(Device {
                        address: [r[0], r[1], r[2], r[3], r[4], r[5]],
                        class: [r[class_at], r[class_at + 1], r[class_at + 2]],
                        rssi: if with_rssi { r[RSSI_AT] as i8 } else { 0 },
                    });
                }
            }
            _ => {}
        }
    }

    /// Handle the events that arrived. Never waits.
    pub fn poll(&mut self) {
        while let Some(event) = self.uart.receive() {
            self.handle(&event);
        }
    }

    /// Send a command and wait for its result: the N bytes after the status.
    fn command<const N: usize>(
        &mut self,
        opcode: u16,
        params: &[u8],
        timeout_ms: u32,
    ) -> Result<[u8; N]> {
        let start = clock::uptime_ms();

        self.uart.send(opcode, params)?;
        while clock::since(start) < timeout_ms {
            let Some(event) = self.uart.receive() else {
                // The rest of an event comes at once, and the port keeps
                // little of it: sleep only between events.
                if !self.uart.in_event() {
                    clock::sleep_ms(1)?;
                }
                continue;
            };
            let [low, high] = opcode.to_le_bytes();

            match event.params() {
                [_, l, h, result @ ..]
                    if event.code() == EV_COMMAND_COMPLETE && (*l, *h) == (low, high) =>
                {
                    return match result {
                        [0, data @ ..] => data
                            .first_chunk()
                            .copied()
                            .ok_or(EIO),
                        _ => Err(EIO),
                    };
                }
                _ => self.handle(&event),
            }
        }
        Err(ETIMEDOUT)
    }

    pub fn reset(&mut self) -> Result {
        self.up = false;
        self.scan_start = None;
        self.command::<0>(OP_RESET, &[], RESET_TIMEOUT_MS)
            .inspect_err(|_| klog::info(c"BLUETOOTH", format_args!("HCI reset: no controller")))?;
        self.command::<0>(OP_SET_EVENT_MASK, &EVENT_MASK, COMMAND_TIMEOUT_MS)?;
        self.address = self.read_address()?;
        self.up = true;
        klog::info(c"BLUETOOTH", format_args!("HCI reset complete"));
        Ok(())
    }

    pub fn read_address(&mut self) -> Result<Address> {
        self.command(OP_READ_BD_ADDR, &[], COMMAND_TIMEOUT_MS)
    }

    /// Look for devices for `duration` units of 1.28 s, until `max` answer
    /// (0: no limit).
    pub fn inquiry(&mut self, duration: u8, max: u8) -> Result {
        if !self.up {
            return Err(ENODEV);
        }
        if self.scan_start.is_some() {
            return Err(EBUSY);
        }
        let duration = match duration {
            1..=INQUIRY_DURATION_MAX => duration,
            _ => INQUIRY_DURATION_DEFAULT,
        };
        let [a, b, c] = INQUIRY_LAP;

        self.uart.send(OP_INQUIRY, &[a, b, c, duration, max])?;
        self.scan_start = Some(clock::uptime_ms());
        self.poll();
        Ok(())
    }

    pub fn inquiry_cancel(&mut self) -> Result {
        if self.scan_start.is_none() {
            return Ok(());
        }
        self.command::<0>(OP_INQUIRY_CANCEL, &[], COMMAND_TIMEOUT_MS)?;
        self.scan_start = None;
        Ok(())
    }
}
