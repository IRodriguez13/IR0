// SPDX-License-Identifier: GPL-3.0-only
//! HCI events over the serial port (H4): one at a time, from bytes that
//! arrive when they want.

use crate::errno::{Result, EINVAL};
use crate::serial;

const PACKET_COMMAND: u8 = 0x01;
const PACKET_EVENT: u8 = 0x04;

const HEADER: usize = 2;
const COMMAND_MAX: usize = 32;

/// Code, length and parameters: what an event can be at most.
const EVENT_MAX: usize = HEADER + u8::MAX as usize;

#[derive(Clone, Copy)]
pub struct Event {
    buf: [u8; EVENT_MAX],
    len: usize,
}

impl Event {
    const EMPTY: Self = Self {
        buf: [0; EVENT_MAX],
        len: 0,
    };

    pub fn code(&self) -> u8 {
        self.buf[0]
    }

    pub fn params(&self) -> &[u8] {
        self.buf[..self.len].get(HEADER..).unwrap_or(&[])
    }

    fn complete(&self) -> bool {
        self.len >= HEADER && self.len == HEADER + self.buf[1] as usize
    }
}

pub struct Uart {
    event: Event,
    in_event: bool,
}

impl Uart {
    pub const fn new() -> Self {
        Self {
            event: Event::EMPTY,
            in_event: false,
        }
    }

    pub fn send(&self, opcode: u16, params: &[u8]) -> Result {
        if params.len() > COMMAND_MAX {
            return Err(EINVAL);
        }
        let [low, high] = opcode.to_le_bytes();

        for byte in [PACKET_COMMAND, low, high, params.len() as u8] {
            serial::putchar(byte);
        }
        for byte in params {
            serial::putchar(*byte);
        }
        Ok(())
    }

    /// An event began and its end has not arrived.
    pub fn in_event(&self) -> bool {
        self.in_event
    }

    /// Take what has arrived, up to the end of an event.
    pub fn receive(&mut self) -> Option<Event> {
        while let Some(byte) = serial::try_read() {
            if !self.in_event {
                self.in_event = byte == PACKET_EVENT;
                self.event.len = 0;
                continue;
            }
            self.event.buf[self.event.len] = byte;
            self.event.len += 1;
            if self.event.complete() {
                self.in_event = false;
                return Some(self.event);
            }
        }
        None
    }
}
