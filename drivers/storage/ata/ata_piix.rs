// SPDX-License-Identifier: GPL-3.0-only
//! IDE controllers: the PIIX, the ICH and every other PCI function that
//! follows SFF-8038i (Linux ata_piix and ata_generic). Data moves by bus
//! master DMA; a drive or a controller that cannot falls back to PIO. The
//! drives are hda to hdd by their place, as the Linux IDE layer names them.

use crate::block::{self, DmaTarget, Numbers, SECTOR_SIZE};
use crate::device::Device;
use crate::dma::{self, DmaBuf};
use crate::errno::{Result, EINVAL, EIO, ENODEV};
use crate::iomap::Ports;
use crate::irq::{self, Handler, Registration};
use crate::klog;
use crate::libata::{
    poll, Ended, Identity, Op, Protocol, Taskfile, Waiter, ATTEMPTS, MAX_BYTES, STATUS_BAD,
    STATUS_BSY, STATUS_DF, STATUS_DRQ, STATUS_ERR, TIMEOUT_MS,
};
use crate::pci;
use crate::sync::{Completion, Mutex, SpinLock};

const CHANNELS: usize = 2;
const DRIVES: usize = 2;

/// Class 01.01; the programming interface says how each channel is wired.
const CLASS_IDE: u32 = 0x0101;
const PROG_IF_BUS_MASTER: u32 = 1 << 7;
/// Channel n is in native PCI mode when bit 2n is set.
const PROG_IF_NATIVE: u32 = 1 << 0;
const BAR_BUS_MASTER: u8 = 4;

/// The ISA ports and lines of a channel in compatibility mode.
const LEGACY: [(u16, u16, u32); CHANNELS] = [(0x1f0, 0x3f6, 14), (0x170, 0x376, 15)];
/// In native mode the control port is the third of its BAR.
const NATIVE_CONTROL: u16 = 2;

// Command block.
const DATA: u16 = 0;
const ERROR: u16 = 1;
const COUNT: u16 = 2;
const LBA_LOW: u16 = 3;
const LBA_MID: u16 = 4;
const LBA_HIGH: u16 = 5;
const DEVICE: u16 = 6;
const STATUS: u16 = 7;
const COMMAND: u16 = 7;
const COMMAND_PORTS: u16 = 8;
const DEVICE_OBSOLETE: u8 = 0xa0;
const DEVICE_SECOND: u8 = 1 << 4;
const ERROR_ICRC: u8 = 1 << 7;
const ERROR_UNC: u8 = 1 << 6;
const ERROR_IDNF: u8 = 1 << 4;

const CONTROL_NIEN: u8 = 1 << 1;
const CONTROL_SRST: u8 = 1 << 2;

// Bus master block, one per channel.
const BM_COMMAND: u16 = 0;
const BM_STATUS: u16 = 2;
const BM_PRD: u16 = 4;
const BM_PORTS: u16 = 8;
const BM_START: u8 = 1 << 0;
const BM_TO_MEMORY: u8 = 1 << 3;
const BM_ACTIVE: u8 = 1 << 0;
const BM_ERROR: u8 = 1 << 1;
const BM_INTR: u8 = 1 << 2;
/// Which drives do DMA: the firmware's notes, kept.
const BM_DRIVE_BITS: u8 = 3 << 5;
/// Only one of the two channels may do DMA at a time.
const BM_SIMPLEX: u8 = 1 << 7;

const PRD_SIZE: usize = 8;
const PRD_MAX: usize = 8;
const PRD_END: u32 = 1 << 31;
/// A PRD entry stays inside one of these.
const PRD_BOUNDARY: u64 = 1 << 16;
const DMA_LIMIT: u64 = 1 << 32;
/// Failed DMA commands in a row after which a drive does PIO.
const DMA_FAULTS_MAX: u32 = 2;

/// A drive spins up after a reset; one that is not there says nothing.
const RESET_TIMEOUT_MS: u32 = 10_000;
const IDENTIFY_TIMEOUT_MS: u32 = 5_000;

#[derive(Clone, Copy)]
struct Registers {
    command: Ports,
    control: Ports,
    bus_master: Option<Ports>,
}

impl Registers {
    /// The status, without acknowledging the interrupt.
    fn status(&self) -> u8 {
        self.control.read8(0)
    }

    /// The 400 ns a drive takes to show its status after a command.
    fn pause(&self) {
        for _ in 0..4 {
            let _ = self.status();
        }
    }

