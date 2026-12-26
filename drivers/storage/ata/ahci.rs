// SPDX-License-Identifier: GPL-3.0-only
//! AHCI 1.x host adapters (Linux ahci): each SATA disk is sda, sdb, ... in
//! the order of the adapters and their ports. One command in flight per
//! port, by DMA; its interrupt ends the wait. A port whose command fails is
//! restarted, and reset when that is not enough.

use core::sync::atomic::{AtomicUsize, Ordering};

use crate::block::{self, DmaTarget, Numbers, SECTOR_SIZE};
use crate::clock;
use crate::device::Device;
use crate::dma::{self, DmaBuf};
use crate::errno::{Result, EIO, ENODEV, ENOMEM, ENOSPC};
use crate::irq::{self, Handler, Msi, Registration};
use crate::klog;
use crate::libata::{
    poll, Ended, Identity, Op, Protocol, Taskfile, Waiter, ATTEMPTS, MAX_BYTES, STATUS_BAD,
    STATUS_BSY, STATUS_DRQ,
};
use crate::mmio::Regs;
use crate::pci;
use crate::sync::{Completion, Mutex, SpinLock};

const CLASS_AHCI: u32 = 0x010601;
const BAR_HBA: u8 = 5;
const MAX_HBAS: usize = 4;
/// What the block layer holds at most.
const MAX_DISKS: usize = 8;
const PORTS_PER_HBA: usize = 32;

// Generic host control.
const CAP: usize = 0x00;
const CAP_S64A: u32 = 1 << 31;
const GHC: usize = 0x04;
const GHC_RESET: u32 = 1 << 0;
const GHC_IE: u32 = 1 << 1;
const GHC_AE: u32 = 1 << 31;
const IS: usize = 0x08;
const PI: usize = 0x0c;
const CAP2: usize = 0x24;
const CAP2_BOH: u32 = 1 << 0;
const BOHC: usize = 0x28;
const BOHC_BIOS: u32 = 1 << 0;
const BOHC_OS: u32 = 1 << 1;
const PORT_BASE: usize = 0x100;
const PORT_SIZE: usize = 0x80;
const HBA_SIZE: usize = PORT_BASE + PORTS_PER_HBA * PORT_SIZE;

// Port registers.
const PX_CLB: usize = 0x00;
const PX_FB: usize = 0x08;
const PX_IS: usize = 0x10;
const PX_IE: usize = 0x14;
const PX_CMD: usize = 0x18;
const PX_TFD: usize = 0x20;
const PX_SIG: usize = 0x24;
const PX_SSTS: usize = 0x28;
const PX_SCTL: usize = 0x2c;
const PX_SERR: usize = 0x30;
const PX_CI: usize = 0x38;

const CMD_ST: u32 = 1 << 0;
const CMD_SPIN_UP: u32 = 1 << 1;
const CMD_POWER_ON: u32 = 1 << 2;
const CMD_FRE: u32 = 1 << 4;
const CMD_FR: u32 = 1 << 14;
const CMD_CR: u32 = 1 << 15;
const CMD_ICC_ACTIVE: u32 = 1 << 28;
/// Task file, host bus, interface and overflow errors.
const IS_ERRORS: u32 = 1 << 30 | 1 << 29 | 1 << 28 | 1 << 27 | 1 << 24;
/// A FIS that ends a command: register, PIO setup.
const IS_DONE: u32 = 1 << 0 | 1 << 1;
const DET_MASK: u32 = 0xf;
const DET_READY: u32 = 3;
const SCTL_RESET: u32 = 1;
/// No partial nor slumber power states.
const SCTL_NO_PM: u32 = 3 << 8;
const SIG_ATA: u32 = 0x0000_0101;

/// The memory of a port: command list, received FISes, one command table.
const RECEIVED_AT: usize = 0x400;
const TABLE_AT: usize = 0x500;
const PRDT_AT: usize = TABLE_AT + 0x80;
const MEMORY: usize = 0x800;
const SLOT: u32 = 1 << 0;

const FIS_H2D: u32 = 0x27;
const FIS_COMMAND: u32 = 1 << 15;
const FIS_DWORDS: u32 = 5;
const HEADER_WRITE: u32 = 1 << 6;
const HEADER_ONE_PRD: u32 = 1 << 16;
const PRD_INTERRUPT: u32 = 1 << 31;
const DMA32_LIMIT: u64 = 1 << 32;

