// SPDX-License-Identifier: GPL-3.0-only
//! The core of the inet stack: Ethernet in and out of the devices.
//!
//! A driver's netif_rx() only copies the frame and queues it on the
//! backlog (Linux netif_rx() -> enqueue_to_backlog()); the net_rx thread,
//! or a task that polls the devices, processes it outside the interrupt
//! (Linux net_rx_action()). One drainer at a time keeps the frames of a
//! flow in order. What goes to lo is processed by the CPU that sends it, as
//! Linux does in the softirq that ends the send: see loop_back().

use crate::errno::{Result, EINVAL, EMSGSIZE};
use crate::heap::HeapArray;
use crate::net::{Dev, DevHold, Draining, NetRef, PacketBuf, ETH_ALEN};
use crate::sync::{Completion, SpinLock};
use crate::task::{self, NR_CPUS};

/// Linux netdev_max_backlog.
const BACKLOG_MAX: usize = 1000;
/// Linux netdev_budget: the frames of lo a sender processes at a time.
const LOOP_BUDGET: usize = 300;
const ETH_HLEN: usize = 14;
pub const ETHERTYPE_ARP: u16 = 0x0806;
pub const ETHERTYPE_IP: u16 = 0x0800;
pub const ETHERTYPE_IPV6: u16 = 0x86dd;
const BROADCAST: [u8; ETH_ALEN] = [0xff; ETH_ALEN];
/// The thread also wakes this often (ns), in case a signal was missed.
const RX_THREAD_PERIOD_MS: u64 = 1000;

/// Frames that wait, each with what keeps its device.
struct Backlog<T> {
    /// On the heap, made with the first frame.
    ring: Option<HeapArray<Option<(T, PacketBuf)>>>,
    head: usize,
    len: usize,
}

impl<T> Backlog<T> {
    const EMPTY: Self = Self { ring: None, head: 0, len: 0 };

    fn push(&mut self, dev: T, frame: PacketBuf) -> bool {
        if self.len == BACKLOG_MAX {
            return false;
        }
        let at = (self.head + self.len) % BACKLOG_MAX;
        let Some(ring) = HeapArray::lazy(&mut self.ring, BACKLOG_MAX, |_| None) else {
            return false;
        };
        ring[at] = Some((dev, frame));
        self.len += 1;
        true
    }

    fn pop(&mut self) -> Option<(T, PacketBuf)> {
        if self.len == 0 {
            return None;
        }
        let item = self.ring.as_deref_mut()?[self.head].take();
        self.head = (self.head + 1) % BACKLOG_MAX;
        self.len -= 1;
        item
    }
}

/// A leaf: a driver may queue under its tx_lock (veth does).
static BACKLOG: SpinLock<Backlog<DevHold>> = SpinLock::new_leaf(Backlog::EMPTY);

/// What one CPU sent by lo, of any namespace, which the frame holds; apart
/// from those of the others in the cache.
#[repr(align(64))]
struct Looped(SpinLock<LoopQueue>);

struct LoopQueue {
    frames: Backlog<NetRef>,
    /// Somebody takes the frames out, one after the other: who queues one
    /// leaves it to them.
    busy: bool,
}

static LOOPED: [Looped; NR_CPUS] =
    [const { Looped(SpinLock::new_leaf(LoopQueue { frames: Backlog::EMPTY, busy: false })) }; NR_CPUS];

static RX_WAKE: Completion = Completion::new();

/// A driver received `frame`: queue a copy, for any context. False when it
/// is dropped.
pub fn rx(dev: DevHold, frame: &[u8]) -> bool {
    if frame.len() < ETH_HLEN {
        return false;
    }
    let Ok(buf) = PacketBuf::copy_from(frame) else {
        return false;
    };
    if !BACKLOG.lock().push(dev, buf) {
        return false;
    }
    RX_WAKE.complete();
    true
}

/// lo sends `frame`, that is, receives it (Linux loopback_xmit() and the
/// softirq that follows). Task context, no lock held but mutexes that the
/// receive path does not take. What it makes the stack send by lo waits in
/// the queue for this same loop: an answer never nests in its question.
pub fn loop_back(dev: Dev<'_>, frame: PacketBuf) {
    let Some(net) = dev.net().try_hold() else {
        return;
    };
    dev.count_looped(frame.as_slice().len());
    let queue = &LOOPED[task::cpu_id()].0;
    {
        let mut q = queue.lock();
        if !q.frames.push(net, frame) {
            drop(q);
            dev.count_rx_dropped();
            return;
        }
        if core::mem::replace(&mut q.busy, true) {
            return;
        }
    }
    deliver(queue);
}

/// Process the frames of `queue`, which the caller made busy. Past the
/// budget the receive thread goes on, and the sender with its own work.
fn deliver(queue: &SpinLock<LoopQueue>) {
    for _ in 0..LOOP_BUDGET {
        let (net, frame) = {
            let mut q = queue.lock();
            let Some(item) = q.frames.pop() else {
                q.busy = false;
                return;
            };
            item
        };
        if let Some(dev) = net.loopback() {
            receive(dev, &frame);
        }
    }
    queue.lock().busy = false;
    RX_WAKE.complete();
}