    fn select(&self, drive: usize) {
        self.command.write8(DEVICE, DEVICE_OBSOLETE | (drive as u8) << 4);
        self.pause();
    }

    /// Ready for a command, or a command without data over.
    fn idle(&self, timeout_ms: u32) -> bool {
        poll(timeout_ms, || self.status() & (STATUS_BSY | STATUS_DRQ) == 0)
    }

    fn load(&self, drive: usize, tf: &Taskfile) {
        let lba = tf.lba.to_le_bytes();
        let count = tf.count.to_le_bytes();
        let device = tf.device | DEVICE_OBSOLETE | (drive as u8 * DEVICE_SECOND);
        self.command.write8(DEVICE, device);
        if tf.ext {
            self.command.write8(COUNT, count[1]);
            self.command.write8(LBA_LOW, lba[3]);
            self.command.write8(LBA_MID, lba[4]);
            self.command.write8(LBA_HIGH, lba[5]);
        }
        self.command.write8(COUNT, count[0]);
        self.command.write8(LBA_LOW, lba[0]);
        self.command.write8(LBA_MID, lba[1]);
        self.command.write8(LBA_HIGH, lba[2]);
        self.command.write8(COMMAND, tf.command);
    }

    /// The command is over: with DMA, its last bytes are in memory too.
    fn finished(&self, dma: bool) -> bool {
        let status = self.status();
        let moving = || self.bus_master.is_some_and(|bm| bm.read8(BM_STATUS) & BM_ACTIVE != 0);
        status & (STATUS_BSY | STATUS_DRQ) == 0
            && (!dma || status & (STATUS_ERR | STATUS_DF) != 0 || !moving())
    }

    fn stop_dma(&self) {
        if let Some(bm) = self.bus_master {
            bm.write8(BM_COMMAND, 0);
        }
    }

    /// Clear what the last command left in the bus master's status.
    fn clear_bus_master(&self) {
        if let Some(bm) = self.bus_master {
            let kept = bm.read8(BM_STATUS) & BM_DRIVE_BITS;
            bm.write8(BM_STATUS, kept | BM_INTR | BM_ERROR);
        }
    }

    /// A drive answers at `drive`: its registers keep what is written
    /// (Linux ata_devchk()).
    fn present(&self, drive: usize) -> bool {
        self.select(drive);
        for (count, lba) in [(0x55, 0xaa), (0xaa, 0x55), (0x55, 0xaa)] {
            self.command.write8(COUNT, count);
            self.command.write8(LBA_LOW, lba);
        }
        self.command.read8(COUNT) == 0x55 && self.command.read8(LBA_LOW) == 0xaa
    }
}

/// How a command failed.
#[derive(Clone, Copy)]
enum Fault {
    /// The drive ended it with this status and error register.
    Drive(u8, u8),
    /// The bus master could not reach memory.
    BusMaster,
    TimedOut,
}

impl Fault {
    /// Of the way the data went, not of the sectors.
    fn blames_dma(&self) -> bool {
        match self {
            Fault::Drive(_, error) => {
                error & ERROR_ICRC != 0 || error & (ERROR_UNC | ERROR_IDNF) == 0
            }
            Fault::BusMaster | Fault::TimedOut => true,
        }
    }
}

/// What the interrupt handler shares with the task that waits.
struct Link {
    registers: Option<Registers>,
    /// A command is out, and nobody has collected its result yet.
    waiting: bool,
    status: u8,
    bus_master: u8,
}

impl Link {
    /// Take the result of a command that ended; reading the status is the
    /// drive's acknowledgement.
    fn collect(&mut self) {
        let Some(regs) = self.registers else {
            return;
        };
        self.bus_master = regs.bus_master.map_or(0, |bm| bm.read8(BM_STATUS));
        regs.stop_dma();
        self.status = regs.command.read8(STATUS);
        regs.clear_bus_master();
        self.waiting = false;
    }
}

/// The memory of a channel's DMA.
struct Engine {
    table: DmaBuf,
    /// For what the bus master cannot reach.
    bounce: DmaBuf,
}

impl Engine {
    fn new() -> Option<Self> {
        let table = DmaBuf::zeroed(PRD_SIZE * PRD_MAX).ok()?;
        let bounce = DmaBuf::zeroed(MAX_BYTES).ok()?;
        let low = |buf: &DmaBuf| buf.phys(0) + buf.len() as u64 <= DMA_LIMIT;
        (low(&table) && low(&bounce)).then_some(Self { table, bounce })
    }