const HBA_RESET_MS: u32 = 1_000;
const HANDOFF_MS: u32 = 2_000;
const ENGINE_STOP_MS: u32 = 500;
/// COMRESET lasts at least this long.
const COMRESET_MS: u32 = 2;
/// A disk that is there says so within 10 ms, and then links up.
const PRESENT_MS: u32 = 20;
const LINK_MS: u32 = 1_000;
/// A disk that spins up answers late.
const READY_MS: u32 = 30_000;

/// How a command failed: the interrupt status and the task file.
struct Fault {
    interrupts: u32,
    taskfile: u32,
    timed_out: bool,
}

/// What the interrupt handler shares with the task that waits.
struct Link {
    regs: Option<Regs>,
    waiting: bool,
    interrupts: u32,
    taskfile: u32,
}

impl Link {
    /// Take the result of a command that ended. False: it has not.
    fn collect(&mut self) -> bool {
        let Some(regs) = self.regs else {
            return false;
        };
        let interrupts = regs.read32(PX_IS);
        regs.write32(PX_IS, interrupts);
        if !self.waiting {
            return false;
        }
        if interrupts & IS_ERRORS == 0 && regs.read32(PX_CI) & SLOT != 0 {
            return false;
        }
        self.interrupts = interrupts;
        self.taskfile = regs.read32(PX_TFD);
        self.waiting = false;
        true
    }
}

struct State {
    regs: Regs,
    memory: DmaBuf,
    bounce: DmaBuf,
    /// The adapter addresses more than 4 GiB.
    wide: bool,
    waiter: Waiter,
    identity: Option<Identity>,
}

struct Port {
    state: Mutex<Option<State>>,
    link: SpinLock<Link>,
    done: Completion,
}

impl State {
    fn new(regs: Regs, wide: bool, polled: bool) -> Result<Self> {
        let memory = DmaBuf::zeroed(MEMORY)?;
        let bounce = DmaBuf::zeroed(MAX_BYTES)?;
        let low = |buf: &DmaBuf| buf.phys(0) + buf.len() as u64 <= DMA32_LIMIT;
        if !wide && !(low(&memory) && low(&bounce)) {
            return Err(ENOMEM);
        }
        Ok(Self {
            regs,
            memory,
            bounce,
            wide,
            waiter: Waiter::new(polled),
            identity: None,
        })
    }

    fn set_command(&self, clear: u32, set: u32) {
        self.regs.write32(PX_CMD, self.regs.read32(PX_CMD) & !clear | set);
    }

    /// Stop fetching commands (Linux ahci_stop_engine()).
    fn stop(&self) -> bool {
        self.set_command(CMD_ST, 0);
        poll(ENGINE_STOP_MS, || self.regs.read32(PX_CMD) & CMD_CR == 0)
    }

    fn start(&self) {
        self.set_command(0, CMD_ST);
    }

    /// Stop receiving too: the adapter leaves the port's memory alone.
    fn release(&self) -> bool {
        let stopped = self.stop();
        self.set_command(CMD_FRE, 0);
        stopped && poll(ENGINE_STOP_MS, || self.regs.read32(PX_CMD) & CMD_FR == 0)
    }

    /// Give the port its memory and let it receive.
    fn set_up(&self) -> Result {
        self.regs.write32(PX_IE, 0);
        if !self.release() {
            return Err(EIO);
        }
        self.regs.write64(PX_CLB, self.memory.phys(0));
        self.regs.write64(PX_FB, self.memory.phys(RECEIVED_AT));
        self.set_command(0, CMD_FRE | CMD_SPIN_UP | CMD_POWER_ON | CMD_ICC_ACTIVE);
        Ok(())
    }

    /// COMRESET the link and wait for the disk behind it (Linux
    /// sata_link_hardreset()). The command engine is stopped.
    fn reset(&self) -> Result {
        let linked = || self.regs.read32(PX_SSTS) & DET_MASK == DET_READY;
        self.regs.write32(PX_SCTL, SCTL_NO_PM | SCTL_RESET);
        let _ = clock::sleep_ms(COMRESET_MS);
        self.regs.write32(PX_SCTL, SCTL_NO_PM);
        let start = clock::uptime_ms();
        let silent = || {
            clock::since(start) >= PRESENT_MS && self.regs.read32(PX_SSTS) & DET_MASK == 0
        };
        if !poll(LINK_MS, || linked() || silent()) || !linked() {
            return Err(ENODEV);
        }
        self.regs.write32(PX_SERR, !0);
        self.regs.write32(PX_IS, !0);
        let idle = || self.regs.read32(PX_TFD) as u8 & (STATUS_BSY | STATUS_DRQ) == 0;
        if !poll(READY_MS, || idle() || !linked()) || !linked() {
            return Err(EIO);
        }
        Ok(())
    }

