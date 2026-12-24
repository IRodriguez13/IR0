// SPDX-License-Identifier: GPL-3.0-only
//! IPv4: the address of the interfaces, the routes, and the packets in
//! and out (Linux devinet.c, fib, ip_input.c, ip_output.c).
//!
//! Addresses are `u32` as C keeps ip4_addr_t: network byte order in
//! memory, so masks and comparisons work on them as they are. The
//! interface that is not loopback has the configured address; loopback
//! has 127.0.0.1/8. ICMP, UDP and TCP are net/icmp.rs, net/udp.rs and
//! net/tcp.rs; another protocol goes to C through crate::net::deliver_ip().

use crate::errno::{Result, EINVAL, EMSGSIZE, ENOMEM, ESRCH};
use crate::icmp;
use crate::net::{self, deliver_ip, NetDev, PacketBuf};
use crate::sync::SpinLock;

const HDR_LEN: usize = 20;
const MAX_LEN: usize = 65535;
const DEFAULT_TTL: u8 = 64;
const MAX_ROUTES: usize = 16;
/// The More Fragments flag and the offset bits of flags_frag_off.
const IP_MF: u16 = 0x2000;
const IP_OFFSET: u16 = 0x1fff;
const BROADCAST: u32 = u32::MAX;

/// A host-order address as C stores it.
const fn raw(host: u32) -> u32 {
    host.to_be()
}

const fn host(raw: u32) -> u32 {
    u32::from_be(raw)
}

const LOOPBACK_ADDR: u32 = raw(0x7f00_0001);

/// <ir0/net.h> struct ip_config.
#[derive(Clone, Copy, Default)]
pub struct Config {
    pub addr: u32,
    pub netmask: u32,
    pub gateway: u32,
}

#[derive(Clone, Copy)]
pub struct Route {
    pub dest: u32,
    pub mask: u32,
    /// 0: on link.
    pub gateway: u32,
}

struct State {
    conf: Config,
    /// Oldest first.
    routes: [Option<Route>; MAX_ROUTES],
    nroutes: usize,
    next_id: u16,
}

/// Taken by the protocols with their own lock held: level 2c.
static STATE: SpinLock<State> = SpinLock::new_inner(State {
    conf: Config { addr: 0, netmask: 0, gateway: 0 },
    routes: [None; MAX_ROUTES],
    nroutes: 0,
    next_id: 1,
});

pub fn config() -> Config {
    STATE.lock().conf
}

pub fn set_config(conf: Config) {
    STATE.lock().conf = conf;
}

/// The source address of what leaves by `dev`.
pub fn local_addr(dev: NetDev) -> u32 {
    if dev.is_loopback() {
        LOOPBACK_ADDR
    } else {
        config().addr
    }
}

/// An address of this host: 0.0.0.0 (any), 127/8, the configured one
/// (Linux's local table).
pub fn is_local(addr: u32) -> bool {
    let a = config().addr;
    addr == 0 || host(addr) >> 24 == 127 || (a != 0 && addr == a)
}

/// The device traffic to `dst` leaves by: loopback for this host (Linux's
/// local table routes it to lo), else the first card.
pub fn route(dst: u32) -> Option<NetDev> {
    if is_local(dst) {
        net::loopback_dev()
    } else {
        net::output_dev()
    }
}

/// The source address of what goes to `dst` by `dev`: over loopback, the
/// address it was sent to when that is this host's one.
pub fn source(dev: NetDev, dst: u32) -> u32 {
    if dev.is_loopback() && dst != 0 && host(dst) >> 24 != 127 {
        dst
    } else {
        local_addr(dev)
    }
}

/// Is `dst` an address of this host on `dev`, or a broadcast it hears?
fn for_us(dev: NetDev, dst: u32) -> bool {
    if dev.is_loopback() {
        return is_local(dst) && dst != 0;
    }
    let c = config();
    dst == BROADCAST
        || (c.addr != 0 && dst == c.addr)
        || (c.netmask != 0 && c.netmask != BROADCAST && dst == c.addr | !c.netmask)
}

