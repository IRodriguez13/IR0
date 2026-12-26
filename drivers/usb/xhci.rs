// SPDX-License-Identifier: GPL-3.0-only
//! xHCI controller: the devices on its ports, which come and go, and the
//! reports of the keyboards and pointers among them. A thread brings them up
//! and takes them out when an interrupt says that a port changed. No hubs
//! other than the controller's own.

use core::fmt::Write;

use crate::clock;
use crate::dma::{self, DmaBuf};
use crate::errno::{Errno, Result, EINVAL, EIO, ENODEV, ENOMEM, ENOSPC, ENXIO, EPIPE, ETIMEDOUT};
use crate::heap::KVec;
use crate::hid;
use crate::input::{Builder, Id, InputDev};
use crate::irq::{self, Handler, Msi, Registration};
use crate::klog;
use crate::mmio::Regs;
use crate::pci::{self, Msix};
use crate::sync::{Completion, Mutex, SpinLock};
use crate::task;
use crate::text::Text;
use crate::usb_core::{descriptors, extend, megabits, word, Description, Hub, Shown, Strings, CONFIG_LEN, DEVICE_LEN};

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
/// One for the ports of each version of USB.
const EXT_PROTOCOL: u32 = 2;
const PROTOCOL_PORTS: usize = 8;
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
const STS_HOST_ERROR: u32 = 1 << 2;
const STS_INTERRUPT: u32 = 1 << 3;
const STS_NOT_READY: u32 = 1 << 11;
const STS_CONTROLLER_ERROR: u32 = 1 << 12;
const RESET_MS: u32 = 1000;
/// Linux XHCI_CMD_DEFAULT_TIMEOUT: a device has that long for its address.
const COMMAND_MS: u32 = 5000;
const CONTROL_MS: u32 = 500;

const PORT_CONNECTED: u32 = 1 << 0;
const PORT_ENABLED: u32 = 1 << 1;
const PORT_RESET: u32 = 1 << 4;
const PORT_POWER: u32 = 1 << 9;
const PORT_CONNECT_CHANGE: u32 = 1 << 17;
const PORT_RESET_CHANGE: u32 = 1 << 21;
const PORT_CHANGES: u32 = 0x7f << 17;
/// Written as ones these clear a change or disable the port.
const PORT_WRITE_ONE: u32 = PORT_ENABLED | PORT_CHANGES;
/// USB 2.0, 7.1.7.3 and 7.1.7.5: a connection is stable, a reset is over.
const DEBOUNCE_MS: u32 = 100;
const DEBOUNCE_STEP_MS: u32 = 25;
const DEBOUNCE_MAX_MS: u32 = 2000;
/// A device that does not work is tried this often, and one that stops
/// working too, unless it worked for a while.
const ATTACH_TRIES: u32 = 3;
const RETRIES_MAX: u32 = 6;
const WORKED_MS: u32 = 10_000;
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
/// The controller hears this often that there is room for more events.
const EVENTS_ROOM: usize = 64;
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
const TYPE_PORT_EVENT: u32 = 34;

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
const CLASS_HID: u8 = 3;
const ENDPOINT_INTERRUPT: u8 = 3;
const LANG_ENGLISH_US: u16 = 0x0409;
const BUS_USB: u16 = 0x03;
/// Linux HID_MAX_DESCRIPTOR_SIZE.
const CONTROL_DATA: usize = 4096;
const REPORT_MAX: usize = 1024;
const INTERFACES_MAX: usize = 8;
const CONFIGS_MAX: u8 = 8;
const NAME_MAX: usize = 128;

/// Reports that an endpoint has room for at a time.
const REPORTS_QUEUED: usize = 16;

const MAX_CARDS: usize = 4;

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

/// What the controller reads and writes on its own while it runs, besides
/// its events.
struct Shared {
    slots: DmaBuf,
    commands: Ring,
    segments: DmaBuf,
    input: DmaBuf,
    data: DmaBuf,
    /// Pages that it asked for, whose addresses are in the list.
    scratch: KVec<DmaBuf>,
    scratch_list: Option<DmaBuf>,
}