    /// Fill command slot 0: the FIS of `tf`, and where the data is.
    fn describe(&mut self, tf: &Taskfile, data: Option<(u64, u32)>, write: bool) {
        let lba = tf.lba as u32;
        let high = (tf.lba >> 24) as u32;
        let fis = [
            FIS_H2D | FIS_COMMAND | (tf.command as u32) << 16,
            lba & 0xff_ffff | (tf.device as u32) << 24,
            if tf.ext { high & 0xff_ffff } else { 0 },
            tf.count as u32,
            0,
        ];
        for (i, dword) in fis.iter().enumerate() {
            self.memory.write32(TABLE_AT + 4 * i, *dword);
        }
        let mut header = FIS_DWORDS;
        if let Some((phys, len)) = data {
            self.memory.write64(PRDT_AT, phys);
            self.memory.write32(PRDT_AT + 8, 0);
            self.memory.write32(PRDT_AT + 12, (len - 1) | PRD_INTERRUPT);
            header |= HEADER_ONE_PRD;
        }
        if write {
            header |= HEADER_WRITE;
        }
        let table = self.memory.phys(TABLE_AT);
        self.memory.write32(0, header);
        self.memory.write32(4, 0);
        self.memory.write64(8, table);
        dma::wmb();
    }

    /// After a failure: a stopped, clean, running port, or no disk.
    fn recover(&self, reset: bool) -> Result {
        let stopped = self.stop();
        let busy = self.regs.read32(PX_TFD) as u8 & (STATUS_BSY | STATUS_DRQ) != 0;
        if reset || busy || !stopped {
            self.reset()?;
        }
        if !self.stop() {
            return Err(EIO);
        }
        self.regs.write32(PX_SERR, !0);
        self.regs.write32(PX_IS, !0);
        self.start();
        Ok(())
    }
}

impl Port {
    const fn new() -> Self {
        Self {
            state: Mutex::new(None),
            // Taken under the adapter's lock by the interrupt handler.
            link: SpinLock::new_inner(Link {
                regs: None,
                waiting: false,
                interrupts: 0,
                taskfile: 0,
            }),
            done: Completion::new(),
        }
    }

    fn interrupt(&self) {
        let mut link = self.link.lock();
        if link.collect() {
            self.done.complete();
        }
    }

    /// Run the command in slot 0 and wait for it to end.
    fn run(&self, st: &mut State) -> core::result::Result<(), Fault> {
        let regs = st.regs;

        self.done.reinit();
        regs.write32(PX_IS, !0);
        self.link.lock().waiting = true;
        regs.write32(PX_CI, SLOT);
        let was_polled = st.waiter.polled();
        let ended = st.waiter.wait(&self.done, || {
            regs.read32(PX_CI) & SLOT == 0 || regs.read32(PX_IS) & IS_ERRORS != 0
        });
        if st.waiter.polled() && !was_polled {
            regs.write32(PX_IE, 0);
            klog::error(c"ahci", format_args!("interrupts do not arrive: polling"));
        }
        let mut link = self.link.lock();
        // The interrupt may have come while the wait was giving up.
        if link.waiting && !link.collect() {
            link.waiting = false;
            return Err(Fault {
                interrupts: regs.read32(PX_IS),
                taskfile: regs.read32(PX_TFD),
                timed_out: ended == Ended::TimedOut,
            });
        }
        if link.interrupts & IS_ERRORS != 0 || link.taskfile as u8 & STATUS_BAD != 0 {
            return Err(Fault {
                interrupts: link.interrupts,
                taskfile: link.taskfile,
                timed_out: false,
            });
        }
        Ok(())
    }