/// RFC 1071: the one's complement of the one's complement sum of the
/// big-endian 16-bit words; 0 over a header with a right checksum.
pub fn checksum(data: &[u8]) -> u16 {
    !fold(sum_words(data))
}

/// RFC 768/9293: the checksum of a UDP or TCP segment over its
/// pseudo-header; `src`/`dst` in network order. 0 over a segment whose
/// checksum is right.
pub fn l4_checksum(proto: u8, seg: &[u8], src: u32, dst: u32) -> u16 {
    let mut pseudo = [0u8; 12];
    pseudo[..4].copy_from_slice(&src.to_ne_bytes());
    pseudo[4..8].copy_from_slice(&dst.to_ne_bytes());
    pseudo[9] = proto;
    pseudo[10..].copy_from_slice(&(seg.len() as u16).to_be_bytes());
    !fold(sum_words(&pseudo) + sum_words(seg))
}

fn sum_words(data: &[u8]) -> u32 {
    let mut sum: u32 = 0;
    let mut words = data.chunks_exact(2);
    for w in &mut words {
        sum += u32::from(u16::from_be_bytes([w[0], w[1]]));
    }
    if let [last] = words.remainder() {
        sum += u32::from(*last) << 8;
    }
    sum
}

fn fold(mut sum: u32) -> u16 {
    while sum >> 16 != 0 {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    sum as u16
}

/// Linux fib_table_insert(): one route per destination, a new gateway
/// replaces the old one.
pub fn route_add(dest: u32, mask: u32, gateway: u32) -> Result {
    let dest = dest & mask;
    let mut st = STATE.lock();
    let n = st.nroutes;
    if let Some(r) = st.routes[..n]
        .iter_mut()
        .flatten()
        .find(|r| r.dest == dest && r.mask == mask)
    {
        r.gateway = gateway;
        return Ok(());
    }
    if n == MAX_ROUTES {
        return Err(ENOMEM);
    }
    st.routes[n] = Some(Route { dest, mask, gateway });
    st.nroutes += 1;
    Ok(())
}

pub fn route_del(dest: u32, mask: u32) -> Result {
    let dest = dest & mask;
    let mut st = STATE.lock();
    let n = st.nroutes;
    let Some(at) = st.routes[..n]
        .iter()
        .position(|r| r.is_some_and(|r| r.dest == dest && r.mask == mask))
    else {
        return Err(ESRCH);
    };
    st.routes.copy_within(at + 1..n, at);
    st.routes[n - 1] = None;
    st.nroutes -= 1;
    Ok(())
}

/// The on-link route of the configured subnet and the default route.
pub fn routes_seed() -> Result {
    let c = config();
    if c.addr == 0 || c.netmask == 0 {
        return Err(EINVAL);
    }
    route_add(c.addr & c.netmask, c.netmask, 0)?;
    if c.gateway != 0 {
        route_add(0, 0, c.gateway)?;
    }
    Ok(())
}

/// `f` on a copy of each route, newest first, without the lock held.
pub fn routes_each(mut f: impl FnMut(&Route)) {
    let (routes, n) = {
        let st = STATE.lock();
        (st.routes, st.nroutes)
    };
    routes[..n].iter().rev().flatten().for_each(|r| f(r));
}

/// The longest matching prefix decides; with no route, a destination off
/// the configured subnet goes by the configured gateway.
pub fn next_hop(dst: u32) -> u32 {
    let st = STATE.lock();
    let best = st.routes[..st.nroutes]
        .iter()
        .flatten()
        .filter(|r| dst & r.mask == r.dest)
        .max_by_key(|r| r.mask.count_ones());
    let c = st.conf;
    match best {
        Some(r) if r.gateway != 0 => r.gateway,
        Some(_) => dst,
        None if c.netmask != 0 && c.gateway != 0 && (dst ^ c.addr) & c.netmask != 0 => {
            c.gateway
        }
        None => dst,
    }
}

fn new_id() -> u16 {
    let mut st = STATE.lock();
    let id = st.next_id;
    st.next_id = id.wrapping_add(1);
    id
}

/// Linux ip_rcv() + ip_local_deliver(). Fragments are not reassembled
/// yet: they are dropped, as before.
pub fn rcv(dev: NetDev, pkt: &[u8]) {
    if pkt.len() < HDR_LEN || pkt[0] >> 4 != 4 {
        return;
    }
    let hdr_len = usize::from(pkt[0] & 0xf) * 4;
    let total = usize::from(u16::from_be_bytes([pkt[2], pkt[3]]));
    if hdr_len < HDR_LEN || total < hdr_len || total > pkt.len() {
        return;
    }
    if checksum(&pkt[..hdr_len]) != 0 {
        return;
    }
    let src = u32::from_ne_bytes([pkt[12], pkt[13], pkt[14], pkt[15]]);
    let dst = u32::from_ne_bytes([pkt[16], pkt[17], pkt[18], pkt[19]]);
    if !for_us(dev, dst) {
        return;
    }
    let frag = u16::from_be_bytes([pkt[6], pkt[7]]);
    if frag & (IP_MF | IP_OFFSET) != 0 {
        dev.count_rx_dropped();
        return;
    }
    let payload = &pkt[hdr_len..total];
    if pkt[9] == icmp::IPPROTO_ICMP {
        icmp::rcv(dev, src, dst, pkt[8], payload);
    } else if pkt[9] == crate::udp::IPPROTO_UDP {
        crate::udp::rcv(dev, &pkt[..total], hdr_len, src, dst);
    } else if pkt[9] == crate::tcp::IPPROTO_TCP {
        crate::tcp::rcv(dev, &pkt[..total], hdr_len, src, dst);
    } else if deliver_ip(dev, pkt[9], payload, src, dst, pkt[8]).is_err() {
        dev.count_rx_dropped();
        if !is_broadcast(dst) {
            icmp::send_unreachable(dev, &pkt[..total], icmp::CODE_PROTO_UNREACH);
        }
    }
}

/// Linux ip_queue_xmit() + ip_fragment(): the header, fragments of the
/// device's MTU, and the neighbour layer to the next hop.
pub fn send(dev: NetDev, dst: u32, proto: u8, payload: &[u8], ttl: u8) -> Result {
    let mtu = dev.mtu();
    if HDR_LEN + payload.len() > MAX_LEN {
        return Err(EMSGSIZE);
    }
    if mtu <= HDR_LEN + 8 {
        return Err(EINVAL);
    }
    let src = source(dev, dst);
    // Traffic to this host goes by loopback, not by a card.
    if dst == src && !dev.is_loopback() {
        return Err(EINVAL);
    }
    let hop = next_hop(dst);
    let id = new_id();
    let ttl = if ttl == 0 { DEFAULT_TTL } else { ttl };
    let room = if HDR_LEN + payload.len() <= mtu {
        payload.len()
    } else {
        (mtu - HDR_LEN) / 8 * 8
    };
    let mut offset = 0;
    loop {
        let chunk = room.min(payload.len() - offset);
        let more = offset + chunk < payload.len();
        let mut pkt = PacketBuf::zeroed(HDR_LEN + chunk)?;
        let b = pkt.as_mut_slice();
        b[0] = 0x45;
        b[2..4].copy_from_slice(&((HDR_LEN + chunk) as u16).to_be_bytes());
        b[4..6].copy_from_slice(&id.to_be_bytes());
        let frag = (offset / 8) as u16 | if more { IP_MF } else { 0 };
        b[6..8].copy_from_slice(&frag.to_be_bytes());
        b[8] = ttl;
        b[9] = proto;
        b[12..16].copy_from_slice(&src.to_ne_bytes());
        b[16..20].copy_from_slice(&dst.to_ne_bytes());
        let sum = checksum(&b[..HDR_LEN]);
        b[10..12].copy_from_slice(&sum.to_be_bytes());
        b[HDR_LEN..].copy_from_slice(&payload[offset..offset + chunk]);
        crate::arp::output(dev, hop, dst, pkt)?;
        offset += chunk;
        if !more {
            return Ok(());
        }
    }
}

/// Is `addr` the subnet broadcast of the configured address?
pub fn is_broadcast(addr: u32) -> bool {
    let c = config();
    addr == BROADCAST || (c.netmask != 0 && c.netmask != BROADCAST && addr == c.addr | !c.netmask)
}
