// SPDX-License-Identifier: GPL-3.0-only
//! xHCI controller: the devices on its ports at boot, and the reports of the
//! keyboards and pointers among them. A controller with none of those is left
//! stopped. No hubs, and no devices plugged in later.

use core::fmt::Write;
use core::sync::atomic::{AtomicUsize, Ordering};

use crate::clock;
use crate::dma::{self, DmaBuf};
use crate::errno::{Result, EINVAL, EIO, ENODEV, ENOMEM, ENOSPC, ENXIO, EPIPE, ETIMEDOUT};
use crate::heap::KVec;
use crate::hid;
use crate::input::{Builder, Id, InputDev};
use crate::irq::{self, Handler, Msi, Registration};
use crate::klog;
use crate::mmio::Regs;
use crate::pci::{self, Msix};
use crate::sync::SpinLock;
use crate::text::Text;

pub const DESCRIPTOR_SIZE: usize = 18;

/// The registers this driver uses are in the first 64 KiB of the BAR.
const REGS_SIZE: usize = 0x10000;

const CAP_HCSPARAMS1: usize = 0x04;
const CAP_HCSPARAMS2: usize = 0x08;
const CAP_HCCPARAMS1: usize = 0x10;
const CAP_DBOFF: usize = 0x14;
const CAP_RTSOFF: usize = 0x18;
const HCC_ADDRESS_64: u32 = 1 << 0;
const HCC_CONTEXT_64: u32 = 1 << 2;

/// The extended capability by which the firmware gives the controller away.
const EXT_LEGACY: u32 = 1;
const EXT_MAX: usize = 64;
const LEGACY_BIOS_OWNED: u32 = 1 << 16;
const LEGACY_OS_OWNED: u32 = 1 << 24;
const LEGACY_CONTROL: usize = 4;
const LEGACY_SMI_ENABLES: u32 = 1 << 0 | 1 << 4 | 7 << 13;
/// Ones clear them.
const LEGACY_SMI_EVENTS: u32 = 7 << 29;
const LEGACY_MS: u32 = 1000;

const OP_USBCMD: usize = 0x00;
const OP_USBSTS: usize = 0x04;
const OP_PAGESIZE: usize = 0x08;
const OP_CRCR: usize = 0x18;
const OP_DCBAAP: usize = 0x30;
const OP_CONFIG: usize = 0x38;
const OP_PORTSC: usize = 0x400;
const PORT_SIZE: usize = 0x10;
const PORTS_MAX: usize = 255;
const CMD_RUN: u32 = 1 << 0;
const CMD_RESET: u32 = 1 << 1;
const CMD_INTERRUPTS: u32 = 1 << 2;
const STS_HALTED: u32 = 1 << 0;
const STS_INTERRUPT: u32 = 1 << 3;
const STS_NOT_READY: u32 = 1 << 11;
const RESET_MS: u32 = 1000;
/// Linux XHCI_CMD_DEFAULT_TIMEOUT: a device has that long for its address.
const COMMAND_MS: u32 = 5000;
const CONTROL_MS: u32 = 500;

const PORT_CONNECTED: u32 = 1 << 0;
const PORT_ENABLED: u32 = 1 << 1;
const PORT_RESET: u32 = 1 << 4;
const PORT_POWER: u32 = 1 << 9;
const PORT_RESET_CHANGE: u32 = 1 << 21;
/// Written as ones these clear a change or disable the port.
const PORT_WRITE_ONE: u32 = PORT_ENABLED | 0x7f << 17;
/// USB 2.0, 7.1.7.3 and 7.1.7.5: a connection is stable, a reset is over.
const DEBOUNCE_MS: u32 = 100;
const RESET_RECOVERY_MS: u32 = 10;

/// Interrupter 0, from the runtime registers on.
const RT_IMAN: usize = 0x20;
const RT_IMOD: usize = 0x24;
const RT_ERSTSZ: usize = 0x28;
const RT_ERSTBA: usize = 0x30;
const RT_ERDP: usize = 0x38;
const RT_SIZE: usize = 0x40;
const IMAN_PENDING: u32 = 1 << 0;
const IMAN_ENABLE: u32 = 1 << 1;
/// At most one interrupt every 40 us, in units of 250 ns.
const IMOD_40US: u32 = 160;
const ERDP_BUSY: u64 = 1 << 3;

const SLOTS: usize = 256;
const PAGE: usize = 4096;

const TRB_SIZE: usize = 16;
const RING_TRBS: usize = 64;
const EVENT_TRBS: usize = 256;
const TRB_CYCLE: u32 = 1 << 0;
const TRB_TOGGLE: u32 = 1 << 1;
const TRB_SHORT_OK: u32 = 1 << 2;
const TRB_INTERRUPT: u32 = 1 << 5;
const TRB_IMMEDIATE: u32 = 1 << 6;
const TRB_IN: u32 = 1 << 16;
const SETUP_IN_DATA: u32 = 3 << 16;

const TYPE_NORMAL: u32 = 1;
const TYPE_SETUP: u32 = 2;
const TYPE_DATA: u32 = 3;
const TYPE_STATUS: u32 = 4;
const TYPE_LINK: u32 = 6;
const TYPE_ENABLE_SLOT: u32 = 9;
const TYPE_DISABLE_SLOT: u32 = 10;
const TYPE_ADDRESS_DEVICE: u32 = 11;
const TYPE_CONFIGURE: u32 = 12;
const TYPE_EVALUATE: u32 = 13;
const TYPE_RESET_ENDPOINT: u32 = 14;
const TYPE_STOP_ENDPOINT: u32 = 15;
const TYPE_SET_DEQUEUE: u32 = 16;
const TYPE_TRANSFER_EVENT: u32 = 32;
const TYPE_COMMAND_EVENT: u32 = 33;

