// SPDX-License-Identifier: GPL-3.0-only
//! The core of the inet stack: Ethernet in and out of the devices.
//!
//! A driver's netif_rx() only copies the frame and queues it on the
//! backlog (Linux netif_rx() -> enqueue_to_backlog()); the net_rx thread,
//! or a task that polls the devices, processes it outside the interrupt
//! (Linux net_rx_action()). One drainer at a time keeps the frames of a
//! flow in order.

use crate::errno::{Result, EINVAL, EMSGSIZE};
use crate::heap::HeapArray;
use crate::net::{Dev, DevHold, Draining, PacketBuf, ETH_ALEN};
use crate::sync::{Completion, SpinLock};

/// Linux netdev_max_backlog.
const BACKLOG_MAX: usize = 1000;
const ETH_HLEN: usize = 14;
pub const ETHERTYPE_ARP: u16 = 0x0806;
pub const ETHERTYPE_IP: u16 = 0x0800;
pub const ETHERTYPE_IPV6: u16 = 0x86dd;
const BROADCAST: [u8; ETH_ALEN] = [0xff; ETH_ALEN];
/// The thread also wakes this often (ns), in case a signal was missed.
const RX_THREAD_PERIOD_MS: u64 = 1000;

struct Backlog {
    /// On the heap, made with the first frame.
    ring: Option<HeapArray<Option<(DevHold, PacketBuf)>>>,
    head: usize,
    len: usize,
}

impl Backlog {
    fn push(&mut self, dev: DevHold, frame: PacketBuf) -> bool {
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

    fn pop(&mut self) -> Option<(DevHold, PacketBuf)> {
        if self.len == 0 {
            return None;
        }
        let item = self.ring.as_deref_mut()?[self.head].take();
        self.head = (self.head + 1) % BACKLOG_MAX;
        self.len -= 1;
        item
    }
}

/// A leaf: a driver may queue under its tx_lock (loopback does).
static BACKLOG: SpinLock<Backlog> = SpinLock::new_leaf(Backlog {
    ring: None,
    head: 0,
    len: 0,
});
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

/// Process the backlog. A frame of a device that is gone is dropped.
fn drain(turn: &Draining) {
    loop {
        let item = BACKLOG.lock().pop();
        let Some((dev, frame)) = item else {
            return;
        };
        if let Some(dev) = turn.dev(&dev) {
            receive(dev, frame.as_slice());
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
fn receive(dev: Dev<'_>, frame: &[u8]) {
    // The packet sockets hear every frame first (Linux ptype_all).
    crate::packet::rcv(dev, frame);
    let dest: [u8; ETH_ALEN] = frame[..ETH_ALEN].try_into().unwrap_or([0; ETH_ALEN]);
    let ethertype = u16::from_be_bytes([frame[12], frame[13]]);
    let multicast = dest != BROADCAST && dest[0] & 1 != 0;

    if multicast {
        dev.count_multicast();
        // No IPv4 multicast group is joined yet; ARP may come multicast,
        // and IPv6 checks its groups (Neighbor Discovery) itself.
        if ethertype != ETHERTYPE_ARP && ethertype != ETHERTYPE_IPV6 {
            dev.count_rx_dropped();
            return;
        }
    }
    let payload = &frame[ETH_HLEN..];
    match ethertype {
        ETHERTYPE_ARP => crate::arp::rcv(dev, payload),
        ETHERTYPE_IP => crate::ipv4::rcv(dev, payload),
        ETHERTYPE_IPV6 => crate::ipv6::rcv(dev, payload),
        _ => dev.count_rx_dropped(),
    }
}

/// Linux dev_hard_header() + dev_queue_xmit(): prepend the Ethernet header.
/// A device that is down drops the frame, as the noop_qdisc does.
pub fn send(dev: Dev<'_>, ethertype: u16, dest: &[u8; ETH_ALEN], payload: &[u8]) -> Result {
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
    crate::packet::xmit(dev, frame.as_slice(), None)
}
