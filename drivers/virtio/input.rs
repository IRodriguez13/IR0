// SPDX-License-Identifier: GPL-3.0-only
//! virtio-input (virtio 1.x, 5.8) on PCI or MMIO: a tablet, a keyboard or
//! a mouse whose events arrive already in evdev form. The configuration
//! space says what the device reports; each event the device writes to a
//! buffer of queue 0 goes to the input core as it is, and the buffer back
//! to the device.

use core::sync::atomic::{AtomicUsize, Ordering};

use crate::dma::DmaBuf;
use crate::errno::{Result, EINVAL, ENOSPC};
use crate::heap;
use crate::input::{AbsInfo, Builder, Id, InputDev};
use crate::irq::{self, Handler, Registration};
use crate::klog;
use crate::sync::SpinLock;
use crate::virtio::{Buf, Queue, Transport};

const MAX_DEVICES: usize = 4;
const EVENT_QUEUE: u16 = 0;
const EVENT_SLOTS: u16 = 64;
/// struct virtio_input_event: le16 type, le16 code, le32 value.
const EVENT_LEN: usize = 8;

// struct virtio_input_config
const CFG_SELECT: usize = 0;
const CFG_SUBSEL: usize = 1;
const CFG_SIZE: usize = 2;
const CFG_U: usize = 8;
const SEL_ID_NAME: u8 = 0x01;
const SEL_ID_DEVIDS: u8 = 0x03;
const SEL_PROP_BITS: u8 = 0x10;
const SEL_EV_BITS: u8 = 0x11;
const SEL_ABS_INFO: u8 = 0x12;

// Linux uapi/linux/input-event-codes.h
const EV_KEY: u8 = 0x01;
const EV_REL: u8 = 0x02;
const EV_ABS: u8 = 0x03;
const EV_MSC: u8 = 0x04;
const EV_SW: u8 = 0x05;
const EV_LED: u8 = 0x11;
const EV_SND: u8 = 0x12;
const EV_REP: u8 = 0x14;
/// The event types whose codes the device lists (Linux virtinput_probe()).
const EV_TYPES: [u8; 7] = [EV_KEY, EV_REL, EV_ABS, EV_MSC, EV_SW, EV_LED, EV_SND];

#[derive(Clone, Copy, Default)]
struct Event {
    ty: u16,
    code: u16,
    value: i32,
}

struct Events {
    transport: Transport,
    queue: Queue,
    /// One EVENT_LEN slot per descriptor the device may fill.
    buf: DmaBuf,
    /// The slot of each descriptor the device holds, by head index.
    slot_of: [Option<u16>; EVENT_SLOTS as usize],
    dev: Option<&'static InputDev>,
}

struct Card {
    events: SpinLock<Option<Events>>,
    irq: SpinLock<Option<Registration>>,
}

impl Card {
    const fn new() -> Self {
        Self { events: SpinLock::new(None), irq: SpinLock::new(None) }
    }
}

static CARDS: [Card; MAX_DEVICES] = [const { Card::new() }; MAX_DEVICES];
static NEXT: AtomicUsize = AtomicUsize::new(0);

impl Events {
    /// Offer slot `slot` to the device.
    fn post(&mut self, slot: u16) -> Result {
        let phys = self.buf.phys(slot as usize * EVENT_LEN);
        let head = self.queue.add(&[Buf { phys, len: EVENT_LEN as u32, device_writes: true }])?;
        *self.slot_of.get_mut(head as usize).ok_or(EINVAL)? = Some(slot);
        Ok(())
    }

    /// Each event the device wrote, copied into `out` (at most its length),
    /// its slot back to the device. Returns how many were copied.
    fn service(&mut self, out: &mut [Event]) -> usize {
        let mut n = 0;
        let mut posted = false;
        while n < out.len() {
            let Some((head, len)) = self.queue.pop_used() else {
                break;
            };
            let Some(slot) = self.slot_of.get_mut(head as usize).and_then(Option::take) else {
                continue;
            };
            let off = slot as usize * EVENT_LEN;
            if let (Some(e), true) = (out.get_mut(n), len as usize >= EVENT_LEN) {
                *e = Event {
                    ty: self.buf.read16(off),
                    code: self.buf.read16(off + 2),
                    value: self.buf.read32(off + 4) as i32,
                };
                n += 1;
            }
            posted |= self.post(slot).is_ok();
        }
        if posted {
            self.transport.notify(&self.queue);
        }
        n
    }
}

impl Handler for Card {
    /// The events go to the input core after the queue lock is dropped:
    /// input_event() takes the device's own lock, which ranks above it.
    fn handle(&self) {
        let mut batch = [Event::default(); EVENT_SLOTS as usize];
        if !self.events.lock().as_ref().is_some_and(|ev| ev.transport.ack_interrupt().is_some()) {
            return;
        }
        loop {
            let (n, dev) = match self.events.lock().as_mut() {
                Some(ev) => (ev.service(&mut batch), ev.dev),
                None => return,
            };
            if let Some(dev) = dev {
                for e in batch.iter().take(n) {
                    dev.event(e.ty, e.code, e.value);
                }
            }
            if n < batch.len() {
                return;
            }
        }
    }
}

