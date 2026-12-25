// SPDX-License-Identifier: GPL-3.0-only
//! ARP and the neighbour table (Linux net/ipv4/arp.c, net/core/neighbour.c).
//!
//! A packet for a next hop without a link-layer address waits on its
//! neighbour entry while a request goes out; the reply sends what waits.
//! Nothing spins: the net_rx thread retries the requests and expires the
//! entries in tick().

use crate::clock;
use crate::errno::{Result, ENOMEM};
use crate::heap::HeapArray;
use crate::net::{NetDev, PacketBuf, ETH_ALEN};
use crate::net_core::{self, ETHERTYPE_ARP, ETHERTYPE_IP};
use crate::sync::SpinLock;

const ARP_LEN: usize = 28;
const ARPHRD_ETHER: u16 = 1;
const OP_REQUEST: u16 = 1;
const OP_REPLY: u16 = 2;
const NEIGH_MAX: usize = 64;
/// Linux unres_qlen is in bytes; a few packets per entry suffice here.
const QUEUE_MAX: usize = 8;
/// Linux retrans_time (1 s) and mcast_solicit (3).
const RETRANS_MS: u32 = 1000;
const PROBES: u8 = 3;
/// How long an answer is trusted before it is asked again.
const REACHABLE_MS: u32 = 5 * 60 * 1000;
const BROADCAST_MAC: [u8; ETH_ALEN] = [0xff; ETH_ALEN];

enum State {
    /// Requests sent so far, the uptime of the last one.
    Incomplete { probes: u8, sent: u32 },
    Reachable { confirmed: u32 },
}

struct Neigh {
    dev: NetDev,
    ip: u32,
    mac: [u8; ETH_ALEN],
    state: State,
    queue: [Option<PacketBuf>; QUEUE_MAX],
}

impl Neigh {
    fn new(dev: NetDev, ip: u32, state: State) -> Self {
        Self { dev, ip, mac: [0; ETH_ALEN], state, queue: [const { None }; QUEUE_MAX] }
    }

    /// Queue a packet; when full the oldest gives way.
    fn hold(&mut self, pkt: PacketBuf) {
        if self.queue[QUEUE_MAX - 1].is_some() {
            self.queue.rotate_left(1);
            self.queue[QUEUE_MAX - 1] = None;
        }
        if let Some(slot) = self.queue.iter_mut().find(|q| q.is_none()) {
            *slot = Some(pkt);
        }
    }
}

/// Taken by the protocols with their own lock held: level 2c. Frames are
/// sent after it is released. On the heap, made on first use.
static TABLE: SpinLock<Option<HeapArray<Option<Neigh>>>> = SpinLock::new_inner(None);

fn table(slot: &mut Option<HeapArray<Option<Neigh>>>) -> Option<&mut [Option<Neigh>]> {
    HeapArray::lazy(slot, NEIGH_MAX, |_| None)
}

/// The slot of (dev, ip), or a free one, or the oldest answer to reuse.
fn slot_for(table: &mut [Option<Neigh>], dev: NetDev, ip: u32) -> (usize, bool) {
    if let Some(i) = table.iter().position(|n| n.as_ref().is_some_and(|n| n.dev == dev && n.ip == ip)) {
        return (i, true);
    }
    if let Some(i) = table.iter().position(Option::is_none) {
        return (i, false);
    }
    let now = clock::uptime_ms();
    let age = |n: &Option<Neigh>| match n.as_ref().map(|n| &n.state) {
        Some(State::Reachable { confirmed }) => now.wrapping_sub(*confirmed),
        _ => 0,
    };
    let oldest = (0..table.len()).max_by_key(|&i| age(&table[i])).unwrap_or(0);
    (oldest, false)
}

/// The Ethernet multicast address of an IPv4 group (RFC 1112).
fn multicast_mac(ip: u32) -> [u8; ETH_ALEN] {
    let b = ip.to_ne_bytes();
    [0x01, 0x00, 0x5e, b[1] & 0x7f, b[2], b[3]]
}

/// Linux neigh_resolve_output(): send `pkt` (an IPv4 packet for `dst`) to
/// the link-layer address of `hop`, or hold it until ARP answers.
pub fn output(dev: NetDev, hop: u32, dst: u32, pkt: PacketBuf) -> Result {
    let direct = if dev.is_loopback() || (hop != 0 && crate::devinet::is_local(hop)) {
        Some(dev.mac())
    } else if crate::devinet::is_broadcast(dst) {
        Some(BROADCAST_MAC)
    } else if dst.to_ne_bytes()[0] & 0xf0 == 0xe0 {
        Some(multicast_mac(dst))
    } else {
        None
    };
    if let Some(mac) = direct {
        return net_core::send(dev, ETHERTYPE_IP, &mac, pkt.as_slice());
    }
    let now = clock::uptime_ms();
    let mut request = false;
    let mac = {
        let mut guard = TABLE.lock();
        let Some(table) = table(&mut guard) else {
            return Err(ENOMEM);
        };
        let (i, found) = slot_for(table, dev, hop);
        let fresh = found
            && matches!(table[i].as_ref().map(|n| &n.state),
                        Some(State::Reachable { confirmed }) if now.wrapping_sub(*confirmed) < REACHABLE_MS);
        if fresh {
            table[i].as_ref().map(|n| n.mac)
        } else {
            let n = match &mut table[i] {
                Some(n) if found && matches!(n.state, State::Incomplete { .. }) => n,
                slot => {
                    request = true;
                    slot.insert(Neigh::new(dev, hop, State::Incomplete { probes: 1, sent: now }))
                }
            };
            n.hold(pkt);
            return {
                drop(guard);
                if request {
                    send_arp(dev, OP_REQUEST, &BROADCAST_MAC, &[0; ETH_ALEN], hop, crate::devinet::select(dev, hop))
                } else {
                    Ok(())
                }
            };
        }
    };
    match mac {
        Some(mac) => net_core::send(dev, ETHERTYPE_IP, &mac, pkt.as_slice()),
        None => Ok(()),
    }
}

