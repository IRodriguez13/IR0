// SPDX-License-Identifier: GPL-3.0-only
//! What every ATA controller driver needs (Linux libata, reduced): what the
//! drive says of itself, the command for each operation, and the wait for a
//! command to end.

use core::ffi::CStr;

use crate::block::{self, Geometry, Numbers, SECTOR_SIZE};
use crate::clock;
use crate::errno::{Result, EIO, ENODEV};
use crate::klog;
use crate::sync::Completion;

pub const CMD_IDENTIFY: u8 = 0xec;
const CMD_READ_PIO: u8 = 0x20;
const CMD_READ_PIO_EXT: u8 = 0x24;
const CMD_WRITE_PIO: u8 = 0x30;
const CMD_WRITE_PIO_EXT: u8 = 0x34;
const CMD_READ_DMA: u8 = 0xc8;
const CMD_READ_DMA_EXT: u8 = 0x25;
const CMD_WRITE_DMA: u8 = 0xca;
const CMD_WRITE_DMA_EXT: u8 = 0x35;
const CMD_FLUSH: u8 = 0xe7;
const CMD_FLUSH_EXT: u8 = 0xea;

pub const STATUS_ERR: u8 = 1 << 0;
pub const STATUS_DRQ: u8 = 1 << 3;
pub const STATUS_DF: u8 = 1 << 5;
pub const STATUS_BSY: u8 = 1 << 7;
/// None of these is set once a command went well.
pub const STATUS_BAD: u8 = STATUS_ERR | STATUS_DRQ | STATUS_DF | STATUS_BSY;

const DEVICE_LBA: u8 = 1 << 6;
const LBA28_END: u64 = 1 << 28;

/// The Linux block layer's request timeout.
pub const TIMEOUT_MS: u32 = 30_000;
/// How often a command is given to the drive before its error counts.
pub const ATTEMPTS: u32 = 3;
/// The most one command moves: 64 KiB, what the block layer clusters.
pub const MAX_SECTORS: u32 = 128;
pub const MAX_BYTES: usize = MAX_SECTORS as usize * SECTOR_SIZE;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Op {
    Read,
    Write,
    Flush,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Protocol {
    /// Only the IDE driver has it.
    #[cfg_attr(not(ir0_ata), allow(dead_code))]
    Pio,
    Dma,
}

/// The registers of one command.
#[derive(Clone, Copy)]
pub struct Taskfile {
    pub command: u8,
    pub device: u8,
    pub lba: u64,
    pub count: u16,
    /// 48-bit: the high bytes count too.
    pub ext: bool,
}

impl Taskfile {
    pub const IDENTIFY: Self = Self {
        command: CMD_IDENTIFY,
        device: 0,
        lba: 0,
        count: 0,
        ext: false,
    };
}

/// What IDENTIFY DEVICE told.
#[derive(Clone, Copy)]
pub struct Identity {
    pub sectors: u64,
    pub lba48: bool,
    pub dma: bool,
    flush: bool,
    rotational: bool,
    model: [u8; 40],
}

impl Identity {
    /// ENODEV: not a disk that this layer can serve.
    pub fn parse(data: &[u8; SECTOR_SIZE]) -> Result<Self> {
        let word = |n: usize| u16::from_le_bytes([data[2 * n], data[2 * n + 1]]);
        // Words 83 and 106 count when their top bits are 01.
        let valid = |w: u16| if w & 0xc000 == 0x4000 { w } else { 0 };
        const CONFIG_ATAPI: u16 = 1 << 15;
        const CONFIG_CFA: u16 = 0x848a;

        if word(0) & CONFIG_ATAPI != 0 && word(0) != CONFIG_CFA {
            return Err(ENODEV);
        }
        let has_lba = word(49) & 1 << 9 != 0;
        let large_sectors = valid(word(106)) & 1 << 12 != 0;
        let sector_words = word(117) as u32 | (word(118) as u32) << 16;
        if !has_lba || large_sectors && sector_words != SECTOR_SIZE as u32 / 2 {
            return Err(ENODEV);
        }
        let features = valid(word(83));
        let lba28 = word(60) as u64 | (word(61) as u64) << 16;
        let full = (0..4).fold(0, |n, i| n | (word(100 + i) as u64) << (16 * i));
        let lba48 = features & 1 << 10 != 0 && full != 0;
        let sectors = if lba48 { full.min(1 << 48) } else { lba28.min(LBA28_END) };
        if sectors == 0 {
            return Err(ENODEV);
        }
        let mut model = [0; 40];
        for (i, pair) in model.chunks_exact_mut(2).enumerate() {
            pair.copy_from_slice(&word(27 + i).to_be_bytes());
        }
        Ok(Self {
            sectors,
            lba48,
            dma: word(49) & 1 << 8 != 0,
            flush: features & 1 << 12 != 0,
            rotational: word(217) != 1,
            model,
        })
    }

    /// The command that does `op`. None: the drive has no cache to flush.
    pub fn taskfile(&self, op: Op, lba: u64, sectors: u32, how: Protocol) -> Result<Option<Taskfile>> {
        if op == Op::Flush {
            let command = if self.lba48 { CMD_FLUSH_EXT } else { CMD_FLUSH };
            return Ok(self.flush.then_some(Taskfile {
                command,
                ext: self.lba48,
                ..Taskfile::IDENTIFY
            }));
        }
        let end = lba.checked_add(sectors as u64).ok_or(EIO)?;
        if sectors == 0 || sectors > MAX_SECTORS || end > self.sectors {
            return Err(EIO);
        }
        let ext = end > LBA28_END;
        let command = match (op == Op::Write, how, ext) {
            (false, Protocol::Dma, false) => CMD_READ_DMA,
            (false, Protocol::Dma, true) => CMD_READ_DMA_EXT,
            (false, Protocol::Pio, false) => CMD_READ_PIO,
            (false, Protocol::Pio, true) => CMD_READ_PIO_EXT,
            (true, Protocol::Dma, false) => CMD_WRITE_DMA,
            (true, Protocol::Dma, true) => CMD_WRITE_DMA_EXT,
            (true, Protocol::Pio, false) => CMD_WRITE_PIO,
            (true, Protocol::Pio, true) => CMD_WRITE_PIO_EXT,
        };
        let high = if ext { 0 } else { (lba >> 24) as u8 & 0xf };
        Ok(Some(Taskfile {
            command,
            device: DEVICE_LBA | high,
            lba,
            count: sectors as u16,
            ext,
        }))
    }

    /// Offer the drive to the block layer, and say what it is.
    pub fn register<T: block::Device>(
        &self,
        disk: &'static T,
        name: &str,
        numbers: Numbers,
        driver: &CStr,
        mode: &str,
    ) -> Result {
        let geometry = Geometry {
            sectors: self.sectors,
            max_sectors: MAX_SECTORS,
            rotational: self.rotational,
        };
        let model = core::str::from_utf8(&self.model).unwrap_or("?").trim();
        klog::info(driver, format_args!("{name}: {model}, {} sectors, {mode}", self.sectors));
        block::register(disk, name, geometry, numbers)
    }
}

/// How the wait for a command ended.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Ended {
    Interrupt,
    /// The device was done, and nobody had said so.
    Silent,
    TimedOut,
}