const CODE_SUCCESS: u32 = 1;
const CODE_STALL: u32 = 6;
const CODE_SHORT_PACKET: u32 = 13;

const EP_CONTROL: u32 = 4;
const EP_INTERRUPT_IN: u32 = 7;
/// Retries before an endpoint halts.
const EP_ERRORS: u32 = 3 << 1;
const CONTROL_DCI: u32 = 1;

const SPEED_FULL: u32 = 1;
const SPEED_LOW: u32 = 2;
const SPEED_HIGH: u32 = 3;

// USB 2.0, chapter 9, and HID 1.11, chapter 7.
const REQ_IN: u8 = 0x80;
const REQ_CLASS: u8 = 0x20;
const REQ_INTERFACE: u8 = 0x01;
const GET_DESCRIPTOR: u8 = 0x06;
const SET_CONFIGURATION: u8 = 0x09;
const HID_SET_IDLE: u8 = 0x0a;
const DESC_DEVICE: u8 = 1;
const DESC_CONFIG: u8 = 2;
const DESC_STRING: u8 = 3;
const DESC_INTERFACE: u8 = 4;
const DESC_ENDPOINT: u8 = 5;
const DESC_HID: u8 = 0x21;
const DESC_REPORT: u8 = 0x22;
const CONFIG_HEADER: usize = 9;
const CLASS_HID: u8 = 3;
const ENDPOINT_INTERRUPT: u8 = 3;
const LANG_ENGLISH_US: u16 = 0x0409;
const BUS_USB: u16 = 0x03;
/// Linux HID_MAX_DESCRIPTOR_SIZE.
const CONTROL_DATA: usize = 4096;
const REPORT_MAX: usize = 1024;
const INTERFACES_MAX: usize = 8;
const NAME_MAX: usize = 128;

/// Reports that an endpoint has room for at a time.
const REPORTS_QUEUED: usize = 16;

const MAX_CARDS: usize = 4;

/// The device behind a port.
pub struct Device {
    pub port: u32,
    pub descriptor: [u8; DESCRIPTOR_SIZE],
}

struct Event {
    kind: u32,
    /// Which TRB it is about.
    trb: u64,
    code: u32,
    /// Bytes of it that were not transferred.
    residual: usize,
    endpoint: u32,
    slot: u32,
}

/// Wait up to `ms` for `done`.
fn wait(ms: u32, mut done: impl FnMut() -> bool) -> Result {
    let start = clock::uptime_ms();

    while !done() {
        if clock::since(start) >= ms {
            return Err(ETIMEDOUT);
        }
        clock::sleep_ms(1)?;
    }
    Ok(())
}

/// Which memory the controller reaches.
#[derive(Clone, Copy)]
struct Dma {
    /// It has 64-bit addresses, and not 32-bit ones.
    wide: bool,
}

impl Dma {
    fn zeroed(self, len: usize) -> Result<DmaBuf> {
        let buf = DmaBuf::zeroed(len)?;

        // It would drop the high half, and write to memory of somebody else.
        if !self.wide && buf.phys(len - 1) >> 32 != 0 {
            return Err(ENOMEM);
        }
        Ok(buf)
    }
}

/// TRBs that the driver makes. The last one is a link to the first.
struct Ring {
    buf: DmaBuf,
    next: usize,
    cycle: u32,
}

impl Ring {
    fn new(dma: Dma) -> Result<Self> {
        Ok(Self {
            buf: dma.zeroed(RING_TRBS * TRB_SIZE)?,
            next: 0,
            cycle: TRB_CYCLE,
        })
    }

    fn put(&mut self, param: u64, status: u32, control: u32) {
        let at = self.next * TRB_SIZE;

        self.buf.write64(at, param);
        self.buf.write32(at + 8, status);
        // The cycle bit hands the TRB over: it goes last.
        dma::wmb();
        self.buf.write32(at + 12, control | self.cycle);
    }

    /// Add a TRB: its address.
    fn push(&mut self, param: u64, status: u32, kind: u32, flags: u32) -> u64 {
        let at = self.buf.phys(self.next * TRB_SIZE);

        self.put(param, status, kind << 10 | flags);
        self.next += 1;
        if self.next == RING_TRBS - 1 {
            self.put(self.buf.phys(0), 0, TYPE_LINK << 10 | TRB_TOGGLE);
            self.next = 0;
            self.cycle ^= TRB_CYCLE;
        }
        at
    }

    /// Where the controller has to go on reading.
    fn dequeue(&self) -> u64 {
        self.buf.phys(self.next * TRB_SIZE) | self.cycle as u64
    }

    /// Which TRB is at `address`.
    fn index(&self, address: u64) -> Option<usize> {
        let index = address.checked_sub(self.buf.phys(0))? as usize / TRB_SIZE;

        (index < RING_TRBS - 1).then_some(index)
    }
}

/// What the controller reads and writes on its own while it runs.
struct Memory {
    slots: DmaBuf,
    commands: Ring,
    events: DmaBuf,
    segments: DmaBuf,
    input: DmaBuf,
    data: DmaBuf,
    /// Pages that it asked for, whose addresses are in the list, and rings
    /// that nobody uses.
    scratch: KVec<DmaBuf>,
    scratch_list: Option<DmaBuf>,
}