    fn request(&self, op: Op, lba: u64, data: Option<DmaTarget>) -> Result {
        let mut guard = self.state.lock();
        let st = guard.as_mut().ok_or(ENODEV)?;
        let id = st.identity.ok_or(ENODEV)?;
        let sectors = data.map_or(0, |d| d.len / SECTOR_SIZE as u32);
        let Some(tf) = id.taskfile(op, lba, sectors, Protocol::Dma)? else {
            return Ok(());
        };
        let write = op == Op::Write;
        // The adapter moves words, below 4 GiB unless it says otherwise.
        let bounced = data.filter(|d| {
            d.phys % 2 != 0 || !st.wide && d.phys + d.len as u64 > DMA32_LIMIT
        });
        for _ in 0..ATTEMPTS {
            if let Some(d) = bounced.filter(|_| write) {
                d.copy_to(&mut st.bounce);
            }
            let place = data.map(|d| {
                (if bounced.is_some() { st.bounce.phys(0) } else { d.phys }, d.len)
            });
            st.describe(&tf, place, write);
            let Err(fault) = self.run(st) else {
                if let Some(d) = bounced.filter(|_| !write) {
                    dma::rmb();
                    d.copy_from(&st.bounce);
                }
                return Ok(());
            };
            klog::error(
                c"ahci",
                format_args!(
                    "sector {lba}: {}, is {:#x} tfd {:#x}",
                    if fault.timed_out { "timed out" } else { "error" },
                    fault.interrupts,
                    fault.taskfile
                ),
            );
            if st.recover(fault.timed_out).is_err() {
                klog::error(c"ahci", format_args!("reset failed, disk disabled"));
                st.identity = None;
                break;
            }
        }
        Err(EIO)
    }

    /// Bring up the port at `regs` and ask its disk what it is.
    fn probe(&self, regs: Regs, wide: bool, polled: bool) -> Result<Identity> {
        let mut st = State::new(regs, wide, polled)?;
        let ready = st.set_up().and_then(|()| st.reset());
        let signature = regs.read32(PX_SIG);
        let result = ready.and_then(|()| {
            if signature != SIG_ATA {
                return Err(ENODEV);
            }
            self.link.lock().regs = Some(regs);
            st.start();
            if !polled {
                regs.write32(PX_IE, IS_DONE | IS_ERRORS);
            }
            let data = (st.bounce.phys(0), SECTOR_SIZE as u32);
            st.describe(&Taskfile::IDENTIFY, Some(data), false);
            self.run(&mut st).map_err(|_| EIO)?;
            dma::rmb();
            let mut sector = [0; SECTOR_SIZE];
            st.bounce.read_bytes(0, &mut sector);
            Identity::parse(&sector).and_then(|id| if id.dma { Ok(id) } else { Err(ENODEV) })
        });
        match result {
            Ok(id) => {
                st.identity = Some(id);
                *self.state.lock() = Some(st);
            }
            Err(_) => {
                regs.write32(PX_IE, 0);
                self.link.lock().regs = None;
                // Memory that the adapter may still write is not given back.
                if !st.release() {
                    core::mem::forget(st);
                }
            }
        }
        result
    }
}

impl block::Device for Port {
    fn read(&self, lba: u64, _sectors: u32, buf: DmaTarget) -> Result {
        self.request(Op::Read, lba, Some(buf))
    }

    fn write(&self, lba: u64, _sectors: u32, buf: DmaTarget) -> Result {
        self.request(Op::Write, lba, Some(buf))
    }

    fn flush(&self) -> Result {
        self.request(Op::Flush, 0, None)
    }
}

struct HbaLink {
    regs: Regs,
    ports: [Option<&'static Port>; PORTS_PER_HBA],
}

/// An adapter: its interrupt is that of all its ports.
struct Hba {
    link: SpinLock<Option<HbaLink>>,
    irq: Mutex<Option<(Registration, Option<Msi>)>>,
}

impl Hba {
    const fn new() -> Self {
        Self {
            link: SpinLock::new(None),
            irq: Mutex::new(None),
        }
    }

