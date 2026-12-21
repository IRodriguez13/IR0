// SPDX-License-Identifier: GPL-3.0-only
//! xHCI controller: reset, one connected port, its device descriptor.

use crate::clock;
use crate::dma::{self, DmaBuf};
use crate::errno::{Result, EIO, ENODEV, ENXIO, ETIMEDOUT};
use crate::klog;
use crate::mmio::Regs;
use crate::pci;

pub const DESCRIPTOR_SIZE: usize = 18;
const DESCRIPTOR_DEVICE: u8 = 1;

/// The registers this driver uses are in the first 64 KiB of the BAR.
const REGS_SIZE: usize = 0x10000;

const CAP_HCSPARAMS1: usize = 0x04;
const CAP_HCCPARAMS1: usize = 0x10;
const CAP_DBOFF: usize = 0x14;
const CAP_RTSOFF: usize = 0x18;
const HCC_CONTEXT_64: u32 = 1 << 2;

const OP_USBCMD: usize = 0x00;
const OP_USBSTS: usize = 0x04;
const OP_CRCR: usize = 0x18;
const OP_DCBAAP: usize = 0x30;
const OP_CONFIG: usize = 0x38;
const OP_PORTSC: usize = 0x400;
const PORT_SIZE: usize = 0x10;
const PORTS_MAX: usize = 255;
const CMD_RUN: u32 = 1 << 0;
const CMD_RESET: u32 = 1 << 1;
const STS_HALTED: u32 = 1 << 0;
const STS_NOT_READY: u32 = 1 << 11;

const PORT_CONNECTED: u32 = 1 << 0;
const PORT_ENABLED: u32 = 1 << 1;
const PORT_RESET: u32 = 1 << 4;
const PORT_RESET_CHANGE: u32 = 1 << 21;
/// Written as ones these clear a change or disable the port.
const PORT_WRITE_ONE: u32 = PORT_ENABLED | 0x7f << 17;

/// Interrupter 0, from the runtime registers on.
const RT_ERSTSZ: usize = 0x28;
const RT_ERSTBA: usize = 0x30;
const RT_ERDP: usize = 0x38;
const RT_SIZE: usize = 0x40;
const ERDP_BUSY: u64 = 1 << 3;

const SLOTS: usize = 256;
const SLOTS_ENABLED: u32 = 1;

const TRB_SIZE: usize = 16;
const RING_TRBS: usize = 64;
const TRB_CYCLE: u32 = 1 << 0;
const TRB_TOGGLE: u32 = 1 << 1;
const TRB_SHORT_OK: u32 = 1 << 2;
const TRB_INTERRUPT: u32 = 1 << 5;
const TRB_IMMEDIATE: u32 = 1 << 6;
const TRB_IN: u32 = 1 << 16;
const SETUP_IN_DATA: u32 = 3 << 16;

const TYPE_SETUP: u32 = 2;
const TYPE_DATA: u32 = 3;
const TYPE_STATUS: u32 = 4;
const TYPE_LINK: u32 = 6;
const TYPE_ENABLE_SLOT: u32 = 9;
const TYPE_ADDRESS_DEVICE: u32 = 11;
const TYPE_TRANSFER_EVENT: u32 = 32;
const TYPE_COMMAND_EVENT: u32 = 33;

const CODE_SUCCESS: u32 = 1;
const CODE_SHORT_PACKET: u32 = 13;

const EP_CONTROL: u32 = 4;
const EP0_PACKET: u32 = 8;

/// The device behind a port.
pub struct Device {
    pub port: u32,
    pub descriptor: [u8; DESCRIPTOR_SIZE],
}

