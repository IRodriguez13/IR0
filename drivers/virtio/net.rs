// SPDX-License-Identifier: GPL-3.0-only
//! virtio-net (virtio 1.x, 5.1) on PCI or MMIO: each card is an eth<n>.
//! Receive buffers wait on queue 0 for the device to fill them; frames to
//! send go out on queue 1, each with its virtio_net_hdr, and the buffer is
//! taken back when the device has sent it.

use core::ffi::CStr;
use core::sync::atomic::{AtomicUsize, Ordering};

use crate::dma::DmaBuf;
use crate::errno::{Result, EINVAL, EMSGSIZE, ENOBUFS, ENODEV, ENOSPC};
use crate::heap::HeapArray;
use crate::irq::{self, Handler, Registration};
use crate::klog;
use crate::net::{self, NetDev, ETH_ALEN};
use crate::sync::SpinLock;
use crate::virtio::{Buf, Queue, Transport};

const MAX_CARDS: usize = 4;
const RX_QUEUE: u16 = 0;
const TX_QUEUE: u16 = 1;
const RX_SLOTS: u16 = 64;
/// More than a full TCP window of segments (45), with the ACKs beside it.
const TX_SLOTS: u16 = 128;
/// The device's MAC address is in its configuration space.
const F_MAC: u64 = 1 << 5;
/// struct virtio_net_hdr_v1 (num_buffers included with VERSION_1).
const HDR_LEN: usize = 12;
/// A whole Ethernet frame, a VLAN tag included, after the header.
const FRAME_MAX: usize = 1518;
const BUF_LEN: usize = HDR_LEN + FRAME_MAX;
const ETH_HLEN: usize = 14;

struct Ring {
    queue: Queue,
    /// The buffer of each descriptor the device holds, by head index.
    bufs: HeapArray<Option<DmaBuf>>,
}

/// The receive side: what the interrupt and the stack's polls look at.
struct Rx {
    ring: Ring,
    dev: Option<NetDev>,
}

/// The send side, and the transport: taken under the device's transmit
/// lock, so a leaf. Its buffers are made at probe and used again: no
/// allocation with interrupts off.
struct Tx {
    transport: Transport,
    ring: Ring,
    free: HeapArray<Option<DmaBuf>>,
}

/// Locks in that order: rx, then tx.
struct Card {
    rx: SpinLock<Option<Rx>>,
    tx: SpinLock<Option<Tx>>,
    irq: SpinLock<Option<Registration>>,
}

impl Card {
    const fn new() -> Self {
        Self {
            rx: SpinLock::new(None),
            tx: SpinLock::new_leaf(None),
            irq: SpinLock::new(None),
        }
    }

    /// Frames the device received to the stack, their buffers back to it,
    /// and sent buffers taken back.
    fn service(&self) {
        let mut guard = self.rx.lock();
        let Some(rx) = guard.as_mut() else {
            return;
        };
        let mut posted = false;
        while let Some((head, len)) = rx.ring.queue.pop_used() {
            let Some(buf) = rx.ring.bufs.get_mut(head as usize).and_then(Option::take) else {
                continue;
            };
            let len = len as usize;
            if let Some(dev) = rx.dev {
                if len >= HDR_LEN + ETH_HLEN && len <= BUF_LEN {
                    dev.rx(buf.bytes(HDR_LEN, len - HDR_LEN));
                } else {
                    dev.count_rx_error();
                }
            }
            posted |= rx_post(&mut rx.ring, buf).is_ok();
        }
        if let Some(tx) = self.tx.lock().as_mut() {
            if posted {
                tx.transport.notify(&rx.ring.queue);
            }
            tx.reclaim();
        }
    }
}

static CARDS: [Card; MAX_CARDS] = [const { Card::new() }; MAX_CARDS];
static NEXT: AtomicUsize = AtomicUsize::new(0);

/// Offer an empty receive buffer to the device.
fn rx_post(ring: &mut Ring, buf: DmaBuf) -> Result {
    let head = ring.queue.add(&[Buf { phys: buf.phys(0), len: BUF_LEN as u32, device_writes: true }])?;
    let slot = ring.bufs.get_mut(head as usize).ok_or(EINVAL)?;
    *slot = Some(buf);
    Ok(())
}

impl Tx {
    /// Buffers the device has sent go back to the pool.
    fn reclaim(&mut self) {
        while let Some((head, _)) = self.ring.queue.pop_used() {
            let Some(buf) = self.ring.bufs.get_mut(head as usize).and_then(Option::take) else {
                continue;
            };
            if let Some(slot) = self.free.iter_mut().find(|b| b.is_none()) {
                *slot = Some(buf);
            }
        }
    }