impl Memory {
    fn new(dma: Dma, context: usize, scratch: usize) -> Result<Self> {
        let mut mem = Self {
            slots: dma.zeroed(SLOTS * 8)?,
            commands: Ring::new(dma)?,
            events: dma.zeroed(EVENT_TRBS * TRB_SIZE)?,
            segments: dma.zeroed(16)?,
            input: dma.zeroed(context * 33)?,
            data: dma.zeroed(CONTROL_DATA)?,
            scratch: KVec::new(),
            scratch_list: None,
        };

        if scratch > 0 {
            let mut list = dma.zeroed(scratch * 8)?;
            for i in 0..scratch {
                let page = dma.zeroed(PAGE)?;
                list.write64(i * 8, page.phys(0));
                mem.scratch.push(page)?;
            }
            mem.slots.write64(0, list.phys(0));
            mem.scratch_list = Some(list);
        }
        Ok(mem)
    }
}

/// A device with an address.
struct Slot {
    id: u32,
    output: DmaBuf,
    control: Ring,
    port: usize,
    speed: u32,
}

/// A HID interface, as the configuration describes it.
#[derive(Clone, Copy)]
struct Interface {
    number: u8,
    version: u16,
    report_len: u16,
    endpoint: u8,
    packet: u16,
    interval: u8,
}

/// An interface whose reports become input events.
struct Hid {
    slot: u32,
    dci: u32,
    ring: Ring,
    /// Room for a report beside each TRB of the ring.
    data: DmaBuf,
    stride: usize,
    len: usize,
    reports: hid::Reports,
    dev: InputDev,
    failed: bool,
}

impl Hid {
    /// Let the device write one more report.
    fn queue(&mut self) {
        let at = self.data.phys(self.ring.next * self.stride);

        self.ring.push(at, self.len as u32, TYPE_NORMAL, TRB_INTERRUPT | TRB_SHORT_OK);
    }
}

struct Xhci {
    op: Regs,
    runtime: Regs,
    doorbells: Regs,
    ports: usize,
    max_slots: u32,
    context: usize,
    dma: Dma,
    /// It left a command without an answer: it gets no more of them.
    dead: bool,
    mem: Memory,
    slots: KVec<Slot>,
    hids: KVec<Hid>,
    parent: Option<crate::device::Device>,
    event: usize,
    event_cycle: u32,
    /// It raises a line that other cards may share, not a message.
    line: bool,
}

/// Dropped in this order: the handler goes before its message's IRQ.
struct Irq {
    _registration: Registration,
    message: Option<(Msi, Option<Msix>)>,
}

/// A controller that is left running.
struct Card {
    xhci: SpinLock<Option<Xhci>>,
    irq: SpinLock<Option<Irq>>,
}

static CARDS: [Card; MAX_CARDS] =
    [const { Card { xhci: SpinLock::new(None), irq: SpinLock::new(None) } }; MAX_CARDS];
static NEXT: AtomicUsize = AtomicUsize::new(0);

impl Handler for Card {
    /// The events go to the input core after the lock is dropped, as those
    /// of virtio-input do: the core's own lock ranks above it.
    fn handle(&self) {
        if !self.xhci.lock().as_ref().is_some_and(Xhci::raised) {
            return;
        }
        loop {
            let mut events = hid::Events::new();
            let dev = match self.xhci.lock().as_mut() {
                Some(xhci) => xhci.next_report(&mut events),
                None => return,
            };
            let Some(dev) = dev else {
                return;
            };
            for event in events.as_slice() {
                dev.event(event.ty, event.code, event.value);
            }
        }
    }
}

fn halt(op: &Regs) -> Result {
    op.write32(OP_USBCMD, op.read32(OP_USBCMD) & !(CMD_RUN | CMD_INTERRUPTS));
    wait(200, || op.read32(OP_USBSTS) & STS_HALTED != 0)
}

fn reset(op: &Regs) -> Result {
    // Until it is ready, its registers may not be written.
    wait(RESET_MS, || op.read32(OP_USBSTS) & STS_NOT_READY == 0)?;
    halt(op)?;
    op.write32(OP_USBCMD, CMD_RESET);
    // Linux xhci_reset(): some Intel controllers hang the machine when a
    // register is read within 1 ms of this.
    clock::sleep_ms(1)?;
    wait(RESET_MS, || {
        op.read32(OP_USBCMD) & CMD_RESET == 0 && op.read32(OP_USBSTS) & STS_NOT_READY == 0
    })
}

/// Take the controller from the firmware, which may be using it to show a
/// USB keyboard as a PS/2 one.
fn take_from_firmware(regs: &Regs) {
    let mut at = (regs.read32(CAP_HCCPARAMS1) >> 16) as usize * 4;

    for _ in 0..EXT_MAX {
        let cap = regs.read32(at);

        if at == 0 || cap == !0 {
            return;
        }
        if cap & 0xff == EXT_LEGACY {
            if cap & LEGACY_BIOS_OWNED != 0 {
                regs.write32(at, cap | LEGACY_OS_OWNED);
                if wait(LEGACY_MS, || regs.read32(at) & LEGACY_BIOS_OWNED == 0).is_err() {
                    klog::error(c"USB", format_args!("xHCI: the firmware does not let go"));
                    regs.write32(at, cap & !LEGACY_BIOS_OWNED | LEGACY_OS_OWNED);
                }
            }
            let control = regs.read32(at + LEGACY_CONTROL) & !LEGACY_SMI_ENABLES;
            regs.write32(at + LEGACY_CONTROL, control | LEGACY_SMI_EVENTS);
            return;
        }
        let next = (cap >> 8 & 0xff) as usize * 4;
        if next == 0 {
            return;
        }
        at += next;
    }
}

/// The largest packet of endpoint 0, before the device says it.
fn control_packet(speed: u32) -> u32 {
    match speed {
        SPEED_FULL | SPEED_LOW => 8,
        SPEED_HIGH => 64,
        _ => 512,
    }
}