impl Shared {
    fn new(dma: Dma, context: usize, scratch: usize) -> Result<Self> {
        let mut mem = Self {
            slots: dma.zeroed(SLOTS * 8)?,
            commands: Ring::new(dma)?,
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
    /// None: who tells the input core of a report has it.
    dev: Option<InputDev>,
    failed: bool,
}

impl Hid {
    /// Let the device write one more report.
    fn queue(&mut self) {
        let at = self.data.phys(self.ring.next * self.stride);

        self.ring.push(at, self.len as u32, TYPE_NORMAL, TRB_INTERRUPT | TRB_SHORT_OK);
    }
}

/// The events that the hub thread waits for.
enum Want {
    Command(u64),
    /// The stages of a control transfer that say something, on the ring at
    /// `ring` of `slot`.
    Control { slot: u32, ring: u64, data: Option<u64>, status: u64 },
}

/// What came of it.
#[derive(Clone, Copy, Default)]
struct Answer {
    code: u32,
    slot: u32,
    /// Bytes that were asked for and did not come.
    residual: usize,
}

/// The part of a controller that its interrupt uses.
struct Live {
    op: Regs,
    runtime: Regs,
    doorbells: Regs,
    /// It raises a line that other cards may share, not a message.
    line: bool,
    events: DmaBuf,
    event: usize,
    event_cycle: u32,
    /// A CPU is going through the events: only one does, so that their order
    /// stays.
    busy: bool,
    hids: KVec<Hid>,
    want: Option<Want>,
    answer: Answer,
    answered: bool,
}

/// What the interrupt has to do without the lock.
enum Next {
    /// Tell the input core, and give the device back.
    Report { dev: InputDev, slot: u32, dci: u32, failed: bool },
    /// Wake who waits for an answer.
    Answer,
    /// Wake the hub thread.
    Port,
}

/// Dropped in this order: the handler goes before its message's IRQ.
struct Irq {
    _registration: Registration,
    message: Option<(Msi, Option<Msix>)>,
}

/// A controller that runs. The hub thread has `host`, for as long as it
/// takes to look after it; the interrupt has `live`.
struct Card {
    host: Mutex<Option<Host>>,
    live: SpinLock<Option<Live>>,
    irq: SpinLock<Option<Irq>>,
    answered: Completion,
}

static CARDS: [Card; MAX_CARDS] = [const {
    Card {
        host: Mutex::new(None),
        live: SpinLock::new(None),
        irq: SpinLock::new(None),
        answered: Completion::new(),
    }
}; MAX_CARDS];

/// Something happened on a port of a controller.
static WORK: Completion = Completion::new();

impl Handler for Card {
    /// The events go to the input core after the lock is dropped, as those
    /// of virtio-input do: the core's own lock ranks above it.
    fn handle(&self) {
        match self.live.lock().as_mut() {
            Some(live) if live.raised() && !live.busy => live.busy = true,
            // Who is busy sees what came until it finds nothing.
            _ => return,
        }
        loop {
            let mut events = hid::Events::new();
            let next = self.live.lock().as_mut().and_then(|live| live.next(&mut events));

            match next {
                Some(Next::Report { dev, slot, dci, failed }) => {
                    for event in events.as_slice() {
                        dev.event(event.ty, event.code, event.value);
                    }
                    if let Some(hid) = self.live.lock().as_mut().and_then(|live| live.hid(slot, dci)) {
                        hid.dev = Some(dev);
                    }
                    if failed {
                        WORK.complete();
                    }
                }
                Some(Next::Answer) => self.answered.complete(),
                Some(Next::Port) => WORK.complete(),
                None => return,
            }
        }
    }
}

impl Live {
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

    fn hid(&mut self, slot: u32, dci: u32) -> Option<&mut Hid> {
        self.hids.iter_mut().find(|hid| hid.slot == slot && hid.dci == dci)
    }

    /// The next event, if there is one.
    fn poll_event(&mut self) -> Option<Event> {
        let at = self.event * TRB_SIZE;
        let events = &self.events;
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
        if self.event % EVENTS_ROOM == 0 {
            self.events_read();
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
        let next = self.events.phys(self.event * TRB_SIZE);

        self.runtime.write64(RT_ERDP, next | ERDP_BUSY);
    }

    /// The next thing to do; what a report changed goes to `out`. None: no
    /// more events.
    fn next(&mut self, out: &mut hid::Events) -> Option<Next> {
        while let Some(event) = self.poll_event() {
            match event.kind {
                TYPE_PORT_EVENT => return Some(Next::Port),
                TYPE_COMMAND_EVENT | TYPE_TRANSFER_EVENT if self.answers(&event) => {
                    self.want = None;
                    self.answered = true;
                    return Some(Next::Answer);
                }
                TYPE_TRANSFER_EVENT => {
                    if let Some(next) = self.report(&event, out) {
                        return Some(next);
                    }
                }
                _ => {}
            }
        }
        self.busy = false;
        self.events_read();
        None
    }

    /// Whether `event` is the last one that is waited for.
    fn answers(&mut self, event: &Event) -> bool {
        match self.want {
            Some(Want::Command(trb)) if event.kind == TYPE_COMMAND_EVENT && event.trb == trb => {
                self.answer = Answer { code: event.code, slot: event.slot, residual: 0 };
                true
            }
            Some(Want::Control { slot, ring, data, status })
                if event.kind == TYPE_TRANSFER_EVENT
                    && event.slot == slot
                    && event.endpoint == CONTROL_DCI
                    && event.trb.wrapping_sub(ring) < (RING_TRBS * TRB_SIZE) as u64 =>
            {
                self.answer.code = event.code;
                if Some(event.trb) == data {
                    self.answer.residual = event.residual;
                }
                // An error is told on the stage that had it.
                event.trb == status || !good(event.code)
            }
            _ => false,
        }
    }

    fn report(&mut self, event: &Event, out: &mut hid::Events) -> Option<Next> {
        let doorbells = self.doorbells;
        let hid = self.hid(event.slot, event.endpoint)?;
        let index = hid.ring.index(event.trb).filter(|_| !hid.failed)?;
        let dev = hid.dev.take()?;

        if good(event.code) {
            let len = hid.len.saturating_sub(event.residual);
            hid.reports.decode(hid.data.bytes(index * hid.stride, len), out);
            hid.queue();
            doorbells.write32(hid.slot as usize * 4, hid.dci);
        } else {
            // Unplugged, most likely: the hub thread finds out.
            hid.failed = true;
            hid.reports.release(out);
        }
        Some(Next::Report { dev, slot: hid.slot, dci: hid.dci, failed: hid.failed })
    }
}

fn good(code: u32) -> bool {
    matches!(code, CODE_SUCCESS | CODE_SHORT_PACKET)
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

/// The extended capabilities: where each is, and its first register.
fn capabilities(regs: &Regs) -> impl Iterator<Item = (usize, u32)> + '_ {
    let mut at = (regs.read32(CAP_HCCPARAMS1) >> 16) as usize * 4;

    (0..EXT_MAX).map_while(move |_| {
        let here = at;
        let cap = regs.read32(here);

        if here == 0 || cap == !0 {
            return None;
        }
        let next = (cap >> 8 & 0xff) as usize * 4;
        at = if next == 0 { 0 } else { here + next };
        Some((here, cap))
    })
}

/// Take the controller from the firmware, which may be using it to show a
/// USB keyboard as a PS/2 one.
fn take_from_firmware(regs: &Regs) {
    let Some((at, cap)) = capabilities(regs).find(|(_, cap)| cap & 0xff == EXT_LEGACY) else {
        return;
    };

    if cap & LEGACY_BIOS_OWNED != 0 {
        regs.write32(at, cap | LEGACY_OS_OWNED);
        if wait(LEGACY_MS, || regs.read32(at) & LEGACY_BIOS_OWNED == 0).is_err() {
            klog::error(c"USB", format_args!("xHCI: the firmware does not let go"));
            regs.write32(at, cap & !LEGACY_BIOS_OWNED | LEGACY_OS_OWNED);
        }
    }
    let control = regs.read32(at + LEGACY_CONTROL) & !LEGACY_SMI_ENABLES;
    regs.write32(at + LEGACY_CONTROL, control | LEGACY_SMI_EVENTS);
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

/// The HID interfaces of a configuration that have an interrupt endpoint.
fn hid_interfaces(config: &[u8]) -> Result<KVec<Interface>> {
    let mut found: KVec<Interface> = KVec::new();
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
                let endpoint = address & 0xf;
                let ours = address & REQ_IN != 0 && endpoint != 0 && kind & 3 == ENDPOINT_INTERRUPT;
                // Two interfaces cannot have the same endpoint.
                if !ours
                    || packet & 0x7ff == 0
                    || found.len() >= INTERFACES_MAX
                    || found.iter().any(|other| other.endpoint == endpoint)
                {
                    continue;
                }
                if let Some(hid) = open.take_if(|hid| hid.report_len != 0) {
                    found.push(Interface { endpoint, packet, interval, ..hid })?;
                }
            }
            _ => {}
        }
    }
    Ok(found)
}

/// What the controller has of a device. The rings and the data are of the
/// endpoints that nobody listens to any more.
struct Memory {
    slot: Slot,
    rings: KVec<Ring>,
    data: KVec<DmaBuf>,
}

/// A device that is in /sys.
struct Attached {
    memory: Memory,
    /// None only while it goes away.
    shown: Option<Shown>,
    number: u8,
}

#[derive(Default)]
enum Plugged {
    #[default]
    Nothing,
    /// Something that did not work: nobody tries again until it is replugged.
    Refused,
    Device(Attached),
}

/// A port of the controller.
#[derive(Default)]
struct Port {
    /// Its root hub, and which port of it this is.
    hub: Option<(usize, u8)>,
    plugged: Plugged,
    /// How often what is there was tried, and when the last time was.
    tries: u32,
    tried: u32,
}

/// The part of a controller that only the hub thread uses.
struct Host {
    card: &'static Card,
    op: Regs,
    doorbells: Regs,
    max_slots: u32,
    context: usize,
    dma: Dma,
    /// It left a command without an answer: it gets no more of them.
    dead: bool,
    shared: Shared,
    ports: KVec<Port>,
    hubs: KVec<Hub>,
    /// Of devices that are gone, when the controller did not say that it let
    /// them go.
    kept: KVec<Memory>,
}

impl Host {
    /// Wait up to `ms` for `want`, after `doorbell` of slot `slot`.
    fn ask(&mut self, want: Want, ms: u32, slot: u32, doorbell: u32) -> Result<Answer> {
        let card = self.card;
        let answer = || {
            let mut live = card.live.lock();
            let live = live.as_mut()?;
            core::mem::take(&mut live.answered).then_some(live.answer)
        };

        if let Some(live) = card.live.lock().as_mut() {
            live.want = Some(want);
            live.answer = Answer::default();
            live.answered = false;
        }
        self.doorbells.write32(slot as usize * 4, doorbell);
        let start = clock::uptime_ms();
        loop {
            if let Some(answer) = answer() {
                return Ok(answer);
            }
            let spent = clock::since(start);
            if spent >= ms {
                break;
            }
            // It may be the signal of an answer that came too late.
            card.answered.wait_timeout((ms - spent) as u64 * 1_000_000);
        }
        if let Some(live) = card.live.lock().as_mut() {
            live.want = None;
        }
        answer().ok_or(ETIMEDOUT)
    }

