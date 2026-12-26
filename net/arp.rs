// SPDX-License-Identifier: GPL-3.0-only
//! ARP, and the neighbour table it shares with IPv6 Neighbor Discovery
//! (Linux net/ipv4/arp.c, net/core/neighbour.c). An entry is keyed by an
//! [`Ip`]: IPv4 next hops are v4-mapped, and solicited by ARP; IPv6 ones by
//! net/ndisc.rs.
//!
//! A packet for a next hop without a link-layer address waits on its
//! neighbour entry while a request goes out; the reply sends what waits.
//! Nothing spins: the net_rx thread retries the requests and expires the
//! entries in tick().

use crate::clock;
use crate::errno::Result;
use crate::heap::KVec;
use crate::inet::Ip;
use crate::net::{Dev, DevHold, Draining, PacketBuf, ETH_ALEN};
use crate::net_core::{self, ETHERTYPE_ARP, ETHERTYPE_IP, ETHERTYPE_IPV6};
use crate::sync::SpinLock;

const ARP_LEN: usize = 28;
const ARPHRD_ETHER: u16 = 1;
const OP_REQUEST: u16 = 1;
const OP_REPLY: u16 = 2;
/// Linux gc_thresh3: past it the oldest entry gives way.
const NEIGH_MAX: usize = 1024;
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
    dev: DevHold,
    ip: Ip,
    mac: [u8; ETH_ALEN],
    state: State,
    queue: [Option<PacketBuf>; QUEUE_MAX],
}