    fn send(&mut self, dev: NetDev, frame: &[u8]) -> Result {
        if frame.len() < ETH_HLEN {
            return Err(EINVAL);
        }
        if frame.len() > FRAME_MAX {
            return Err(EMSGSIZE);
        }
        self.reclaim();
        let mut buf = self.free.iter_mut().find_map(Option::take).ok_or(ENOBUFS)?;
        // The header stays zero: no checksum offload, no segmentation.
        buf.write_bytes(HDR_LEN, frame);
        let added = self.ring.queue.add(&[Buf {
            phys: buf.phys(0),
            len: (HDR_LEN + frame.len()) as u32,
            device_writes: false,
        }]);
        let head = match added {
            Ok(head) => head as usize,
            Err(err) => {
                if let Some(slot) = self.free.iter_mut().find(|b| b.is_none()) {
                    *slot = Some(buf);
                }
                return Err(if err == ENOSPC { ENOBUFS } else { err });
            }
        };
        if let Some(slot) = self.ring.bufs.get_mut(head) {
            *slot = Some(buf);
        }
        self.transport.notify(&self.ring.queue);
        dev.count_tx(frame.len());
        Ok(())
    }
}

impl Handler for Card {
    fn handle(&self) {
        let ours = self.tx.lock().as_ref().is_some_and(|tx| tx.transport.ack_interrupt().is_some());
        if ours {
            self.service();
        }
    }
}

impl net::Driver for Card {
    fn xmit(&self, dev: NetDev, frame: &[u8]) -> Result {
        let result = match self.tx.lock().as_mut() {
            Some(tx) => tx.send(dev, frame),
            None => Err(ENODEV),
        };
        if result.is_err() {
            dev.count_tx_error();
        }
        result
    }

    fn poll(&self, _dev: NetDev) {
        self.service();
    }
}

/// The address the device reports, or a random locally administered one.
fn mac_of(transport: &Transport, features: u64) -> [u8; ETH_ALEN] {
    let mut mac = [0u8; ETH_ALEN];
    if features & F_MAC != 0 {
        let lo = transport.config_read32(0).to_le_bytes();
        let hi = transport.config_read32(4).to_le_bytes();
        mac[..4].copy_from_slice(&lo);
        mac[4..].copy_from_slice(&hi[..2]);
    } else {
        let r = crate::random::get_u32().to_le_bytes();
        mac = [0x02, 0x00, r[0], r[1], r[2], r[3]];
    }
    mac
}

/// Both queues, every receive buffer offered (not yet notified: that
/// waits for DRIVER_OK), and the send buffers. Their tables are on the heap:
/// they are kilobytes, too much for a boot stack.
fn start(card: &Card, transport: Transport) -> Result {
    let queues = transport
        .queue(RX_QUEUE, RX_SLOTS)
        .and_then(|rx| Ok((rx, transport.queue(TX_QUEUE, TX_SLOTS)?)));
    let (rx_queue, tx_queue) = queues.inspect_err(|_| transport.fail())?;
    let slots = |n: u16| HeapArray::new(n.into(), |_| None);
    let tables = slots(RX_SLOTS).and_then(|rx| Ok((rx, slots(TX_SLOTS)?, slots(TX_SLOTS)?)));
    let (rx_bufs, tx_bufs, free) = tables.inspect_err(|_| transport.fail())?;
    *card.tx.lock() = Some(Tx { transport, ring: Ring { queue: tx_queue, bufs: tx_bufs }, free });
    *card.rx.lock() = Some(Rx { ring: Ring { queue: rx_queue, bufs: rx_bufs }, dev: None });
    let filled = (|| -> Result {
        if let Some(rx) = card.rx.lock().as_mut() {
            for _ in 0..rx.ring.queue.size() {
                rx_post(&mut rx.ring, DmaBuf::zeroed(BUF_LEN)?)?;
            }
        }
        if let Some(tx) = card.tx.lock().as_mut() {
            let n = tx.ring.queue.size() as usize;
            for slot in tx.free.iter_mut().take(n) {
                *slot = Some(DmaBuf::zeroed(BUF_LEN)?);
            }
        }
        Ok(())
    })();
    if filled.is_err() {
        *card.rx.lock() = None;
        if let Some(tx) = card.tx.lock().take() {
            tx.transport.fail();
        }
    }
    filled
}

pub fn probe(transport: Transport) -> Result {
    let index = NEXT.fetch_add(1, Ordering::Relaxed);
    let Some(card) = CARDS.get(index) else {
        transport.fail();
        return Err(ENOSPC);
    };
    let features = transport.negotiate(F_MAC)?;
    let mac = mac_of(&transport, features);
    let parent = transport.sysfs_device();
    let irq = transport.irq();
    start(card, transport)?;
    let name: &'static CStr = c"virtio_net";
    let registration = irq::request(irq, card, name).inspect_err(|_| {
        if let Some(tx) = card.tx.lock().take() {
            tx.transport.fail();
        }
    })?;
    // The handler serves the card: the stack waits for its interrupt.
    let dev = net::register(card, mac, parent, Some(&registration))?;
    *card.irq.lock() = Some(registration);
    let mut rx = card.rx.lock();
    if let (Some(rx), Some(tx)) = (rx.as_mut(), card.tx.lock().as_ref()) {
        rx.dev = Some(dev);
        tx.transport.ready();
        tx.transport.notify(&rx.ring.queue);
    }
    drop(rx);
    klog::info(
        c"VIRTIO_NET",
        format_args!(
            "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
        ),
    );
    Ok(())
}