    /// The bus master takes even addresses below 4 GiB.
    fn reaches(data: &DmaTarget) -> bool {
        data.phys % 2 == 0 && data.phys + data.len as u64 <= DMA_LIMIT
    }

    /// Describe `len` bytes at `phys`, cut at every 64 KiB.
    fn describe(&mut self, mut phys: u64, len: u32) -> Result {
        let mut left = len as u64;
        let mut at = 0;
        while left > 0 {
            if at == PRD_MAX * PRD_SIZE {
                return Err(EINVAL);
            }
            let part = left.min(PRD_BOUNDARY - phys % PRD_BOUNDARY);
            left -= part;
            let end = if left == 0 { PRD_END } else { 0 };
            // A count of 0 is 64 KiB.
            self.table.write32(at, phys as u32);
            self.table.write32(at + 4, (part as u32 & 0xffff) | end);
            phys += part;
            at += PRD_SIZE;
        }
        dma::wmb();
        Ok(())
    }
}

struct Drive {
    id: Identity,
    dma: bool,
    faults: u32,
}

struct State {
    registers: Registers,
    engine: Option<Engine>,
    waiter: Waiter,
    selected: Option<usize>,
    drives: [Option<Drive>; DRIVES],
}

struct Channel {
    /// One command at a time: the drives share the registers.
    state: Mutex<Option<State>>,
    link: SpinLock<Link>,
    done: Completion,
    irq: Mutex<Option<Registration>>,
}

impl Handler for Channel {
    fn handle(&self) {
        let mut link = self.link.lock();
        let Some(regs) = link.registers else {
            return;
        };
        let ours = regs.bus_master.is_some_and(|bm| bm.read8(BM_STATUS) & BM_INTR != 0);
        if !ours {
            return;
        }
        if link.waiting {
            link.collect();
            self.done.complete();
        } else {
            let _ = regs.command.read8(STATUS);
            regs.clear_bus_master();
        }
    }
}

impl Channel {
    const fn new() -> Self {
        Self {
            state: Mutex::new(None),
            link: SpinLock::new(Link {
                registers: None,
                waiting: false,
                status: 0,
                bus_master: 0,
            }),
            done: Completion::new(),
            irq: Mutex::new(None),
        }
    }

    /// Give `tf` to the drive and wait for it to end, moving the data that
    /// the engine describes, if any.
    fn run(&self, st: &mut State, drive: usize, tf: &Taskfile, dma: Option<u8>) -> core::result::Result<(), Fault> {
        let regs = st.registers;

        self.done.reinit();
        regs.clear_bus_master();
        if let (Some(direction), Some(bm), Some(engine)) = (dma, regs.bus_master, &st.engine) {
            bm.write32(BM_PRD, engine.table.phys(0) as u32);
            bm.write8(BM_COMMAND, direction);
        }
        self.link.lock().waiting = true;
        regs.load(drive, tf);
        if let (Some(direction), Some(bm)) = (dma, regs.bus_master) {
            bm.write8(BM_COMMAND, direction | BM_START);
        }
        let was_polled = st.waiter.polled();
        if was_polled {
            regs.pause();
        }
        let ended = st.waiter.wait(&self.done, || regs.finished(dma.is_some()));
        if st.waiter.polled() && !was_polled {
            regs.control.write8(0, CONTROL_NIEN);
            klog::error(c"ata_piix", format_args!("interrupts do not arrive: polling"));
        }
        let mut link = self.link.lock();
        // The interrupt may have come while the wait was giving up.
        if link.waiting {
            if ended == Ended::TimedOut {
                link.waiting = false;
                return Err(Fault::TimedOut);
            }
            link.collect();
        }
        if link.status & STATUS_BAD != 0 {
            return Err(Fault::Drive(link.status, regs.command.read8(ERROR)));
        }
        if dma.is_some() && link.bus_master & BM_ERROR != 0 {
            return Err(Fault::BusMaster);
        }
        Ok(())
    }

    /// Wait for the drive to ask for, or offer, the next sector.
    fn data_ready(regs: &Registers, timeout_ms: u32) -> core::result::Result<(), Fault> {
        if !poll(timeout_ms, || regs.status() & STATUS_BSY == 0) {
            return Err(Fault::TimedOut);
        }
        let status = regs.command.read8(STATUS);
        if status & (STATUS_ERR | STATUS_DF) != 0 || status & STATUS_DRQ == 0 {
            return Err(Fault::Drive(status, regs.command.read8(ERROR)));
        }
        Ok(())
    }