/// What `select`/`subsel` show: its size, at most the 128 bytes of u.
fn config_select(t: &Transport, select: u8, subsel: u8) -> usize {
    t.config_write8(CFG_SELECT, select);
    t.config_write8(CFG_SUBSEL, subsel);
    (t.config_read8(CFG_SIZE) as usize).min(128)
}

fn config_u16(t: &Transport, off: usize) -> u16 {
    u16::from_le_bytes([t.config_read8(CFG_U + off), t.config_read8(CFG_U + off + 1)])
}

/// Each bit set in the bitmap `select`/`subsel` shows, by number.
fn config_bits(t: &Transport, select: u8, subsel: u8, mut f: impl FnMut(u16)) {
    let size = config_select(t, select, subsel);
    let mut bytes = [0u8; 128];
    for (i, b) in bytes.iter_mut().enumerate().take(size) {
        *b = t.config_read8(CFG_U + i);
    }
    for (i, &b) in bytes.iter().enumerate().take(size) {
        for bit in 0..8 {
            if b & (1 << bit) != 0 {
                f((i * 8 + bit) as u16);
            }
        }
    }
}

/// The input device the configuration describes (Linux virtinput_probe()).
fn describe(t: &Transport) -> Result<Builder> {
    let mut name = [0u8; 128];
    let len = config_select(t, SEL_ID_NAME, 0);
    for (i, b) in name.iter_mut().enumerate().take(len) {
        *b = t.config_read8(CFG_U + i);
    }
    let id = if config_select(t, SEL_ID_DEVIDS, 0) >= 8 {
        Id {
            bustype: config_u16(t, 0),
            vendor: config_u16(t, 2),
            product: config_u16(t, 4),
            version: config_u16(t, 6),
        }
    } else {
        Id::default()
    };
    let mut b = Builder::new(&name[..len], id, t.sysfs_device())?;
    config_bits(t, SEL_PROP_BITS, 0, |p| b.property(p));
    for ty in EV_TYPES {
        config_bits(t, SEL_EV_BITS, ty, |code| b.capability(ty as u16, code));
    }
    if config_select(t, SEL_EV_BITS, EV_REP) > 0 {
        b.capability(EV_REP as u16, 0);
    }
    let mut axes = [0u16; 64];
    let mut n = 0;
    config_bits(t, SEL_EV_BITS, EV_ABS, |axis| {
        if let Some(a) = axes.get_mut(n) {
            *a = axis;
            n += 1;
        }
    });
    for &axis in axes.iter().take(n) {
        if config_select(t, SEL_ABS_INFO, axis as u8) < 20 {
            continue;
        }
        let word = |i: usize| t.config_read32(CFG_U + 4 * i) as i32;
        b.abs(axis, AbsInfo { min: word(0), max: word(1), fuzz: word(2), flat: word(3), res: word(4) });
    }
    Ok(b)
}

pub fn probe(transport: Transport) -> Result {
    let index = NEXT.fetch_add(1, Ordering::Relaxed);
    let Some(card) = CARDS.get(index) else {
        transport.fail();
        return Err(ENOSPC);
    };
    transport.negotiate(0)?;
    let builder = describe(&transport).inspect_err(|_| transport.fail())?;
    let queue = transport.queue(EVENT_QUEUE, EVENT_SLOTS).inspect_err(|_| transport.fail())?;
    let buf = DmaBuf::zeroed(EVENT_SLOTS as usize * EVENT_LEN).inspect_err(|_| transport.fail())?;
    let irq = transport.irq();
    *card.events.lock() = Some(Events { transport, queue, buf, slot_of: [None; EVENT_SLOTS as usize], dev: None });
    let fail = |card: &Card| {
        if let Some(ev) = card.events.lock().take() {
            ev.transport.fail();
        }
    };
    let filled = card.events.lock().as_mut().map_or(Err(EINVAL), |ev| {
        (0..ev.queue.size()).try_for_each(|slot| ev.post(slot))
    });
    if let Err(err) = filled {
        fail(card);
        return Err(err);
    }
    let dev = builder.register().and_then(heap::leak).inspect_err(|_| fail(card))?;
    let registration = irq::request(irq, card, c"virtio_input").inspect_err(|_| fail(card))?;
    *card.irq.lock() = Some(registration);
    if let Some(ev) = card.events.lock().as_mut() {
        ev.dev = Some(dev);
        ev.transport.ready();
        ev.transport.notify(&ev.queue);
    }
    klog::info(c"VIRTIO_INPUT", format_args!("input device {}", index));
    Ok(())
}