    /// Run a command: the slot that its completion names.
    fn command(&mut self, param: u64, kind: u32, flags: u32) -> Result<u32> {
        if self.dead {
            return Err(EIO);
        }
        let trb = self.shared.commands.push(param, 0, kind, flags);
        let answer = self
            .ask(Want::Command(trb), COMMAND_MS, 0, 0)
            .inspect_err(|_| self.dead = true)?;

        if answer.code != CODE_SUCCESS {
            return Err(EIO);
        }
        Ok(answer.slot)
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
        for port in 1..=self.ports.len() {
            if self.port_status(port) & PORT_POWER == 0 {
                self.port_set(port, PORT_POWER);
            }
        }
        clock::sleep_ms(DEBOUNCE_MS)
    }

    /// Wait until the connection of `port` stays as it is (Linux
    /// hub_port_debounce()): whether there is something.
    fn debounce(&self, port: usize) -> Result<bool> {
        let mut stable = 0;
        let mut spent = 0;

        while stable < DEBOUNCE_MS && spent < DEBOUNCE_MAX_MS {
            clock::sleep_ms(DEBOUNCE_STEP_MS)?;
            spent += DEBOUNCE_STEP_MS;
            stable += DEBOUNCE_STEP_MS;
            if self.port_status(port) & PORT_CONNECT_CHANGE != 0 {
                self.port_set(port, PORT_CONNECT_CHANGE);
                stable = 0;
            }
        }
        Ok(stable >= DEBOUNCE_MS && self.port_status(port) & PORT_CONNECTED != 0)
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
        let input = &mut self.shared.input;

        for at in (0..self.context * 33).step_by(4) {
            input.write32(at, 0);
        }
        input.write32(4, add);
        input
    }