    /// `tf` with the CPU moving each sector, polled.
    fn run_pio(st: &State, drive: usize, tf: &Taskfile, data: &DmaTarget, write: bool) -> core::result::Result<(), Fault> {
        let regs = st.registers;
        let mut words = [0u16; SECTOR_SIZE / 2];
        let mut bytes = [0u8; SECTOR_SIZE];

        regs.control.write8(0, CONTROL_NIEN);
        regs.load(drive, tf);
        for at in (0..data.len as usize).step_by(SECTOR_SIZE) {
            regs.pause();
            Self::data_ready(&regs, TIMEOUT_MS)?;
            if write {
                data.read_bytes(at, &mut bytes);
                for (word, pair) in words.iter_mut().zip(bytes.chunks_exact(2)) {
                    *word = u16::from_le_bytes([pair[0], pair[1]]);
                }
                regs.command.write16_rep(DATA, &words);
            } else {
                regs.command.read16_rep(DATA, &mut words);
                for (word, pair) in words.iter().zip(bytes.chunks_exact_mut(2)) {
                    pair.copy_from_slice(&word.to_le_bytes());
                }
                data.write_bytes(at, &bytes);
            }
        }
        regs.pause();
        if !poll(TIMEOUT_MS, || regs.status() & STATUS_BSY == 0) {
            return Err(Fault::TimedOut);
        }
        let status = regs.command.read8(STATUS);
        if status & STATUS_BAD != 0 {
            return Err(Fault::Drive(status, regs.command.read8(ERROR)));
        }
        if !st.waiter.polled() {
            regs.control.write8(0, 0);
        }
        Ok(())
    }

    fn attempt(&self, st: &mut State, drive: usize, op: Op, lba: u64, data: Option<DmaTarget>) -> Result<core::result::Result<(), Fault>> {
        let d = st.drives[drive].as_ref().ok_or(ENODEV)?;
        let how = if d.dma { Protocol::Dma } else { Protocol::Pio };
        let sectors = data.map_or(0, |d| d.len / SECTOR_SIZE as u32);
        let Some(tf) = d.id.taskfile(op, lba, sectors, how)? else {
            return Ok(Ok(()));
        };
        if st.selected != Some(drive) {
            st.registers.select(drive);
            st.selected = Some(drive);
        }
        if !st.registers.idle(TIMEOUT_MS) {
            return Ok(Err(Fault::TimedOut));
        }
        let Some(data) = data else {
            return Ok(self.run(st, drive, &tf, None));
        };
        let write = op == Op::Write;
        let Some(engine) = st.engine.as_mut().filter(|_| how == Protocol::Dma) else {
            return Ok(Self::run_pio(st, drive, &tf, &data, write));
        };
        let direct = Engine::reaches(&data);
        if direct {
            engine.describe(data.phys, data.len)?;
        } else {
            if write {
                data.copy_to(&mut engine.bounce);
            }
            engine.describe(engine.bounce.phys(0), data.len)?;
        }
        let direction = if write { 0 } else { BM_TO_MEMORY };
        let result = self.run(st, drive, &tf, Some(direction));
        if let (Ok(()), false, false, Some(engine)) = (&result, direct, write, &st.engine) {
            dma::rmb();
            data.copy_from(&engine.bounce);
        }
        Ok(result)
    }

    /// Bring the channel back after a command that failed.
    fn recover(&self, st: &mut State) {
        st.registers.stop_dma();
        st.selected = None;
        if !reset(&st.registers) {
            klog::error(c"ata_piix", format_args!("reset failed, channel disabled"));
            st.drives = [None, None];
            return;
        }
        st.registers.clear_bus_master();
        let control = if st.waiter.polled() { CONTROL_NIEN } else { 0 };
        st.registers.control.write8(0, control);
    }