/// bInterval as the exponent of a period in units of 125 us.
fn interval(speed: u32, interval: u8) -> u32 {
    if matches!(speed, SPEED_FULL | SPEED_LOW) {
        // In frames of 1 ms: the power of two that is not above.
        (interval.max(1) as u32 * 8).ilog2().clamp(3, 10)
    } else {
        interval.clamp(1, 16) as u32 - 1
    }
}

/// The descriptors in `bytes`: the type of each, and all of it.
fn descriptors(bytes: &[u8]) -> impl Iterator<Item = (u8, &[u8])> {
    let mut rest = bytes;

    core::iter::from_fn(move || {
        let len = *rest.first()? as usize;
        let kind = *rest.get(1)?;
        // A descriptor is its length and its type at least: a shorter one
        // would never end the walk.
        let whole = rest.get(..len).filter(|_| len >= 2)?;

        rest = rest.get(len..)?;
        Some((kind, whole))
    })
}

fn word(bytes: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_le_bytes([*bytes.get(at)?, *bytes.get(at + 1)?]))
}

/// The HID interfaces of a configuration that have an interrupt endpoint.
fn hid_interfaces(config: &[u8]) -> Result<KVec<Interface>> {
    let mut found = KVec::new();
    let mut open: Option<Interface> = None;

    for (kind, desc) in descriptors(config) {
        match kind {
            // The first setting of each interface: nobody asks for another.
            DESC_INTERFACE => {
                open = match (desc.get(2), desc.get(3), desc.get(5)) {
                    (Some(&number), Some(0), Some(&CLASS_HID)) => Some(Interface {
                        number,
                        version: 0,
                        report_len: 0,
                        endpoint: 0,
                        packet: 0,
                        interval: 0,
                    }),
                    _ => None,
                }
            }
            DESC_HID => {
                if let (Some(hid), Some(&DESC_REPORT)) = (open.as_mut(), desc.get(6)) {
                    hid.version = word(desc, 2).unwrap_or(0);
                    hid.report_len = word(desc, 7).unwrap_or(0);
                }
            }
            DESC_ENDPOINT => {
                let (Some(&address), Some(&kind), Some(packet), Some(&interval)) =
                    (desc.get(2), desc.get(3), word(desc, 4), desc.get(6))
                else {
                    continue;
                };
                let ours = address & REQ_IN != 0 && address & 0xf != 0 && kind & 3 == ENDPOINT_INTERRUPT;
                if !ours || packet & 0x7ff == 0 || found.len() >= INTERFACES_MAX {
                    continue;
                }
                if let Some(hid) = open.take_if(|hid| hid.report_len != 0) {
                    found.push(Interface { endpoint: address & 0xf, packet, interval, ..hid })?;
                }
            }
            _ => {}
        }
    }
    Ok(found)
}

impl Xhci {
    fn start(&mut self) {
        let mem = &mut self.mem;

        mem.segments.write64(0, mem.events.phys(0));
        mem.segments.write32(8, EVENT_TRBS as u32);
        dma::wmb();
        self.op.write32(OP_CONFIG, self.max_slots);
        self.op.write64(OP_DCBAAP, mem.slots.phys(0));
        self.op.write64(OP_CRCR, mem.commands.dequeue());
        self.runtime.write32(RT_ERSTSZ, 1);
        self.runtime.write64(RT_ERDP, mem.events.phys(0));
        self.runtime.write64(RT_ERSTBA, mem.segments.phys(0));
        self.op.write32(OP_USBCMD, self.op.read32(OP_USBCMD) | CMD_RUN);
    }

    /// The next event, if there is one.
    fn poll_event(&mut self) -> Option<Event> {
        let at = self.event * TRB_SIZE;
        let events = &self.mem.events;
        let control = events.read32(at + 12);

        if control & TRB_CYCLE != self.event_cycle {
            return None;
        }
        dma::rmb();
        let status = events.read32(at + 8);
        let trb = events.read32(at) as u64 | (events.read32(at + 4) as u64) << 32;

        self.event += 1;
        if self.event == EVENT_TRBS {
            self.event = 0;
            self.event_cycle ^= TRB_CYCLE;
        }
        Some(Event {
            kind: control >> 10 & 0x3f,
            trb,
            code: status >> 24,
            residual: (status & 0xff_ffff) as usize,
            endpoint: control >> 16 & 0x1f,
            slot: control >> 24,
        })
    }

    /// The events up to here were read: their room is free, and new ones
    /// interrupt again.
    fn events_read(&self) {
        let next = self.mem.events.phys(self.event * TRB_SIZE);

        self.runtime.write64(RT_ERDP, next | ERDP_BUSY);
    }

    /// The first event that is `ours`; the others are not for anybody.
    fn wait_event(&mut self, ms: u32, ours: impl Fn(&Event) -> bool) -> Result<Event> {
        let mut found = None;

        wait(ms, || {
            // No more than a ring of them at a time: then the clock.
            for _ in 0..EVENT_TRBS {
                match self.poll_event() {
                    Some(event) if ours(&event) => {
                        found = Some(event);
                        break;
                    }
                    Some(_) => continue,
                    None => break,
                }
            }
            self.events_read();
            found.is_some()
        })?;
        found.ok_or(EIO)
    }