    /// Take a message, or the INTx line when it is nobody else's. Without
    /// either the ports are polled.
    fn request_irq(&'static self, f: &pci::Function) -> bool {
        let message = || -> Result<(Registration, Option<Msi>)> {
            let msi = Msi::alloc()?;
            let registration = irq::request(msi.irq(), self, c"ahci")?;
            f.enable_msi(&msi)?;
            Ok((registration, Some(msi)))
        };
        let line = || -> Result<(Registration, Option<Msi>)> {
            let line = f.irq_line().ok_or(ENODEV)?;
            Ok((irq::request(line, self, c"ahci")?, None))
        };
        let taken = message().or_else(|_| line()).ok();
        let got = taken.is_some();
        *self.irq.lock() = taken;
        got
    }
}

impl Handler for Hba {
    fn handle(&self) {
        let guard = self.link.lock();
        let Some(hba) = guard.as_ref() else {
            return;
        };
        let pending = hba.regs.read32(IS);
        for (n, port) in hba.ports.iter().enumerate() {
            if pending & 1 << n == 0 {
                continue;
            }
            if let Some(port) = port {
                port.interrupt();
            }
        }
        // After the ports: their status feeds this one.
        hba.regs.write32(IS, pending);
    }
}

static HBAS: [Hba; MAX_HBAS] = [const { Hba::new() }; MAX_HBAS];
static PORTS: [Port; MAX_DISKS] = [const { Port::new() }; MAX_DISKS];
static FOUND: AtomicUsize = AtomicUsize::new(0);

/// Take the adapter from the firmware and reset it. Returns the ports it
/// has (Linux ahci_save_initial_config(), ahci_reset_controller()).
fn reset_hba(regs: &Regs) -> Result<u32> {
    if regs.read32(CAP2) & CAP2_BOH != 0 {
        regs.write32(BOHC, regs.read32(BOHC) | BOHC_OS);
        if !poll(HANDOFF_MS, || regs.read32(BOHC) & BOHC_BIOS == 0) {
            klog::error(c"ahci", format_args!("the firmware keeps the adapter"));
        }
    }
    regs.write32(GHC, GHC_AE);
    // The firmware's note of the ports there are: a reset may lose it.
    let ports = regs.read32(PI);
    regs.write32(GHC, GHC_AE | GHC_RESET);
    if !poll(HBA_RESET_MS, || regs.read32(GHC) & GHC_RESET == 0) {
        return Err(EIO);
    }
    regs.write32(GHC, GHC_AE);
    if regs.read32(PI) == 0 {
        regs.write32(PI, ports);
    }
    match regs.read32(PI) {
        0 | u32::MAX => Err(ENODEV),
        ports => Ok(ports),
    }
}

/// Offer the disk of `port` under the next name.
fn register(port: &'static Port, id: &Identity, n: usize, parent: Option<Device>) -> Result {
    let name = [b's', b'd', b'a' + n as u8];
    let name = core::str::from_utf8(&name).map_err(|_| EIO)?;
    let numbers = Numbers {
        major: 8,
        major_name: c"sd",
        first_minor: 0,
        minors: 16,
        parent,
    };
    id.register(port, name, numbers, c"ahci", "DMA")
}

fn probe(hba: &'static Hba, f: &pci::Function) -> Result {
    let regs = Regs::map(f.bar(BAR_HBA).ok_or(ENODEV)?, HBA_SIZE)?;
    f.enable();
    let implemented = reset_hba(&regs)?;
    let wide = regs.read32(CAP) & CAP_S64A != 0;
    *hba.link.lock() = Some(HbaLink { regs, ports: [None; PORTS_PER_HBA] });
    let polled = !hba.request_irq(f);
    if !polled {
        regs.write32(IS, !0);
        regs.write32(GHC, GHC_AE | GHC_IE);
    }
    let parent = f.sysfs_device();
    if let Some(dev) = parent {
        let _ = dev.bind_driver(c"ahci");
    }
    for n in (0..PORTS_PER_HBA).filter(|n| implemented & 1 << n != 0) {
        let disk = FOUND.load(Ordering::Relaxed);
        let port = PORTS.get(disk).ok_or(ENOSPC)?;
        let Some(port_regs) = regs.sub(PORT_BASE + n * PORT_SIZE, PORT_SIZE) else {
            break;
        };
        if let Some(link) = hba.link.lock().as_mut() {
            link.ports[n] = Some(port);
        }
        let Ok(id) = port.probe(port_regs, wide, polled) else {
            if let Some(link) = hba.link.lock().as_mut() {
                link.ports[n] = None;
            }
            continue;
        };
        FOUND.store(disk + 1, Ordering::Relaxed);
        register(port, &id, disk, parent)?;
    }
    Ok(())
}

c_fn! {
    /// Bind every AHCI adapter. Returns how many disks they have.
    fn ahci_probe() -> i32 {
        for (hba, f) in HBAS.iter().zip(pci::by_class(CLASS_AHCI)) {
            if let Err(err) = probe(hba, &f) {
                klog::error(c"ahci", format_args!("adapter not used: {}", err.to_c()));
            }
        }
        FOUND.load(Ordering::Relaxed) as i32
    }
}