    fn request(&self, drive: usize, op: Op, lba: u64, data: Option<DmaTarget>) -> Result {
        let mut guard = self.state.lock();
        let st = guard.as_mut().ok_or(ENODEV)?;
        let had_dma = st.drives[drive].as_ref().is_some_and(|d| d.dma);
        for _ in 0..ATTEMPTS {
            let Err(fault) = self.attempt(st, drive, op, lba, data)? else {
                if let Some(d) = st.drives[drive].as_mut() {
                    d.faults = 0;
                }
                return Ok(());
            };
            match fault {
                Fault::Drive(status, error) => klog::error(
                    c"ata_piix",
                    format_args!("drive {drive} sector {lba}: status {status:#x} error {error:#x}"),
                ),
                Fault::BusMaster => {
                    klog::error(c"ata_piix", format_args!("drive {drive}: bus master error"))
                }
                Fault::TimedOut => {
                    klog::error(c"ata_piix", format_args!("drive {drive} sector {lba}: timed out"))
                }
            }
            self.recover(st);
            let Some(d) = st.drives[drive].as_mut() else {
                break;
            };
            if d.dma && data.is_some() && fault.blames_dma() {
                d.faults += 1;
                if d.faults >= DMA_FAULTS_MAX {
                    d.dma = false;
                    klog::error(c"ata_piix", format_args!("drive {drive}: DMA fails, trying PIO"));
                }
            }
        }
        // PIO failed as well: DMA was not to blame.
        if let Some(d) = st.drives[drive].as_mut() {
            d.dma = had_dma;
            d.faults = 0;
        }
        Err(EIO)
    }
}

/// Reset both drives (Linux ata_sff_softreset()).
fn reset(regs: &Registers) -> bool {
    regs.control.write8(0, CONTROL_NIEN);
    regs.pause();
    regs.control.write8(0, CONTROL_NIEN | CONTROL_SRST);
    let _ = crate::clock::sleep_ms(1);
    regs.control.write8(0, CONTROL_NIEN);
    let _ = crate::clock::sleep_ms(2);
    poll(RESET_TIMEOUT_MS, || regs.status() & STATUS_BSY == 0)
}

/// Ask `drive` what it is. ENODEV: a CD-ROM.
fn identify(regs: &Registers, drive: usize) -> Result<Identity> {
    regs.select(drive);
    if !poll(IDENTIFY_TIMEOUT_MS, || regs.status() & STATUS_BSY == 0) {
        return Err(EIO);
    }
    // What a reset leaves here tells an ATA drive from a packet device.
    match (regs.command.read8(LBA_MID), regs.command.read8(LBA_HIGH)) {
        (0, 0) | (0x3c, 0xc3) => {}
        _ => return Err(ENODEV),
    }
    regs.load(drive, &Taskfile::IDENTIFY);
    regs.pause();
    if regs.status() == 0 || Channel::data_ready(regs, IDENTIFY_TIMEOUT_MS).is_err() {
        return Err(EIO);
    }
    let mut words = [0u16; SECTOR_SIZE / 2];
    let mut bytes = [0u8; SECTOR_SIZE];
    regs.command.read16_rep(DATA, &mut words);
    for (word, pair) in words.iter().zip(bytes.chunks_exact_mut(2)) {
        pair.copy_from_slice(&word.to_le_bytes());
    }
    regs.pause();
    let _ = regs.command.read8(STATUS);
    Identity::parse(&bytes)
}

struct Disk {
    channel: usize,
    drive: usize,
}

impl block::Device for Disk {
    fn read(&self, lba: u64, _sectors: u32, buf: DmaTarget) -> Result {
        CHANNEL[self.channel].request(self.drive, Op::Read, lba, Some(buf))
    }

    fn write(&self, lba: u64, _sectors: u32, buf: DmaTarget) -> Result {
        CHANNEL[self.channel].request(self.drive, Op::Write, lba, Some(buf))
    }

    fn flush(&self) -> Result {
        CHANNEL[self.channel].request(self.drive, Op::Flush, 0, None)
    }
}

static CHANNEL: [Channel; CHANNELS] = [const { Channel::new() }; CHANNELS];
static DISK: [[Disk; DRIVES]; CHANNELS] = [
    [Disk { channel: 0, drive: 0 }, Disk { channel: 0, drive: 1 }],
    [Disk { channel: 1, drive: 0 }, Disk { channel: 1, drive: 1 }],
];
/// Name and Linux major of each: two drives of 64 minors per channel.
const NAMES: [[&str; DRIVES]; CHANNELS] = [["hda", "hdb"], ["hdc", "hdd"]];
const MAJORS: [(u32, &core::ffi::CStr); CHANNELS] = [(3, c"ide0"), (22, c"ide1")];
const MINORS: u32 = 64;