/// Is the device asked, or does it tell? A controller whose interrupts do
/// not arrive is asked from then on (Linux: "lost interrupt").
pub struct Waiter {
    polled: bool,
    lost: u32,
}

/// How long to sleep before a silent device is asked.
const ASK_NS: u64 = 1_000_000_000;
/// Lost interrupts in a row that make a driver poll.
const LOST_MAX: u32 = 3;
/// Shorter waits than this do not sleep.
const SPIN_MS: u32 = 2;

impl Waiter {
    pub const fn new(polled: bool) -> Self {
        Self { polled, lost: 0 }
    }

    pub fn polled(&self) -> bool {
        self.polled
    }

    /// Wait for `done`, which the interrupt handler completes; `finished`
    /// asks the device.
    pub fn wait(&mut self, done: &Completion, finished: impl Fn() -> bool) -> Ended {
        if self.polled {
            return if poll(TIMEOUT_MS, finished) { Ended::Silent } else { Ended::TimedOut };
        }
        let start = clock::uptime_ms();
        loop {
            if done.wait_timeout(ASK_NS) {
                self.lost = 0;
                return Ended::Interrupt;
            }
            if finished() {
                self.lost += 1;
                self.polled = self.lost >= LOST_MAX;
                return Ended::Silent;
            }
            if clock::since(start) >= TIMEOUT_MS {
                return Ended::TimedOut;
            }
        }
    }
}

/// Ask until `ready`, at most `timeout_ms`. False: time ran out.
pub fn poll(timeout_ms: u32, ready: impl Fn() -> bool) -> bool {
    let start = clock::uptime_ms();
    loop {
        if ready() {
            return true;
        }
        let waited = clock::since(start);
        if waited >= timeout_ms {
            return ready();
        }
        if waited < SPIN_MS {
            core::hint::spin_loop();
        } else {
            let _ = clock::sleep_ms(1);
        }
    }
}