/// What the senders left in the queues of lo.
fn deliver_rest() {
    for Looped(queue) in &LOOPED {
        {
            let mut q = queue.lock();
            if q.busy || q.frames.len == 0 {
                continue;
            }
            q.busy = true;
        }
        deliver(queue);
    }
}

/// Process the backlog. A frame of a device that is gone is dropped.
fn drain(turn: &Draining) {
    loop {
        let item = BACKLOG.lock().pop();
        let Some((dev, frame)) = item else {
            return;
        };
        if let Some(dev) = turn.dev(&dev) {
            receive(dev, &frame);
        }
    }
}

/// Have the receive thread look at the timers now: one was armed from a
/// task, maybe sooner than it would wake.
pub fn kick() {
    RX_WAKE.complete();
}

/// One round of the receive thread: the backlog, then the neighbour,
/// IPv6 address and TCP timers; how long until a timer is due. Task
/// context, no lock held but rtnl: waits for a round on another CPU, then
/// takes what is left.
pub fn run() -> u64 {
    deliver_rest();
    let mut turn = Draining::begin();
    let now = crate::clock::uptime_ms();
    drain(&turn);
    // Every sender waits for this turn: the timers, of a millisecond, take
    // no more of it than one round in each.
    if turn.first_at(now) {
        crate::arp::tick(&turn, now);
        for net in turn.nets() {
            crate::netns::tick(net, now);
        }
    }
    drop(turn);
    u64::from(crate::tcp::tick()).min(RX_THREAD_PERIOD_MS)
}

pub fn thread() -> ! {
    let mut next_ms = RX_THREAD_PERIOD_MS;
    loop {
        let _ = RX_WAKE.wait_timeout(next_ms * 1_000_000);
        next_ms = run();
        crate::net::cleanup_namespaces();
    }
}

/// Linux eth_type_trans() and __netif_receive_skb(): the destination
/// filter, then ARP, IPv4 or IPv6; other EtherTypes are dropped.
fn receive(dev: Dev<'_>, frame: &PacketBuf) {
    // Nothing can have damaged a checksum that was never computed.
    let sum_good = frame.partial().is_some();
    let frame = frame.as_slice();
    // The packet sockets hear every frame first (Linux ptype_all).
    crate::packet::rcv(dev, frame);
    let dest: [u8; ETH_ALEN] = frame[..ETH_ALEN].try_into().unwrap_or([0; ETH_ALEN]);
    let ethertype = u16::from_be_bytes([frame[12], frame[13]]);
    let multicast = dest != BROADCAST && dest[0] & 1 != 0;

    if multicast {
        // The cards pass every group: IPv4 and IPv6 look for theirs.
        dev.count_multicast();
    }
    let payload = &frame[ETH_HLEN..];
    match ethertype {
        ETHERTYPE_ARP => crate::arp::rcv(dev, payload),
        ETHERTYPE_IP => crate::ipv4::rcv(dev, payload, sum_good),
        ETHERTYPE_IPV6 => crate::ipv6::rcv(dev, payload, sum_good),
        _ => dev.count_rx_dropped(),
    }
}

/// Linux dev_hard_header() + dev_queue_xmit(): prepend the Ethernet header.
/// A device that is down drops the frame, as the noop_qdisc does. A
/// checksum left to do is done here (Linux validate_xmit_skb()), unless lo
/// takes the packet.
pub fn send(dev: Dev<'_>, ethertype: u16, dest: &[u8; ETH_ALEN], mut pkt: PacketBuf) -> Result {
    if let (Some((start, at)), false) = (pkt.partial(), dev.is_loopback()) {
        crate::ipv4::finish_checksum(&mut pkt.as_mut_slice()[usize::from(start)..], usize::from(at));
        pkt.set_partial(None);
    }
    let payload = pkt.as_slice();
    if payload.is_empty() {
        return Err(EINVAL);
    }
    if payload.len() > dev.mtu() {
        return Err(EMSGSIZE);
    }
    if !dev.is_up() {
        return Ok(());
    }
    let mut frame = PacketBuf::zeroed(ETH_HLEN + payload.len())?;
    let bytes = frame.as_mut_slice();
    bytes[..ETH_ALEN].copy_from_slice(dest);
    bytes[ETH_ALEN..2 * ETH_ALEN].copy_from_slice(&dev.mac());
    bytes[12..ETH_HLEN].copy_from_slice(&ethertype.to_be_bytes());
    bytes[ETH_HLEN..].copy_from_slice(payload);
    frame.set_partial(pkt.partial().map(|(start, at)| (start + ETH_HLEN as u16, at)));
    crate::packet::xmit(dev, frame, None)
}