    /// Run a command: the slot that its completion names.
    fn command(&mut self, param: u64, kind: u32, flags: u32) -> Result<u32> {
        if self.dead {
            return Err(EIO);
        }
        let trb = self.mem.commands.push(param, 0, kind, flags);

        self.doorbells.write32(0, 0);
        let event = self
            .wait_event(COMMAND_MS, |event| event.kind == TYPE_COMMAND_EVENT && event.trb == trb)
            .inspect_err(|_| self.dead = true)?;
        if event.code != CODE_SUCCESS {
            return Err(EIO);
        }
        Ok(event.slot)
    }

    fn port_status(&self, port: usize) -> u32 {
        self.op.read32(OP_PORTSC + (port - 1) * PORT_SIZE)
    }

    fn port_set(&self, port: usize, bits: u32) {
        let keep = self.port_status(port) & !PORT_WRITE_ONE;

        self.op.write32(OP_PORTSC + (port - 1) * PORT_SIZE, keep | bits);
    }

    /// Power every port, and let the devices on them connect.
    fn power_ports(&self) -> Result {
        for port in 1..=self.ports {
            if self.port_status(port) & PORT_POWER == 0 {
                self.port_set(port, PORT_POWER);
            }
        }
        clock::sleep_ms(DEBOUNCE_MS)
    }

    /// Reset a port with a device: the speed of it.
    fn reset_port(&self, port: usize) -> Result<u32> {
        self.port_set(port, PORT_RESET);
        wait(200, || self.port_status(port) & PORT_RESET_CHANGE != 0)?;
        self.port_set(port, PORT_RESET_CHANGE);
        clock::sleep_ms(RESET_RECOVERY_MS)?;
        Ok(self.port_status(port) >> 10 & 0xf)
    }

    /// Clear the input context, and say which contexts in it count.
    fn input_context(&mut self, add: u32) -> &mut DmaBuf {
        let input = &mut self.mem.input;

        for at in (0..self.context * 33).step_by(4) {
            input.write32(at, 0);
        }
        input.write32(4, add);
        input
    }

    /// Give the device on `port` an address. `slots` has room for it.
    fn address(&mut self, port: usize, speed: u32) -> Result<Slot> {
        let slot = Slot {
            id: self.command(0, TYPE_ENABLE_SLOT, 0)?,
            output: self.dma.zeroed(self.context * 32)?,
            control: Ring::new(self.dma)?,
            port,
            speed,
        };

        if slot.id == 0 || slot.id > self.max_slots {
            return Err(EIO);
        }
        let context = self.context;
        let input = self.input_context(0x3);
        input.write32(context, 1 << 27 | speed << 20);
        input.write32(context + 4, (port as u32) << 16);
        input.write32(context * 2 + 4, EP_ERRORS | EP_CONTROL << 3 | control_packet(speed) << 16);
        input.write64(context * 2 + 8, slot.control.dequeue());
        input.write32(context * 2 + 16, 8);
        let input = input.phys(0);

        self.mem.slots.write64(slot.id as usize * 8, slot.output.phys(0));
        dma::wmb();
        if let Err(err) = self.command(input, TYPE_ADDRESS_DEVICE, slot.id << 24) {
            self.disable(slot);
            return Err(err);
        }
        Ok(slot)
    }

    /// Forget a device. The controller may still have its memory if it does
    /// not answer: that is kept, where `slots` has room for it, until the
    /// controller is reset.
    fn disable(&mut self, slot: Slot) {
        if self.command(0, TYPE_DISABLE_SLOT, slot.id << 24).is_ok() {
            self.mem.slots.write64(slot.id as usize * 8, 0);
        } else if let Err(err) = self.slots.push(slot) {
            klog::error(c"USB", format_args!("xHCI: {err:?}"));
        }
    }

    /// A control transfer; what an IN one read is in `mem.data`: its length.
    fn control(&mut self, slot: &mut Slot, kind: u8, request: u8, value: u16, index: u16, len: usize) -> Result<usize> {
        let setup = kind as u64
            | (request as u64) << 8
            | (value as u64) << 16
            | (index as u64) << 32
            | (len as u64) << 48;
        let mut read = 0;
        let mut data = None;

        if len > CONTROL_DATA {
            return Err(EINVAL);
        }
        let ring = &mut slot.control;
        let stage = if len > 0 { SETUP_IN_DATA } else { 0 };
        ring.push(setup, 8, TYPE_SETUP, TRB_IMMEDIATE | stage);
        if len > 0 {
            let flags = TRB_IN | TRB_SHORT_OK | TRB_INTERRUPT;
            data = Some(ring.push(self.mem.data.phys(0), len as u32, TYPE_DATA, flags));
        }
        let status = if len > 0 { 0 } else { TRB_IN };
        let status = ring.push(0, 0, TYPE_STATUS, status | TRB_INTERRUPT);
        self.doorbells.write32(slot.id as usize * 4, CONTROL_DCI);

        for (trb, short) in data.map(|trb| (trb, true)).into_iter().chain([(status, false)]) {
            let event = self.wait_control(slot, trb)?;
            if short {
                read = len.saturating_sub(event.residual);
            }
        }
        dma::rmb();
        Ok(read)
    }