struct Event {
    code: u32,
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

/// TRBs that the driver makes. The last one is a link to the first.
struct Ring {
    buf: DmaBuf,
    next: usize,
    cycle: u32,
}

impl Ring {
    fn new() -> Result<Self> {
        Ok(Self {
            buf: DmaBuf::zeroed(RING_TRBS * TRB_SIZE)?,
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

    fn push(&mut self, param: u64, status: u32, kind: u32, flags: u32) {
        self.put(param, status, kind << 10 | flags);
        self.next += 1;
        if self.next == RING_TRBS - 1 {
            self.put(self.buf.phys(0), 0, TYPE_LINK << 10 | TRB_TOGGLE);
            self.next = 0;
            self.cycle ^= TRB_CYCLE;
        }
    }
}

/// What the controller reads and writes on its own while it runs.
struct Memory {
    slots: DmaBuf,
    commands: Ring,
    events: DmaBuf,
    segments: DmaBuf,
    input: DmaBuf,
    output: DmaBuf,
    control: Ring,
    data: DmaBuf,
}

struct Xhci<'a> {
    op: Regs,
    runtime: Regs,
    doorbells: Regs,
    ports: usize,
    context: usize,
    mem: &'a mut Memory,
    event: usize,
    event_cycle: u32,
}

impl Memory {
    fn new(context: usize) -> Result<Self> {
        Ok(Self {
            slots: DmaBuf::zeroed(SLOTS * 8)?,
            commands: Ring::new()?,
            events: DmaBuf::zeroed(RING_TRBS * TRB_SIZE)?,
            segments: DmaBuf::zeroed(16)?,
            input: DmaBuf::zeroed(context * 33)?,
            output: DmaBuf::zeroed(context * 32)?,
            control: Ring::new()?,
            data: DmaBuf::zeroed(64)?,
        })
    }
}

fn halt(op: &Regs) -> Result {
    op.write32(OP_USBCMD, op.read32(OP_USBCMD) & !CMD_RUN);
    wait(200, || op.read32(OP_USBSTS) & STS_HALTED != 0)
}

fn reset(op: &Regs) -> Result {
    halt(op)?;
    op.write32(OP_USBCMD, CMD_RESET);
    wait(500, || {
        op.read32(OP_USBCMD) & CMD_RESET == 0 && op.read32(OP_USBSTS) & STS_NOT_READY == 0
    })
}

impl Xhci<'_> {
    fn start(&mut self) {
        let mem = &mut *self.mem;

        mem.segments.write64(0, mem.events.phys(0));
        mem.segments.write32(8, RING_TRBS as u32);
        dma::wmb();
        self.op.write32(OP_CONFIG, SLOTS_ENABLED);
        self.op.write64(OP_DCBAAP, mem.slots.phys(0));
        self.op
            .write64(OP_CRCR, mem.commands.buf.phys(0) | TRB_CYCLE as u64);
        self.runtime.write32(RT_ERSTSZ, 1);
        self.runtime.write64(RT_ERDP, mem.events.phys(0));
        self.runtime.write64(RT_ERSTBA, mem.segments.phys(0));
        self.op
            .write32(OP_USBCMD, self.op.read32(OP_USBCMD) | CMD_RUN);
    }

    /// The next event, if there is one: its type, and what it says.
    fn poll_event(&mut self) -> Option<(u32, Event)> {
        let at = self.event * TRB_SIZE;
        let control = self.mem.events.read32(at + 12);

        if control & TRB_CYCLE != self.event_cycle {
            return None;
        }
        dma::rmb();
        let status = self.mem.events.read32(at + 8);

        self.event += 1;
        if self.event == RING_TRBS {
            self.event = 0;
            self.event_cycle ^= TRB_CYCLE;
        }
        let next = self.mem.events.phys(self.event * TRB_SIZE);
        self.runtime.write64(RT_ERDP, next | ERDP_BUSY);
        Some((
            control >> 10 & 0x3f,
            Event {
                code: status >> 24,
                slot: control >> 24,
            },
        ))
    }

    /// The next event of type `kind`; the others are not for us.
    fn wait_event(&mut self, kind: u32) -> Result<Event> {
        let mut found = None;

        wait(500, || {
            // No more than a ring of them at a time: then the clock.
            for _ in 0..RING_TRBS {
                match self.poll_event() {
                    Some((got, event)) if got == kind => {
                        found = Some(event);
                        return true;
                    }
                    Some(_) => continue,
                    None => break,
                }
            }
            false
        })?;
        found.ok_or(EIO)
    }

    /// Run a command: the slot that its completion names.
    fn command(&mut self, param: u64, kind: u32, flags: u32) -> Result<u32> {
        self.mem.commands.push(param, 0, kind, flags);
        self.doorbells.write32(0, 0);
        let event = self.wait_event(TYPE_COMMAND_EVENT)?;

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

    /// Reset the first port with a device: its number and speed.
    fn connected_port(&self) -> Result<(usize, u32)> {
        for port in 1..=self.ports {
            if self.port_status(port) & PORT_CONNECTED == 0 {
                continue;
            }
            self.port_set(port, PORT_RESET);
            if wait(200, || self.port_status(port) & PORT_RESET_CHANGE != 0).is_ok() {
                self.port_set(port, PORT_RESET_CHANGE);
                return Ok((port, self.port_status(port) >> 10 & 0xf));
            }
        }
        Err(ENODEV)
    }

    /// Give the device on `port` an address: its slot.
    fn address(&mut self, port: usize, speed: u32) -> Result<u32> {
        let slot = self.command(0, TYPE_ENABLE_SLOT, 0)?;

        if slot == 0 || slot as usize >= SLOTS {
            return Err(EIO);
        }
        let input = &mut self.mem.input;
        let slot_context = self.context;
        let ep0_context = self.context * 2;

        input.write32(4, 0x3);
        input.write32(slot_context, 1 << 27 | speed << 20);
        input.write32(slot_context + 4, (port as u32) << 16);
        input.write32(ep0_context + 4, 3 << 1 | EP_CONTROL << 3 | EP0_PACKET << 16);
        input.write64(
            ep0_context + 8,
            self.mem.control.buf.phys(0) | TRB_CYCLE as u64,
        );
        input.write32(ep0_context + 16, 8);
        let input = input.phys(0);

        self.mem
            .slots
            .write64(slot as usize * 8, self.mem.output.phys(0));
        dma::wmb();
        self.command(input, TYPE_ADDRESS_DEVICE, slot << 24)?;
        Ok(slot)
    }

    /// GET_DESCRIPTOR(DEVICE).
    fn descriptor(&mut self, slot: u32) -> Result<[u8; DESCRIPTOR_SIZE]> {
        let size = DESCRIPTOR_SIZE as u64;
        let setup = 0x80 | 0x06 << 8 | 0x0100 << 16 | size << 48;
        let data = self.mem.data.phys(0);
        let control = &mut self.mem.control;

        control.push(setup, 8, TYPE_SETUP, TRB_IMMEDIATE | SETUP_IN_DATA);
        control.push(data, size as u32, TYPE_DATA, TRB_IN | TRB_SHORT_OK);
        control.push(0, 0, TYPE_STATUS, TRB_INTERRUPT);
        self.doorbells.write32(slot as usize * 4, 1);

        let event = self.wait_event(TYPE_TRANSFER_EVENT)?;
        if event.code != CODE_SUCCESS && event.code != CODE_SHORT_PACKET {
            return Err(EIO);
        }
        dma::rmb();
        let mut desc = [0; DESCRIPTOR_SIZE];
        for (off, byte) in desc.iter_mut().enumerate() {
            *byte = self.mem.data.read8(off);
        }
        if (desc[0] as usize) < DESCRIPTOR_SIZE || desc[1] != DESCRIPTOR_DEVICE {
            return Err(EIO);
        }
        Ok(desc)
    }

    fn find_device(&mut self) -> Result<Device> {
        self.start();
        let (port, speed) = self
            .connected_port()
            .inspect_err(|_| klog::info(c"USB", format_args!("xHCI: no connected port")))?;
        let slot = self
            .address(port, speed)
            .inspect_err(|_| klog::info(c"USB", format_args!("xHCI: port {port}: no address")))?;
        let descriptor = self
            .descriptor(slot)
            .inspect_err(|_| klog::info(c"USB", format_args!("xHCI: port {port}: no descriptor")))?;

        Ok(Device {
            port: port as u32,
            descriptor,
        })
    }
}

/// The first device behind the controller, which is left stopped.
pub fn probe(function: &pci::Function) -> Result<Device> {
    let bar = function.bar0_memory().ok_or(ENXIO)?;

    function.enable();
    let regs = Regs::map(bar, REGS_SIZE)?;
    let ports = (regs.read32(CAP_HCSPARAMS1) >> 24) as usize;
    let context = if regs.read32(CAP_HCCPARAMS1) & HCC_CONTEXT_64 != 0 {
        64
    } else {
        32
    };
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

    reset(&op)?;
    let mut mem = Memory::new(context)?;
    let device = Xhci {
        op,
        runtime,
        doorbells,
        ports,
        context,
        mem: &mut mem,
        event: 0,
        event_cycle: TRB_CYCLE,
    }
    .find_device();

    // It may still write to its memory: that is freed only once it stopped.
    if reset(&op).is_err() {
        klog::error(c"USB", format_args!("xHCI: does not stop"));
        core::mem::forget(mem);
    }
    device
}