    /// Give the device on `port` an address. `kept` has room for it.
    fn address(&mut self, port: usize, speed: u32) -> Result<Memory> {
        let output = self.dma.zeroed(self.context * 32)?;
        let control = Ring::new(self.dma)?;
        let id = self.command(0, TYPE_ENABLE_SLOT, 0)?;
        let slot = Slot { id, output, control, port, speed };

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

        self.shared.slots.write64(slot.id as usize * 8, slot.output.phys(0));
        dma::wmb();
        let memory = Memory { slot, rings: KVec::new(), data: KVec::new() };
        if let Err(err) = self.command(input, TYPE_ADDRESS_DEVICE, id << 24) {
            self.disable(memory);
            return Err(err);
        }
        Ok(memory)
    }

    /// Forget a device. The controller may still have its memory if it does
    /// not answer: that is kept until the controller is reset.
    fn disable(&mut self, memory: Memory) {
        let id = memory.slot.id;

        if self.command(0, TYPE_DISABLE_SLOT, id << 24).is_ok() {
            self.shared.slots.write64(id as usize * 8, 0);
        } else if let Err(err) = self.kept.push(memory) {
            klog::error(c"USB", format_args!("xHCI: {err:?}"));
        }
    }

    /// A control transfer; what an IN one read is in `shared.data`: its
    /// length.
    fn control(&mut self, slot: &mut Slot, kind: u8, request: u8, value: u16, index: u16, len: usize) -> Result<usize> {
        let setup = kind as u64
            | (request as u64) << 8
            | (value as u64) << 16
            | (index as u64) << 32
            | (len as u64) << 48;
        let mut data = None;

        if len > CONTROL_DATA {
            return Err(EINVAL);
        }
        let ring = &mut slot.control;
        let stage = if len > 0 { SETUP_IN_DATA } else { 0 };
        ring.push(setup, 8, TYPE_SETUP, TRB_IMMEDIATE | stage);
        if len > 0 {
            let flags = TRB_IN | TRB_SHORT_OK | TRB_INTERRUPT;
            data = Some(ring.push(self.shared.data.phys(0), len as u32, TYPE_DATA, flags));
        }
        let status = if len > 0 { 0 } else { TRB_IN };
        let status = ring.push(0, 0, TYPE_STATUS, status | TRB_INTERRUPT);
        let want = Want::Control { slot: slot.id, ring: ring.buf.phys(0), data, status };
        let endpoint = slot.id << 24 | CONTROL_DCI << 16;
        let err = match self.ask(want, CONTROL_MS, slot.id, CONTROL_DCI) {
            Ok(answer) if good(answer.code) => {
                dma::rmb();
                return Ok(len.saturating_sub(answer.residual));
            }
            // A failed stage halts the endpoint.
            Ok(answer) => {
                self.command(0, TYPE_RESET_ENDPOINT, endpoint)?;
                if answer.code == CODE_STALL { EPIPE } else { EIO }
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
        // It goes on after the whole transfer.
        self.command(slot.control.dequeue(), TYPE_SET_DEQUEUE, endpoint)?;
        Err(err)
    }

    /// GET_DESCRIPTOR into `shared.data`: at least `min` bytes, which are its.
    fn descriptor(&mut self, slot: &mut Slot, kind: u8, index: u8, lang: u16, min: usize, len: usize) -> Result<usize> {
        let value = (kind as u16) << 8 | index as u16;
        let read = self.control(slot, REQ_IN, GET_DESCRIPTOR, value, lang, len)?;

        if read < min.max(2) || self.shared.data.read8(1) != kind {
            return Err(EIO);
        }
        Ok(read)
    }

    fn device_descriptor(&mut self, slot: &mut Slot) -> Result<[u8; DEVICE_LEN]> {
        if slot.speed == SPEED_FULL {
            // Its packets may be longer than the 8 bytes that all of them
            // have: the first 8 bytes say so.
            self.descriptor(slot, DESC_DEVICE, 0, 0, 8, 8)?;
            let packet = self.shared.data.read8(7) as u32;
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
        self.descriptor(slot, DESC_DEVICE, 0, 0, DEVICE_LEN, DEVICE_LEN)?;
        let mut desc = [0; DEVICE_LEN];
        self.shared.data.read_bytes(0, &mut desc);
        if (desc[0] as usize) < DEVICE_LEN {
            return Err(EIO);
        }
        Ok(desc)
    }

    /// String `index` of the device; empty when it has none.
    fn string(&mut self, slot: &mut Slot, index: u8) -> Result<KVec<u8>> {
        let mut text = KVec::new();

        if index == 0 {
            return Ok(text);
        }
        let Ok(read) = self.descriptor(slot, DESC_STRING, index, LANG_ENGLISH_US, 2, 255) else {
            return Ok(text);
        };
        let len = read.min(self.shared.data.read8(0) as usize);

        for at in (2..len.saturating_sub(1)).step_by(2) {
            // UTF-16, of which a log and /sys want the printable ASCII.
            let unit = self.shared.data.read16(at);
            let printable = (0x20..0x7f).contains(&unit) && unit != b'"' as u16;
            text.push(if printable { unit as u8 } else { b'?' })?;
        }
        Ok(text)
    }

    /// What the device says of itself.
    fn describe(&mut self, slot: &mut Slot) -> Result<Description> {
        let device = self.device_descriptor(slot)?;
        let mut desc = Description { speed: slot.speed, ..Description::default() };

        extend(&mut desc.descriptors, &device)?;
        for index in 0..device[17].min(CONFIGS_MAX) {
            self.descriptor(slot, DESC_CONFIG, index, 0, CONFIG_LEN, CONFIG_LEN)?;
            let total = (self.shared.data.read16(2) as usize).clamp(CONFIG_LEN, CONTROL_DATA);
            let read = self.descriptor(slot, DESC_CONFIG, index, 0, CONFIG_LEN, total)?;
            // What says how long it is does not say it a second time.
            extend(&mut desc.descriptors, self.shared.data.bytes(0, read.min(total)))?;
        }
        desc.strings = Strings {
            manufacturer: self.string(slot, device[14])?,
            product: self.string(slot, device[15])?,
            serial: self.string(slot, device[16])?,
        };
        Ok(desc)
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
    fn reports(&mut self, slot: &mut Slot, hid: &Interface) -> Result<hid::Reports> {
        let kind = REQ_IN | REQ_INTERFACE;
        let len = (hid.report_len as usize).min(CONTROL_DATA);
        let read = self.control(slot, kind, GET_DESCRIPTOR, (DESC_REPORT as u16) << 8, hid.number as u16, len)?;
        let reports = hid::Reports::parse(self.shared.data.bytes(0, read))?;

        if reports.max_len() > REPORT_MAX {
            return Err(EINVAL);
        }
        // Reports only when something changes. A device may not know the request.
        let _ = self.control(slot, REQ_CLASS | REQ_INTERFACE, HID_SET_IDLE, 0, hid.number as u16, 0);
        Ok(reports)
    }

    /// Listen to `hid`, whose events come from a device called `name`.
    fn listen(&mut self, attached: &mut Attached, hid: &Interface, ring: Ring, reports: hid::Reports, name: &[u8], id: Id) -> Result {
        let shown = attached.shown.as_ref().ok_or(ENODEV)?;
        let len = reports.max_len();
        let stride = len.next_multiple_of(8);
        let start = || -> Result<(DmaBuf, InputDev)> {
            let data = self.dma.zeroed(stride * RING_TRBS)?;
            let mut builder = Builder::new(name, id, shown.interface(hid.number))?;

            reports.describe(&mut builder);
            self.card.live.lock().as_mut().ok_or(ENODEV)?.hids.reserve(1)?;
            // Last: it is there for others from here on.
            Ok((data, builder.register()?))
        };
        let (data, dev) = match start() {
            Ok(started) => started,
            Err(err) => {
                // The controller knows the ring.
                attached.memory.rings.push(ring)?;
                return Err(err);
            }
        };
        shown.drive(hid.number, c"usbhid");
        let mut hid = Hid {
            slot: attached.memory.slot.id,
            dci: hid.endpoint as u32 * 2 + 1,
            ring,
            data,
            stride,
            len,
            reports,
            dev: Some(dev),
            failed: false,
        };
        for _ in 0..REPORTS_QUEUED {
            hid.queue();
        }
        let doorbell = (hid.slot as usize * 4, hid.dci);
        if let Some(live) = self.card.live.lock().as_mut() {
            live.hids.push(hid)?;
        }
        self.doorbells.write32(doorbell.0, doorbell.1);
        Ok(())
    }

    /// Show the device behind `memory`, and take its HID interfaces.
    fn start(&mut self, port: usize, mut memory: Memory) -> core::result::Result<Attached, (Memory, Errno)> {
        let (hub, hub_port) = match self.ports.get(port - 1).and_then(|port| port.hub) {
            Some(hub) => hub,
            None => return Err((memory, ENODEV)),
        };
        let mut list: KVec<(Interface, Ring)> = KVec::new();
        let slot = &mut memory.slot;
        let described = self.describe(slot).and_then(|desc| {
            let config = desc.descriptors.get(DEVICE_LEN..).unwrap_or(&[]);
            let value = config.get(5).copied();
            let config = config.get(..word(config, 2).unwrap_or(0) as usize).unwrap_or(&[]);

            for hid in hid_interfaces(config)?.iter() {
                list.push((*hid, Ring::new(self.dma)?))?;
            }
            Ok((desc, value))
        });
        // Once the controller knows the rings, none of them may be freed.
        let ready = described.and_then(|described| {
            memory.rings.reserve(list.len())?;
            memory.data.reserve(list.len())?;
            Ok(described)
        });
        let shown = ready.and_then(|(desc, value)| {
            if !list.is_empty() {
                self.configure(&memory.slot, &list)?;
            }
            if let Some(value) = value {
                self.control(&mut memory.slot, 0, SET_CONFIGURATION, value as u16, 0, 0)?;
            }
            let bytes = &desc.descriptors;
            let id = (word(bytes, 8).unwrap_or(0), word(bytes, 10).unwrap_or(0));
            let mut name: KVec<u8> = KVec::new();
            for part in [&desc.strings.manufacturer, &desc.strings.product] {
                if !name.is_empty() && !part.is_empty() {
                    name.push(b' ')?;
                }
                extend(&mut name, part)?;
            }
            if name.is_empty() {
                let mut buf = [0; NAME_MAX];
                let mut text = Text::new(&mut buf);
                let _ = write!(text, "HID {:04x}:{:04x}", id.0, id.1);
                extend(&mut name, text.as_cstr().to_bytes())?;
            }
            let speed = desc.speed;
            let hub = self.hubs.get_mut(hub).ok_or(ENODEV)?;
            let (number, shown) = hub.show(hub_port, desc)?;
            let text = core::str::from_utf8(&name).unwrap_or("");
            let bus = hub.bus();
            klog::info(c"USB", format_args!("{bus}-{hub_port}: {text}, {} Mb/s, number {number}", megabits(speed)));
            Ok((number, shown, name, id))
        });
        let (number, shown, name, id) = match shown {
            Ok(shown) => shown,
            Err(err) => {
                while let Some((_, ring)) = list.remove(0) {
                    // There is room, unless the controller does not know it.
                    let _ = memory.rings.push(ring);
                }
                return Err((memory, err));
            }
        };
        let mut attached = Attached { memory, shown: Some(shown), number };

        while let Some((hid, ring)) = list.remove(0) {
            let id = Id { bustype: BUS_USB, vendor: id.0, product: id.1, version: hid.version };
            let done = match self.reports(&mut attached.memory.slot, &hid) {
                Ok(reports) => self.listen(&mut attached, &hid, ring, reports, &name, id),
                Err(err) => attached.memory.rings.push(ring).and(Err(err)),
            };
            // An interface of another kind is only listed.
            if done.is_err_and(|err| err != ENODEV) {
                klog::info(c"USB", format_args!("{number}: interface {}: not used", hid.number));
            }
        }
        Ok(attached)
    }

    /// Bring up what is on `port`.
    fn attach(&mut self, port: usize) -> Result<Attached> {
        let info = |what| klog::info(c"USB", format_args!("xHCI: port {port}: no {what}"));

        // The controller has the memory of a device until it says that it
        // let go: there is a place for that of every one before it knows it.
        self.kept.reserve(self.ports.len())?;
        let speed = self.reset_port(port).inspect_err(|_| info("reset"))?;
        let memory = self.address(port, speed).inspect_err(|_| info("address"))?;
        self.start(port, memory).map_err(|(memory, err)| {
            info("description");
            self.disable(memory);
            err
        })
    }

    /// Take a device out of everything.
    fn detach(&mut self, port: usize, mut attached: Attached) {
        let id = attached.memory.slot.id;

        // First: from here on the interrupt does not start its endpoints.
        while let Some(mut hid) = self.take_hid(id) {
            let mut events = hid::Events::new();

            let _ = self.command(0, TYPE_STOP_ENDPOINT, id << 24 | hid.dci << 16);
            hid.reports.release(&mut events);
            if let Some(dev) = hid.dev.take() {
                for event in events.as_slice() {
                    dev.event(event.ty, event.code, event.value);
                }
                dev.unregister();
            }
            // start() made room for both.
            let _ = attached.memory.rings.push(hid.ring);
            let _ = attached.memory.data.push(hid.data);
        }
        attached.shown = None;
        if let Some((hub, hub_port)) = self.ports.get(port - 1).and_then(|port| port.hub) {
            if let Some(hub) = self.hubs.get_mut(hub) {
                hub.leave(attached.number);
                klog::info(c"USB", format_args!("{}-{hub_port}: number {} is gone", hub.bus(), attached.number));
            }
        }
        self.disable(attached.memory);
    }

    /// The next HID interface of slot `id`, which the interrupt forgets.
    fn take_hid(&mut self, id: u32) -> Option<Hid> {
        loop {
            if let Some(live) = self.card.live.lock().as_mut() {
                let at = live.hids.iter().position(|hid| hid.slot == id)?;
                if live.hids.get(at).is_some_and(|hid| hid.dev.is_some()) {
                    return live.hids.remove(at);
                }
            }
            // Another CPU is telling the input core of a report.
            let _ = clock::sleep_ms(1);
        }
    }

    /// See what happened on `port`; `settled`: the connection is stable.
    fn check(&mut self, port: usize, settled: bool) {
        // Before looking: what changes later raises another event.
        let changes = self.port_status(port) & PORT_CHANGES;
        if changes != 0 {
            self.port_set(port, changes);
        }
        let connected = self.port_status(port) & PORT_CONNECTED != 0;
        let replugged = changes & PORT_CONNECT_CHANGE != 0;
        let Some(state) = self.ports.get_mut(port - 1) else {
            return;
        };

        if state.hub.is_none() {
            return;
        }
        if replugged || !connected || clock::since(state.tried) > WORKED_MS {
            state.tries = 0;
        }
        match core::mem::take(&mut state.plugged) {
            Plugged::Device(attached) => {
                let failed = self.card.live.lock().as_ref().is_some_and(|live| {
                    live.hids.iter().any(|hid| hid.slot == attached.memory.slot.id && hid.failed)
                });
                if connected && !replugged && !failed {
                    self.ports[port - 1].plugged = Plugged::Device(attached);
                    return;
                }
                self.detach(port, attached);
            }
            Plugged::Refused if connected && !replugged => {
                self.ports[port - 1].plugged = Plugged::Refused;
                return;
            }
            _ => {}
        }
        if !connected {
            return;
        }
        for _ in 0..ATTACH_TRIES {
            if self.dead || !settled && !self.debounce(port).unwrap_or(false) {
                break;
            }
            // Not for ever: a device may fail each time a little later.
            let state = &mut self.ports[port - 1];
            if state.tries >= RETRIES_MAX {
                break;
            }
            state.tries += 1;
            state.tried = clock::uptime_ms();
            if let Ok(attached) = self.attach(port) {
                self.ports[port - 1].plugged = Plugged::Device(attached);
                return;
            }
        }
        if self.port_status(port) & PORT_CONNECTED != 0 {
            self.ports[port - 1].plugged = Plugged::Refused;
        }
    }

    /// See to every port. An error: the controller is of no more use.
    fn service(&mut self, settled: bool) -> Result {
        for port in 1..=self.ports.len() {
            let status = self.op.read32(OP_USBSTS);
            // All ones: it is not there any more.
            if self.dead || status == !0 || status & (STS_HOST_ERROR | STS_CONTROLLER_ERROR) != 0 {
                return Err(EIO);
            }
            self.check(port, settled);
        }
        if self.dead { Err(EIO) } else { Ok(()) }
    }

    /// Give everything back. Its memory is freed only once it stopped.
    fn stop(mut self) {
        // Nobody answers from here on.
        self.dead = true;
        for port in 1..=self.ports.len() {
            if let Plugged::Device(attached) = core::mem::take(&mut self.ports[port - 1].plugged) {
                self.detach(port, attached);
            }
        }
        self.hubs.clear();
        let card = self.card;
        let stopped = self.op.read32(OP_USBSTS) == !0 || reset(&self.op).is_ok();
        let live = card.live.lock().take();
        let irq = card.irq.lock().take();
        if let Some(Irq { message: Some((_, Some(msix))), .. }) = &irq {
            msix.disable();
        }
        drop(irq);
        if !stopped {
            klog::error(c"USB", format_args!("xHCI: does not stop"));
            core::mem::forget((self, live));
        }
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

/// The root hubs: a controller has one for its USB 2 ports and one for its
/// USB 3 ports, and says which are which. `ports` get their hub.
fn root_hubs(regs: &Regs, function: &pci::Function, ports: &mut [Port]) -> Result<KVec<Hub>> {
    let mut buf = [0; NAME_MAX];
    let mut serial = Text::new(&mut buf);
    let mut hubs = KVec::new();

    let _ = write!(serial, "0000:{:02x}:{:02x}.{:x}", function.bus, function.slot, function.func);
    for super_speed in [false, true] {
        let mut count = 0u8;

        for (at, cap) in capabilities(regs).filter(|(_, cap)| cap & 0xff == EXT_PROTOCOL) {
            if (cap >> 24 >= 3) != super_speed {
                continue;
            }
            let range = regs.read32(at + PROTOCOL_PORTS);
            let first = (range & 0xff) as usize;
            for port in ports.iter_mut().skip(first.wrapping_sub(1)).take((range >> 8 & 0xff) as usize) {
                if port.hub.is_none() && count < u8::MAX {
                    count += 1;
                    port.hub = Some((hubs.len(), count));
                }
            }
        }
        if count > 0 {
            hubs.push(Hub::new(super_speed, count, function.sysfs_device(), serial.as_cstr().to_bytes())?)?;
        }
    }
    if hubs.is_empty() {
        // One that does not say.
        for (at, port) in ports.iter_mut().enumerate() {
            port.hub = Some((0, at as u8 + 1));
        }
        hubs.push(Hub::new(false, ports.len() as u8, function.sysfs_device(), serial.as_cstr().to_bytes())?)?;
    }
    Ok(hubs)
}

/// Start the controller, with whatever is plugged in.
pub fn probe(function: &pci::Function) -> Result {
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
    let mut free = CARDS.iter().filter_map(|card| {
        let host = card.host.lock();
        host.is_none().then_some((card, host))
    });
    let (card, mut place) = free.next().ok_or(ENOSPC)?;
    let mut ports = KVec::new();
    for _ in 0..params >> 24 {
        ports.push(Port::default())?;
    }
    let hubs = root_hubs(&regs, function, &mut ports)?;
    let mut host = Host {
        card,
        op,
        doorbells,
        max_slots: params & 0xff,
        context,
        dma,
        dead: false,
        shared: Shared::new(dma, context, scratch as usize)?,
        ports,
        hubs,
        kept: KVec::new(),
    };
    let mut live = Live {
        op,
        runtime,
        doorbells,
        line: false,
        events: dma.zeroed(EVENT_TRBS * TRB_SIZE)?,
        event: 0,
        event_cycle: TRB_CYCLE,
        busy: false,
        hids: KVec::new(),
        want: None,
        answer: Answer::default(),
        answered: false,
    };
    let irq = request_irq(function, card)?;

    live.line = irq.message.is_none();
    host.shared.segments.write64(0, live.events.phys(0));
    host.shared.segments.write32(8, EVENT_TRBS as u32);
    dma::wmb();
    op.write32(OP_CONFIG, host.max_slots);
    op.write64(OP_DCBAAP, host.shared.slots.phys(0));
    op.write64(OP_CRCR, host.shared.commands.dequeue());
    runtime.write32(RT_ERSTSZ, 1);
    runtime.write64(RT_ERDP, live.events.phys(0));
    runtime.write64(RT_ERSTBA, host.shared.segments.phys(0));
    runtime.write32(RT_IMOD, IMOD_40US);
    runtime.write32(RT_IMAN, IMAN_ENABLE | IMAN_PENDING);
    *card.irq.lock() = Some(irq);
    *card.live.lock() = Some(live);
    op.write32(OP_USBCMD, op.read32(OP_USBCMD) | CMD_RUN | CMD_INTERRUPTS);
    if let Some(device) = function.sysfs_device() {
        let _ = device.bind_driver(c"xhci_hcd");
    }

    let started = host.power_ports().and_then(|_| host.service(true));
    match started {
        Ok(()) => *place = Some(host),
        Err(_) => {
            klog::error(c"USB", format_args!("xHCI: does not answer"));
            host.stop();
        }
    }
    started
}

/// The hub thread (Linux hub_wq): it brings devices up and takes them out,
/// which sleeps, when an interrupt says that something changed.
extern "C" fn hub_thread() {
    loop {
        if WORK.wait_killable().is_err() {
            continue;
        }
        for card in &CARDS {
            let mut place = card.host.lock();

            if place.as_mut().is_some_and(|host| host.service(false).is_err()) {
                klog::error(c"USB", format_args!("xHCI: the controller is gone"));
                if let Some(host) = place.take() {
                    host.stop();
                }
            }
        }
    }
}

/// Look after the controllers from here on.
pub fn start_thread() -> Result {
    task::spawn_kernel(c"usb-hub", hub_thread)
}