    /// One stage of a control transfer. The endpoint goes on after the whole
    /// transfer when it fails.
    fn wait_control(&mut self, slot: &Slot, trb: u64) -> Result<Event> {
        let good = |event: &Event| matches!(event.code, CODE_SUCCESS | CODE_SHORT_PACKET);
        // An error is told on the stage that had it, which may be an earlier one.
        let event = self.wait_event(CONTROL_MS, |event| {
            event.kind == TYPE_TRANSFER_EVENT
                && event.slot == slot.id
                && event.endpoint == CONTROL_DCI
                && slot.control.index(event.trb).is_some()
                && (event.trb == trb || !good(event))
        });
        let endpoint = slot.id << 24 | CONTROL_DCI << 16;
        let err = match event {
            Ok(event) if good(&event) => return Ok(event),
            // A failed stage halts the endpoint.
            Ok(event) => {
                self.command(0, TYPE_RESET_ENDPOINT, endpoint)?;
                if event.code == CODE_STALL { EPIPE } else { EIO }
            }
            // The device may still answer, into the memory of the next
            // transfer: not once the endpoint stopped, or halted meanwhile.
            Err(err) => {
                if self.command(0, TYPE_STOP_ENDPOINT, endpoint).is_err() {
                    self.command(0, TYPE_RESET_ENDPOINT, endpoint)?;
                }
                err
            }
        };
        self.command(slot.control.dequeue(), TYPE_SET_DEQUEUE, endpoint)?;
        Err(err)
    }

    /// GET_DESCRIPTOR into `mem.data`: at least `min` bytes, which are its.
    fn descriptor(&mut self, slot: &mut Slot, kind: u8, index: u8, lang: u16, min: usize, len: usize) -> Result<usize> {
        let value = (kind as u16) << 8 | index as u16;
        let read = self.control(slot, REQ_IN, GET_DESCRIPTOR, value, lang, len)?;

        if read < min.max(2) || self.mem.data.read8(1) != kind {
            return Err(EIO);
        }
        Ok(read)
    }

    fn device_descriptor(&mut self, slot: &mut Slot) -> Result<[u8; DESCRIPTOR_SIZE]> {
        if slot.speed == SPEED_FULL {
            // Its packets may be longer than the 8 bytes that all of them
            // have: the first 8 bytes say so.
            self.descriptor(slot, DESC_DEVICE, 0, 0, 8, 8)?;
            let packet = self.mem.data.read8(7) as u32;
            if !matches!(packet, 8 | 16 | 32 | 64) {
                return Err(EIO);
            }
            if packet != control_packet(slot.speed) {
                let context = self.context;
                let input = self.input_context(1 << CONTROL_DCI);
                input.write32(context * 2 + 4, EP_ERRORS | EP_CONTROL << 3 | packet << 16);
                let input = input.phys(0);
                dma::wmb();
                self.command(input, TYPE_EVALUATE, slot.id << 24)?;
            }
        }
        self.descriptor(slot, DESC_DEVICE, 0, 0, DESCRIPTOR_SIZE, DESCRIPTOR_SIZE)?;
        let mut desc = [0; DESCRIPTOR_SIZE];
        self.mem.data.read_bytes(0, &mut desc);
        if (desc[0] as usize) < DESCRIPTOR_SIZE {
            return Err(EIO);
        }
        Ok(desc)
    }

    /// String `index` of the device after what `name` has.
    fn string(&mut self, slot: &mut Slot, index: u8, name: &mut Text) {
        if index == 0 {
            return;
        }
        let Ok(read) = self.descriptor(slot, DESC_STRING, index, LANG_ENGLISH_US, 2, 255) else {
            return;
        };
        let len = read.min(self.mem.data.read8(0) as usize);

        if name.len() > 0 {
            let _ = name.write_str(" ");
        }
        for at in (2..len.saturating_sub(1)).step_by(2) {
            // UTF-16, of which a log and /sys want the printable ASCII.
            let unit = self.mem.data.read16(at);
            let printable = (0x20..0x7f).contains(&unit) && unit != b'"' as u16;
            let _ = name.write_char(if printable { unit as u8 as char } else { '?' });
        }
    }

    /// Let the controller poll the endpoints of `list`, whose rings are ready.
    fn configure(&mut self, slot: &Slot, list: &[(Interface, Ring)]) -> Result {
        let context = self.context;
        let dci = |hid: &Interface| hid.endpoint as u32 * 2 + 1;
        let add = list.iter().fold(1, |add, (hid, _)| add | 1 << dci(hid));
        let last = list.iter().map(|(hid, _)| dci(hid)).max().unwrap_or(CONTROL_DCI);
        let input = self.input_context(add);

        input.write32(context, last << 27 | slot.speed << 20);
        input.write32(context + 4, (slot.port as u32) << 16);
        for (hid, ring) in list {
            let at = context * (dci(hid) as usize + 1);
            let packet = (hid.packet & 0x7ff) as u32;
            // More packets in a microframe: only high speed has them there.
            let burst = if slot.speed == SPEED_HIGH { (hid.packet >> 11 & 3) as u32 } else { 0 };

            input.write32(at, interval(slot.speed, hid.interval) << 16);
            input.write32(at + 4, EP_ERRORS | EP_INTERRUPT_IN << 3 | burst << 8 | packet << 16);
            input.write64(at + 8, ring.dequeue());
            input.write32(at + 16, packet * (burst + 1) << 16 | packet);
        }
        let input = input.phys(0);
        dma::wmb();
        self.command(input, TYPE_CONFIGURE, slot.id << 24)?;
        Ok(())
    }

    /// What an interface reports, if it is a keyboard or a pointer.
    fn input_device(&mut self, slot: &mut Slot, hid: &Interface, desc: &[u8], name: &str) -> Result<(hid::Reports, Builder)> {
        let kind = REQ_IN | REQ_INTERFACE;
        let len = (hid.report_len as usize).min(CONTROL_DATA);
        let read = self.control(slot, kind, GET_DESCRIPTOR, (DESC_REPORT as u16) << 8, hid.number as u16, len)?;
        let reports = hid::Reports::parse(self.mem.data.bytes(0, read))?;

        if reports.max_len() > REPORT_MAX {
            return Err(EINVAL);
        }
        // Reports only when something changes. A device may not know the request.
        let _ = self.control(slot, REQ_CLASS | REQ_INTERFACE, HID_SET_IDLE, 0, hid.number as u16, 0);
        let id = Id {
            bustype: BUS_USB,
            vendor: word(desc, 8).unwrap_or(0),
            product: word(desc, 10).unwrap_or(0),
            version: hid.version,
        };
        let mut builder = Builder::new(name.as_bytes(), id, self.parent)?;
        reports.describe(&mut builder);
        Ok((reports, builder))
    }