/// Find the drives of channel `n` and offer them. Returns how many.
fn probe_channel(n: usize, regs: Registers, line: Option<u32>, parent: Option<Device>) -> Result<usize> {
    regs.control.write8(0, CONTROL_NIEN);
    if regs.status() == 0xff {
        return Err(ENODEV);
    }
    let present = [regs.present(0), regs.present(1)];
    let first = present.iter().position(|&there| there).ok_or(ENODEV)?;
    // The end of the reset shows in the status of a drive that is there: an
    // empty slot is never busy, and what is still busy hears no command.
    regs.select(first);
    if !reset(&regs) {
        klog::error(c"ata_piix", format_args!("channel {n}: no end of the reset"));
        return Err(ENODEV);
    }
    regs.command.claim(c"ata_piix");
    regs.control.claim(c"ata_piix");
    let simplex = n > 0 && regs.bus_master.is_some_and(|bm| bm.read8(BM_STATUS) & BM_SIMPLEX != 0);
    let engine = if regs.bus_master.is_some() && !simplex { Engine::new() } else { None };
    let mut found = [Err(ENODEV), Err(ENODEV)];
    for drive in 0..DRIVES {
        if present[drive] {
            found[drive] = identify(&regs, drive);
        }
    }
    let channel = &CHANNEL[n];
    channel.link.lock().registers = Some(regs);
    // Without a bus master there is no telling whose interrupt it is.
    let registration = line
        .filter(|_| regs.bus_master.is_some())
        .and_then(|line| irq::request(line, channel, c"ata_piix").ok());
    let polled = registration.is_none();
    *channel.irq.lock() = registration;
    regs.clear_bus_master();
    if !polled {
        regs.control.write8(0, 0);
    }
    for (id, name) in found.iter().zip(NAMES[n]) {
        if matches!(id, Err(err) if *err != ENODEV) {
            klog::error(c"ata_piix", format_args!("{name}: a drive that does not say what it is"));
        }
    }
    let found = found.map(Result::ok);
    let has_dma = engine.is_some();
    *channel.state.lock() = Some(State {
        registers: regs,
        engine,
        waiter: Waiter::new(polled),
        selected: None,
        drives: found.map(|id| id.map(|id| Drive { id, dma: id.dma && has_dma, faults: 0 })),
    });
    let mut count = 0;
    for (drive, id) in found.iter().enumerate() {
        let Some(id) = id else {
            continue;
        };
        let (major, major_name) = MAJORS[n];
        let numbers = Numbers {
            major,
            major_name,
            first_minor: drive as u32 * MINORS,
            minors: MINORS,
            parent,
        };
        let mode = if id.dma && has_dma { "DMA" } else { "PIO" };
        if id.register(&DISK[n][drive], NAMES[n][drive], numbers, c"ata_piix", mode).is_ok() {
            count += 1;
        }
    }
    Ok(count)
}

/// The registers and the interrupt line of channel `n` of `f`.
fn channel_of(f: &pci::Function, n: usize) -> Result<(Registers, Option<u32>)> {
    let (command, control, line) = LEGACY[n];
    let bar = 2 * n as u8;
    let bus_master = f
        .io_bar(BAR_BUS_MASTER)
        .filter(|_| f.class() & PROG_IF_BUS_MASTER != 0)
        .and_then(|port| Ports::map(port + n as u16 * BM_PORTS, BM_PORTS).ok());
    if f.class() & PROG_IF_NATIVE << (2 * n) == 0 {
        return Ok((registers(command, control, bus_master)?, Some(line)));
    }
    let command = f.io_bar(bar).ok_or(ENODEV)?;
    let control = f.io_bar(bar + 1).ok_or(ENODEV)? + NATIVE_CONTROL;
    Ok((registers(command, control, bus_master)?, f.irq_line()))
}

fn registers(command: u16, control: u16, bus_master: Option<Ports>) -> Result<Registers> {
    Ok(Registers {
        command: Ports::map(command, COMMAND_PORTS)?,
        control: Ports::map(control, 1)?,
        bus_master,
    })
}

c_fn! {
    /// Bind the first IDE controller, or the ISA ports of a machine that has
    /// none on PCI. Returns how many disks it has.
    fn ata_piix_probe() -> i32 {
        let ide = (0..=0xff).find_map(|prog_if| pci::by_class(CLASS_IDE << 8 | prog_if).next());
        let parent = ide.and_then(|f| f.sysfs_device());
        if let Some(f) = ide {
            f.enable_io();
        }
        let mut disks = 0;
        for n in 0..CHANNELS {
            let wired = match ide {
                Some(f) => channel_of(&f, n),
                None => registers(LEGACY[n].0, LEGACY[n].1, None).map(|r| (r, None)),
            };
            disks += wired
                .and_then(|(regs, line)| probe_channel(n, regs, line, parent))
                .unwrap_or(0);
        }
        if let Some(dev) = parent {
            let _ = dev.bind_driver(c"ata_piix");
        }
        disks as i32
    }
}