/// An ARP packet from this host, `spa` (an address of ours) the sender.
fn send_arp(dev: NetDev, op: u16, to: &[u8; ETH_ALEN], tha: &[u8; ETH_ALEN], tpa: u32, spa: u32) -> Result {
    let mut b = [0u8; ARP_LEN];
    b[0..2].copy_from_slice(&ARPHRD_ETHER.to_be_bytes());
    b[2..4].copy_from_slice(&ETHERTYPE_IP.to_be_bytes());
    b[4] = ETH_ALEN as u8;
    b[5] = 4;
    b[6..8].copy_from_slice(&op.to_be_bytes());
    b[8..14].copy_from_slice(&dev.mac());
    b[14..18].copy_from_slice(&spa.to_ne_bytes());
    b[18..24].copy_from_slice(tha);
    b[24..28].copy_from_slice(&tpa.to_ne_bytes());
    net_core::send(dev, ETHERTYPE_ARP, to, &b)
}

/// Linux arp_process(): learn the sender, answer a request for us, and
/// send what waited for that sender.
pub fn rcv(dev: NetDev, pkt: &[u8]) {
    if pkt.len() < ARP_LEN
        || u16::from_be_bytes([pkt[0], pkt[1]]) != ARPHRD_ETHER
        || u16::from_be_bytes([pkt[2], pkt[3]]) != ETHERTYPE_IP
        || pkt[4] as usize != ETH_ALEN
        || pkt[5] != 4
    {
        return;
    }
    let op = u16::from_be_bytes([pkt[6], pkt[7]]);
    let mut sha = [0u8; ETH_ALEN];
    sha.copy_from_slice(&pkt[8..14]);
    let spa = u32::from_ne_bytes([pkt[14], pkt[15], pkt[16], pkt[17]]);
    let tpa = u32::from_ne_bytes([pkt[24], pkt[25], pkt[26], pkt[27]]);
    // Linux arp_process() with arp_ignore 0: any address of this host.
    let for_us = tpa != 0 && u32::from_be(tpa) >> 24 != 127 && crate::devinet::is_local(tpa);

    let mut waiting: [Option<PacketBuf>; QUEUE_MAX] = [const { None }; QUEUE_MAX];
    let mut guard = TABLE.lock();
    if let Some(table) = table(&mut guard).filter(|_| spa != 0) {
        let (i, found) = slot_for(table, dev, spa);
        // Linux learns a sender it asked about, or one that asks for us.
        if found || for_us || op == OP_REPLY {
            let state = State::Reachable { confirmed: clock::uptime_ms() };
            if !found {
                table[i] = Some(Neigh::new(dev, spa, state));
            } else if let Some(n) = table[i].as_mut() {
                n.state = state;
                core::mem::swap(&mut waiting, &mut n.queue);
            }
            if let Some(n) = table[i].as_mut() {
                n.mac = sha;
            }
        }
    }
    drop(guard);
    for pkt in waiting.iter().flatten() {
        let _ = net_core::send(dev, ETHERTYPE_IP, &sha, pkt.as_slice());
    }
    if op == OP_REQUEST && for_us {
        let _ = send_arp(dev, OP_REPLY, &sha, &sha, spa, tpa);
    }
}

/// Retry the requests that got no answer, give up after PROBES (what
/// waited is dropped), and forget answers older than REACHABLE_MS.
pub fn tick() {
    let now = clock::uptime_ms();
    let mut retry: [Option<(NetDev, u32)>; NEIGH_MAX] = [None; NEIGH_MAX];
    {
        let mut guard = TABLE.lock();
        let Some(table) = guard.as_deref_mut() else {
            return;
        };
        for (slot, again) in table.iter_mut().zip(retry.iter_mut()) {
            let Some(n) = slot else {
                continue;
            };
            match &mut n.state {
                State::Incomplete { probes, sent } if now.wrapping_sub(*sent) >= RETRANS_MS => {
                    if *probes >= PROBES {
                        *slot = None;
                    } else {
                        *probes += 1;
                        *sent = now;
                        *again = Some((n.dev, n.ip));
                    }
                }
                State::Reachable { confirmed } if now.wrapping_sub(*confirmed) >= REACHABLE_MS => {
                    *slot = None;
                }
                _ => {}
            }
        }
    }
    for (dev, ip) in retry.iter().flatten() {
        let _ = send_arp(*dev, OP_REQUEST, &BROADCAST_MAC, &[0; ETH_ALEN], *ip, crate::devinet::select(*dev, *ip));
    }
}