    /// Take the HID interfaces of a device.
    fn attach_hids(&mut self, slot: &mut Slot, desc: &[u8; DESCRIPTOR_SIZE]) -> Result {
        self.descriptor(slot, DESC_CONFIG, 0, 0, CONFIG_HEADER, CONFIG_HEADER)?;
        let total = (self.mem.data.read16(2) as usize).min(CONTROL_DATA);
        let read = self.descriptor(slot, DESC_CONFIG, 0, 0, CONFIG_HEADER, total.max(CONFIG_HEADER))?;
        let number = self.mem.data.read8(5);
        let found = hid_interfaces(self.mem.data.bytes(0, read))?;
        let mut list: KVec<(Interface, Ring)> = KVec::new();

        for hid in found.iter() {
            // Two interfaces cannot have the same endpoint.
            if !list.iter().any(|(other, _)| other.endpoint == hid.endpoint) {
                list.push((*hid, Ring::new(self.dma)?))?;
            }
        }
        if list.is_empty() {
            return Err(ENODEV);
        }
        // Once the controller knows the rings, none of them may be freed.
        self.mem.scratch.reserve(list.len())?;
        let taken = match self.configure(slot, &list) {
            Ok(()) => self.take_hids(slot, desc, number, &mut list),
            Err(err) => Err(err),
        };
        // The rings that nobody took.
        while let Some((_, ring)) = list.remove(0) {
            self.mem.scratch.push(ring.buf)?;
        }
        taken
    }

    fn take_hids(&mut self, slot: &mut Slot, desc: &[u8; DESCRIPTOR_SIZE], config: u8, list: &mut KVec<(Interface, Ring)>) -> Result {
        let mut buf = [0u8; NAME_MAX];
        let mut name = Text::new(&mut buf);

        self.control(slot, 0, SET_CONFIGURATION, config as u16, 0, 0)?;
        self.string(slot, desc[14], &mut name);
        self.string(slot, desc[15], &mut name);
        if name.len() == 0 {
            let (vendor, product) = (word(desc, 8).unwrap_or(0), word(desc, 10).unwrap_or(0));
            let _ = write!(name, "HID {vendor:04x}:{product:04x}");
        }
        let name = name.as_cstr().to_str().unwrap_or("");
        let mut at = 0;
        while let Some(hid) = list.get(at).map(|(hid, _)| *hid) {
            let Ok((reports, builder)) = self.input_device(slot, &hid, desc, name) else {
                at += 1;
                continue;
            };
            let len = reports.max_len();
            let stride = len.next_multiple_of(8);
            let data = self.dma.zeroed(stride * RING_TRBS)?;
            self.hids.reserve(1)?;
            // Last: an input device stays for ever.
            let dev = builder.register()?;
            let (_, ring) = list.remove(at).ok_or(EINVAL)?;
            klog::info(c"USB", format_args!("port {}: {name}", slot.port));
            self.hids.push(Hid {
                slot: slot.id,
                dci: hid.endpoint as u32 * 2 + 1,
                ring,
                data,
                stride,
                len,
                reports,
                dev,
                failed: false,
            })?;
        }
        Ok(())
    }

    /// The device on `port`, whose HID interfaces are taken.
    fn attach(&mut self, port: usize) -> Result<Device> {
        // The controller has its contexts for as long as it runs: there has
        // to be a place for them before it knows them.
        self.slots.reserve(1)?;
        let speed = self
            .reset_port(port)
            .inspect_err(|_| klog::info(c"USB", format_args!("xHCI: port {port}: no reset")))?;
        let mut slot = self
            .address(port, speed)
            .inspect_err(|_| klog::info(c"USB", format_args!("xHCI: port {port}: no address")))?;
        let descriptor = self
            .device_descriptor(&mut slot)
            .inspect_err(|_| klog::info(c"USB", format_args!("xHCI: port {port}: no descriptor")));
        if let Ok(desc) = &descriptor {
            // Any other device is only listed.
            let _ = self.attach_hids(&mut slot, desc);
        }
        self.slots.push(slot)?;
        Ok(Device { port: port as u32, descriptor: descriptor? })
    }

    /// The first device, of all that there are.
    fn find_devices(&mut self) -> Result<Device> {
        let mut first = None;

        self.start();
        self.power_ports()?;
        for port in 1..=self.ports {
            if self.port_status(port) & PORT_CONNECTED == 0 {
                continue;
            }
            if self.dead {
                klog::error(c"USB", format_args!("xHCI: does not answer"));
                break;
            }
            let device = self.attach(port);
            first = first.or(device.ok());
        }
        if first.is_none() {
            klog::info(c"USB", format_args!("xHCI: no device"));
        }
        first.ok_or(ENODEV)
    }

    /// It raised its interrupt, which this lowers.
    fn raised(&self) -> bool {
        // A message is only ours, and sending it cleared the pending bit.
        if self.line {
            if self.op.read32(OP_USBSTS) & STS_INTERRUPT == 0 {
                return false;
            }
            // The other bits that ones clear are errors, which stay.
            self.op.write32(OP_USBSTS, STS_INTERRUPT);
            self.runtime.write32(RT_IMAN, IMAN_ENABLE | IMAN_PENDING);
        }
        true
    }