impl Neigh {
    fn new(dev: Dev<'_>, ip: Ip, state: State) -> Self {
        Self { dev: dev.hold(), ip, mac: [0; ETH_ALEN], state, queue: [const { None }; QUEUE_MAX] }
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
/// sent after it is released. Of every namespace: a device is in one.
static TABLE: SpinLock<KVec<Neigh>> = SpinLock::new_inner(KVec::new());

/// The entry of (dev, ip).
fn find(table: &KVec<Neigh>, dev: Dev<'_>, ip: Ip) -> Option<usize> {
    table.iter().position(|n| n.dev.is(dev) && n.ip == ip)
}

/// `n` as the entry `at`, or a new one when there is none.
fn put(table: &mut KVec<Neigh>, at: Option<usize>, n: Neigh) -> Result<usize> {
    if let Some(i) = at {
        table[i] = n;
        return Ok(i);
    }
    if table.len() >= NEIGH_MAX {
        let now = clock::uptime_ms();
        let age = |n: &Neigh| match n.state {
            State::Reachable { confirmed } => now.wrapping_sub(confirmed),
            State::Incomplete { .. } => 0,
        };
        let oldest = (0..table.len()).max_by_key(|&i| age(&table[i])).unwrap_or(0);
        table.remove(oldest);
    }
    table.push(n)?;
    Ok(table.len() - 1)
}

/// `dev` leaves its namespace: its neighbours go (Linux neigh_ifdown()).
pub fn dev_gone(dev: Dev<'_>) {
    let mut t = TABLE.lock();
    while let Some(i) = t.iter().position(|n| n.dev.is(dev)) {
        t.remove(i);
    }
}

/// The Ethernet multicast address of an IPv4 group (RFC 1112).
fn multicast_mac(ip: u32) -> [u8; ETH_ALEN] {
    let b = ip.to_ne_bytes();
    [0x01, 0x00, 0x5e, b[1] & 0x7f, b[2], b[3]]
}

/// The EtherType of what goes to a neighbour.
fn ethertype(ip: &Ip) -> u16 {
    if ip.is_v4mapped() { ETHERTYPE_IP } else { ETHERTYPE_IPV6 }
}

/// Ask for the link-layer address of `ip`: ARP, or a Neighbor Solicitation.
fn solicit(dev: Dev<'_>, ip: Ip) -> Result {
    if ip.is_v4mapped() {
        let tpa = ip.v4_addr();
        send_arp(dev, OP_REQUEST, &BROADCAST_MAC, &[0; ETH_ALEN], tpa, crate::devinet::select(dev, tpa))
    } else {
        crate::ndisc::solicit(dev, ip)
    }
}

/// Linux neigh_resolve_output(): send `pkt` (an IPv4 packet for `dst`) to
/// the link-layer address of `hop`, or hold it until ARP answers.
pub fn output(dev: Dev<'_>, hop: u32, dst: u32, pkt: PacketBuf) -> Result {
    let direct = if dev.is_loopback() || (hop != 0 && crate::devinet::is_local(dev.net(), hop)) {
        Some(dev.mac())
    } else if crate::devinet::is_broadcast(dev.net(), dst) {
        Some(BROADCAST_MAC)
    } else if dst.to_ne_bytes()[0] & 0xf0 == 0xe0 {
        Some(multicast_mac(dst))
    } else {
        None
    };
    if let Some(mac) = direct {
        return net_core::send(dev, ETHERTYPE_IP, &mac, pkt.as_slice());
    }
    resolve(dev, Ip::v4_mapped(hop), pkt)
}

/// Linux ndisc's neigh output: send `pkt` (an IPv6 packet) to the
/// link-layer address of `hop`: a multicast one's (RFC 2464 7), or the
/// one Neighbor Discovery learns.
pub fn output6(dev: Dev<'_>, hop: Ip, pkt: PacketBuf) -> Result {
    if dev.is_loopback() {
        return net_core::send(dev, ETHERTYPE_IPV6, &dev.mac(), pkt.as_slice());
    }
    if hop.is_multicast() {
        let m = &hop.0;
        let mac = [0x33, 0x33, m[12], m[13], m[14], m[15]];
        return net_core::send(dev, ETHERTYPE_IPV6, &mac, pkt.as_slice());
    }
    resolve(dev, hop, pkt)
}

/// The neighbour entry of `hop`: send by its address, or hold `pkt` and
/// solicit it.
fn resolve(dev: Dev<'_>, hop: Ip, pkt: PacketBuf) -> Result {
    let now = clock::uptime_ms();
    let mut request = false;
    let mut table = TABLE.lock();
    let at = find(&table, dev, hop);
    let fresh = at.and_then(|i| match table[i].state {
        State::Reachable { confirmed } if now.wrapping_sub(confirmed) < REACHABLE_MS => Some(table[i].mac),
        _ => None,
    });
    if let Some(mac) = fresh {
        drop(table);
        return net_core::send(dev, ethertype(&hop), &mac, pkt.as_slice());
    }
    let i = match at {
        Some(i) if matches!(table[i].state, State::Incomplete { .. }) => i,
        _ => {
            request = true;
            put(&mut table, at, Neigh::new(dev, hop, State::Incomplete { probes: 1, sent: now }))?
        }
    };
    table[i].hold(pkt);
    drop(table);
    if request { solicit(dev, hop) } else { Ok(()) }
}

/// An ARP packet from this host, `spa` (an address of ours) the sender.
fn send_arp(dev: Dev<'_>, op: u16, to: &[u8; ETH_ALEN], tha: &[u8; ETH_ALEN], tpa: u32, spa: u32) -> Result {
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
pub fn rcv(dev: Dev<'_>, pkt: &[u8]) {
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
    let for_us = tpa != 0 && u32::from_be(tpa) >> 24 != 127 && crate::devinet::is_local(dev.net(), tpa);

    // Linux learns a sender it asked about, or one that asks for us.
    if spa != 0 {
        learn(dev, Ip::v4_mapped(spa), &sha, for_us || op == OP_REPLY);
    }
    if op == OP_REQUEST && for_us {
        let _ = send_arp(dev, OP_REPLY, &sha, &sha, spa, tpa);
    }
}

/// Linux neigh_update(): `ip` on `dev` is at `mac`, confirmed now; an
/// entry is made only when `create`. What waited for it is sent.
pub fn learn(dev: Dev<'_>, ip: Ip, mac: &[u8; ETH_ALEN], create: bool) {
    let mut waiting: [Option<PacketBuf>; QUEUE_MAX] = [const { None }; QUEUE_MAX];
    {
        let mut table = TABLE.lock();
        let mut at = find(&table, dev, ip);
        let state = State::Reachable { confirmed: clock::uptime_ms() };
        if let Some(i) = at {
            table[i].state = state;
            core::mem::swap(&mut waiting, &mut table[i].queue);
        } else if create {
            at = put(&mut table, None, Neigh::new(dev, ip, state)).ok();
        }
        if let Some(i) = at {
            table[i].mac = *mac;
        }
    }
    for pkt in waiting.iter().flatten() {
        let _ = net_core::send(dev, ethertype(&ip), mac, pkt.as_slice());
    }
}

/// Retry the requests that got no answer, give up after PROBES (what
/// waited is dropped), and forget answers older than REACHABLE_MS.
pub fn tick(turn: &Draining, now: u32) {
    let mut retry: KVec<(DevHold, Ip)> = KVec::new();
    {
        let mut table = TABLE.lock();
        let mut i = 0;
        while i < table.len() {
            let n = &mut table[i];
            let dead = match &mut n.state {
                State::Incomplete { probes, sent } if now.wrapping_sub(*sent) >= RETRANS_MS => {
                    *sent = now;
                    *probes += 1;
                    *probes > PROBES
                }
                State::Reachable { confirmed } => now.wrapping_sub(*confirmed) >= REACHABLE_MS,
                _ => {
                    i += 1;
                    continue;
                }
            };
            if dead {
                table.remove(i);
                continue;
            }
            if let (State::Incomplete { .. }, Some(dev)) = (&n.state, turn.dev(&n.dev)) {
                let _ = retry.push((dev.hold(), n.ip));
            }
            i += 1;
        }
    }
    for (dev, ip) in retry.iter() {
        if let Some(dev) = turn.dev(dev) {
            let _ = solicit(dev, *ip);
        }
    }
}