    /// Start the reports, now that there is a handler for them.
    fn listen(&mut self, line: bool) {
        self.line = line;
        self.runtime.write32(RT_IMOD, IMOD_40US);
        self.runtime.write32(RT_IMAN, IMAN_ENABLE | IMAN_PENDING);
        self.op.write32(OP_USBCMD, self.op.read32(OP_USBCMD) | CMD_INTERRUPTS);
        self.events_read();
        for hid in self.hids.iter_mut() {
            for _ in 0..REPORTS_QUEUED {
                hid.queue();
            }
            self.doorbells.write32(hid.slot as usize * 4, hid.dci);
        }
    }

    /// The next report: its device, and what it changed. None: no more.
    fn next_report(&mut self, out: &mut hid::Events) -> Option<InputDev> {
        while let Some(event) = self.poll_event() {
            if event.kind != TYPE_TRANSFER_EVENT {
                continue;
            }
            let ours = |hid: &&mut Hid| hid.slot == event.slot && hid.dci == event.endpoint;
            let Some(hid) = self.hids.iter_mut().find(ours) else {
                continue;
            };
            let Some(index) = hid.ring.index(event.trb).filter(|_| !hid.failed) else {
                continue;
            };
            if !matches!(event.code, CODE_SUCCESS | CODE_SHORT_PACKET) {
                // Unplugged, most likely.
                hid.failed = true;
                hid.reports.release(out);
                return Some(hid.dev);
            }
            let len = hid.len.saturating_sub(event.residual);
            hid.reports.decode(hid.data.bytes(index * hid.stride, len), out);
            hid.queue();
            self.doorbells.write32(hid.slot as usize * 4, hid.dci);
            return Some(hid.dev);
        }
        self.events_read();
        None
    }
}

/// A message of its own, or the INTx line.
fn request_irq(function: &pci::Function, card: &'static Card) -> Result<Irq> {
    let message = || -> Result<Irq> {
        let msi = Msi::alloc()?;
        let registration = irq::request(msi.irq(), card, c"xhci_hcd")?;
        let msix = match function.msix() {
            Ok(msix) => {
                msix.route(0, &msi)?;
                msix.enable();
                Some(msix)
            }
            Err(_) => {
                function.enable_msi(&msi)?;
                None
            }
        };
        Ok(Irq { _registration: registration, message: Some((msi, msix)) })
    };

    message().or_else(|_| {
        let line = function.irq_line().ok_or(ENXIO)?;
        Ok(Irq { _registration: irq::request(line, card, c"xhci_hcd")?, message: None })
    })
}

/// Leave the controller running, with its reports in the input core.
fn run(function: &pci::Function, xhci: &mut Option<Xhci>) -> Result {
    let card = CARDS.get(NEXT.load(Ordering::Relaxed)).ok_or(ENOSPC)?;
    let irq = request_irq(function, card)?;
    let line = irq.message.is_none();

    NEXT.fetch_add(1, Ordering::Relaxed);
    *card.irq.lock() = Some(irq);
    let mut slot = card.xhci.lock();
    *slot = xhci.take();
    if let Some(xhci) = slot.as_mut() {
        xhci.listen(line);
    }
    Ok(())
}

/// The first device behind the controller.
pub fn probe(function: &pci::Function) -> Result<Device> {
    let bar = function.bar(0).ok_or(ENXIO)?;

    function.enable();
    let regs = Regs::map(bar, REGS_SIZE)?;
    let params = regs.read32(CAP_HCSPARAMS1);
    let scratch = regs.read32(CAP_HCSPARAMS2);
    let scratch = (scratch >> 21 & 0x1f) << 5 | scratch >> 27;
    let caps = regs.read32(CAP_HCCPARAMS1);
    let context = if caps & HCC_CONTEXT_64 != 0 { 64 } else { 32 };
    let dma = Dma { wide: caps & HCC_ADDRESS_64 != 0 };
    // The controller says where its registers are: they have to be mapped.
    let op = regs
        .sub(regs.read8(0) as usize, OP_PORTSC + PORTS_MAX * PORT_SIZE)
        .ok_or(ENXIO)?;
    let runtime = regs
        .sub((regs.read32(CAP_RTSOFF) & !0x1f) as usize, RT_SIZE)
        .ok_or(ENXIO)?;
    let doorbells = regs
        .sub((regs.read32(CAP_DBOFF) & !0x3) as usize, SLOTS * 4)
        .ok_or(ENXIO)?;

    take_from_firmware(&regs);
    reset(&op)?;
    if op.read32(OP_PAGESIZE) & 1 == 0 {
        // Bit n: pages of 4 KiB << n.
        return Err(ENXIO);
    }
    let mut xhci = Xhci {
        op,
        runtime,
        doorbells,
        ports: (params >> 24) as usize,
        max_slots: params & 0xff,
        context,
        dma,
        dead: false,
        mem: Memory::new(dma, context, scratch as usize)?,
        slots: KVec::new(),
        hids: KVec::new(),
        parent: function.sysfs_device(),
        event: 0,
        event_cycle: TRB_CYCLE,
        line: false,
    };
    let device = xhci.find_devices();
    let wanted = !xhci.hids.is_empty();
    let mut xhci = Some(xhci);

    if wanted {
        if let Err(err) = run(function, &mut xhci) {
            klog::error(c"USB", format_args!("xHCI: no interrupt: {err:?}"));
        }
    }
    // It may still write to its memory: that is freed only once it stopped.
    if xhci.is_some() && reset(&op).is_err() {
        klog::error(c"USB", format_args!("xHCI: does not stop"));
        core::mem::forget(xhci);
    }
    device
}
