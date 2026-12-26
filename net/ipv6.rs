// SPDX-License-Identifier: GPL-3.0-only
//! IPv6: the packets in and out (Linux net/ipv6/ip6_input.c,
//! ip6_output.c) and the routes (net/ipv6/route.c, the main table).
//!
//! Addresses are [`Ip`], 16 bytes as on the wire. The addresses of the
//! interfaces are net/addrconf.rs, ICMPv6 net/icmpv6.rs, the neighbours
//! net/ndisc.rs and net/arp.rs. Traffic to an address of this host goes
//! by lo. Fragments and extension headers other than hop-by-hop options
//! are not taken yet: such packets are dropped.

use crate::addrconf;
use crate::icmpv6;
use crate::errno::{Result, EEXIST, EINVAL, EMSGSIZE};
use crate::heap::KVec;
use crate::inet::{Ip, HOP_LIMIT_DEFAULT};
use crate::net::{self, NetDev, PacketBuf};
use crate::sync::SpinLock;

pub const HDR_LEN: usize = 40;
/// The largest payload length the header says (no jumbograms).
const MAX_PAYLOAD: usize = 65535;
const NEXTHDR_HOP: u8 = 0;
const NEXTHDR_TCP: u8 = 6;
const NEXTHDR_UDP: u8 = 17;
/// Linux RTPROT_KERNEL: a route an address made.
pub const RTPROT_KERNEL: u8 = 2;
/// Linux IP6_RT_PRIO_ADDRCONF: the metric of the kernel's routes.
pub const METRIC_DEFAULT: u32 = 256;

/// One route of the main table (Linux struct fib6_info).
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct Route6 {
    pub dst: Ip,
    pub prefixlen: u8,
    pub oif: i32,
    /// :: for a destination on the link.
    pub gateway: Ip,
    pub metric: u32,
    pub protocol: u8,
    /// Uptime (ms) when it goes; None: never.
    pub expires: Option<u32>,
}

impl Default for Route6 {
    fn default() -> Self {
        Self {
            dst: Ip::ANY,
            prefixlen: 0,
            oif: 0,
            gateway: Ip::ANY,
            metric: METRIC_DEFAULT,
            protocol: RTPROT_KERNEL,
            expires: None,
        }
    }
}

/// Linux RTF_* route flags.
const RTF_UP: u32 = 0x1;
const RTF_GATEWAY: u32 = 0x2;
const RTF_DEFAULT: u32 = 0x10000;
const RTF_ADDRCONF: u32 = 0x40000;
const RTF_PREFIX_RT: u32 = 0x80000;
const RTF_EXPIRES: u32 = 0x400000;

impl Route6 {
    /// Its Linux fib6_flags: what rt6_add_dflt_router() gives a default
    /// route from an RA, what addrconf_prefix_rcv() gives an on-link
    /// prefix, RTF_UP alone for an address's.
    pub fn rtf_flags(&self) -> u32 {
        let mut f = RTF_UP;
        if self.gateway != Ip::ANY {
            f |= RTF_GATEWAY;
        }
        if self.expires.is_some() {
            f |= RTF_EXPIRES;
        }
        if self.protocol == crate::addrconf::RTPROT_RA {
            f |= RTF_ADDRCONF | if self.prefixlen == 0 { RTF_DEFAULT } else { RTF_PREFIX_RT };
        }
        f
    }

    fn same(&self, dst: &Ip, prefixlen: u8, oif: i32) -> bool {
        self.dst == *dst && self.prefixlen == prefixlen && self.oif == oif
    }
}

/// Taken with no other IPv6 lock held: level 2c, as the FIB's.
static ROUTES: SpinLock<KVec<Route6>> = SpinLock::new_inner(KVec::new());

/// Linux ip6_route_add(): one route per prefix, device and gateway.
pub fn route_add(r: Route6) -> Result {
    if r.prefixlen > 128 {
        return Err(EINVAL);
    }
    {
        let mut t = ROUTES.lock();
        if t.iter().any(|o| o.same(&r.dst, r.prefixlen, r.oif) && o.gateway == r.gateway) {
            return Err(EEXIST);
        }
        t.push(r)?;
    }
    crate::rtnetlink::notify_route6(true, &r);
    Ok(())
}

/// `r`, or its lifetime refreshed when it is there (a Router
/// Advertisement again).
pub fn route_set(r: Route6) {
    {
        let mut t = ROUTES.lock();
        match t.iter_mut().find(|o| o.same(&r.dst, r.prefixlen, r.oif) && o.gateway == r.gateway) {
            Some(o) => {
                o.expires = r.expires;
                return;
            }
            None => {
                if t.push(r).is_err() {
                    return;
                }
            }
        }
    }
    crate::rtnetlink::notify_route6(true, &r);
}

/// The routes to `dst`/`prefixlen` by `oif` (and by `gateway`, if given).
pub fn route_del(dst: &Ip, prefixlen: u8, oif: i32, gateway: Option<&Ip>) {
    routes_remove(|o| o.same(dst, prefixlen, oif) && gateway.is_none_or(|g| o.gateway == *g));
}

/// The routes whose lifetime ended at `now`.
pub fn route_expire(now: u32) {
    routes_remove(|o| o.expires.is_some_and(|e| (now.wrapping_sub(e) as i32) >= 0));
}

/// Each route `gone` says, announced.
fn routes_remove(gone: impl Fn(&Route6) -> bool) {
    loop {
        let r = {
            let mut t = ROUTES.lock();
            let Some(i) = t.iter().position(&gone) else { return };
            t.remove(i)
        };
        if let Some(r) = r {
            crate::rtnetlink::notify_route6(false, &r);
        }
    }
}

/// `f` on a copy of each route, in the order they were added.
pub fn each_route(mut f: impl FnMut(&Route6)) {
    let mut i = 0;
    loop {
        let r = ROUTES.lock().get(i).copied();
        let Some(r) = r else { return };
        f(&r);
        i += 1;
    }
}

/// Linux fib6_lookup(): the longest prefix that holds `dst`, the lowest
/// metric among those, by a device that is up.
fn lookup(dst: &Ip) -> Option<(NetDev, Ip)> {
    let t = ROUTES.lock();
    let mut best: Option<&Route6> = None;
    for r in t.iter() {
        if addrconf::prefix(dst, r.prefixlen) != r.dst {
            continue;
        }
        let better = best.is_none_or(|b| (r.prefixlen, core::cmp::Reverse(r.metric)) > (b.prefixlen, core::cmp::Reverse(b.metric)));
        if better && net::dev_by_index(r.oif).is_some_and(|d| d.is_up()) {
            best = Some(r);
        }
    }
    let r = best?;
    let dev = net::dev_by_index(r.oif)?;
    Some((dev, if r.gateway == Ip::ANY { *dst } else { r.gateway }))
}

/// The IPv6 MTU of `dev`.
pub fn mtu(dev: NetDev) -> usize {
    addrconf::mtu(dev)
}

/// An address of this host (or ::).
pub fn is_local(addr: Ip) -> bool {
    addrconf::is_local(addr)
}

/// The device traffic to `dst` leaves by: lo for this host, else the
/// route's (None: no route).
pub fn route(dst: Ip) -> Option<NetDev> {
    if dst != Ip::ANY && is_local(dst) {
        return net::loopback_dev();
    }
    lookup(&dst).map(|r| r.0)
}

/// The device and next hop of what goes to `dst`.
pub fn output(dst: Ip) -> Option<(NetDev, Ip)> {
    if dst != Ip::ANY && is_local(dst) {
        return net::loopback_dev().map(|d| (d, dst));
    }
    lookup(&dst)
}

/// The source address of what goes to `dst` by `dev`: over loopback, the
/// address it was sent to when that is this host's.
pub fn source(dev: NetDev, dst: Ip) -> Ip {
    if dev.is_loopback() {
        if dst != Ip::ANY && is_local(dst) { dst } else { Ip::LOOPBACK6 }
    } else {
        addrconf::select(dev, dst)
    }
}

/// RFC 8200 8.1: the checksum of an upper-layer message over the IPv6
/// pseudo-header; 0 over one whose checksum is right.
pub fn l4_checksum(proto: u8, seg: &[u8], src: &Ip, dst: &Ip) -> u16 {
    let mut pseudo = [0u8; 40];
    pseudo[..16].copy_from_slice(&src.0);
    pseudo[16..32].copy_from_slice(&dst.0);
    pseudo[32..36].copy_from_slice(&(seg.len() as u32).to_be_bytes());
    pseudo[39] = proto;
    !crate::ipv4::fold(crate::ipv4::sum_words(&pseudo) + crate::ipv4::sum_words(seg))
}

/// Is `dst` for this host, coming in on `dev`? Linux takes any address of
/// any interface (the weak host model), ::1 only by lo, and the groups it
/// joined: all-nodes and the solicited-node ones of its addresses.
fn for_us(dev: NetDev, dst: &Ip) -> bool {
    if *dst == Ip::ANY {
        return false;
    }
    if dev.is_loopback() {
        return is_local(*dst);
    }
    if dst.is_multicast() {
        return crate::ndisc::is_member(dst);
    }
    *dst != Ip::LOOPBACK6 && is_local(*dst)
}

/// Linux ipv6_rcv() + ip6_input(): the header, hop-by-hop options
/// skipped, then the upper layer.
pub fn rcv(dev: NetDev, pkt: &[u8]) {
    if pkt.len() < HDR_LEN || pkt[0] >> 4 != 6 {
        return;
    }
    let len = HDR_LEN + usize::from(u16::from_be_bytes([pkt[4], pkt[5]]));
    if len > pkt.len() {
        dev.count_rx_dropped();
        return;
    }
    let pkt = &pkt[..len];
    let mut src = Ip::ANY;
    let mut dst = Ip::ANY;
    src.0.copy_from_slice(&pkt[8..24]);
    dst.0.copy_from_slice(&pkt[24..40]);
    if !for_us(dev, &dst) {
        return;
    }
    let tclass = (pkt[0] & 0xf) << 4 | pkt[1] >> 4;
    let hops = pkt[7];
    let mut next = pkt[6];
    let mut off = HDR_LEN;
    if next == NEXTHDR_HOP {
        // RFC 8200 4.3: the options are skipped, none acted on.
        let Some(ext) = pkt.get(off..off + 8) else {
            dev.count_rx_dropped();
            return;
        };
        next = ext[0];
        off += (usize::from(ext[1]) + 1) * 8;
        if off > pkt.len() {
            dev.count_rx_dropped();
            return;
        }
    }
    let payload = &pkt[off..];
    match next {
        NEXTHDR_TCP => crate::tcp::rcv(dev, payload, src, dst),
        NEXTHDR_UDP => {
            if !crate::udp::rcv6(dev, payload, src, dst, tclass) {
                icmpv6::send_unreachable(pkt, icmpv6::CODE_PORT_UNREACH);
            }
        }
        icmpv6::NEXTHDR_ICMP => icmpv6::rcv(dev, src, dst, hops, payload),
        _ => dev.count_rx_dropped(),
    }
}

/// Linux ip6_xmit(): the header and the link. `hops` 0 is the default hop
/// limit. No fragments: a packet larger than the device's MTU is EMSGSIZE.
pub fn send(dev: NetDev, src: Ip, dst: Ip, next: u8, payload: &[u8], hops: u8) -> Result {
    if payload.len() > MAX_PAYLOAD || HDR_LEN + payload.len() > mtu(dev) {
        return Err(EMSGSIZE);
    }
    let mut pkt = PacketBuf::zeroed(HDR_LEN + payload.len())?;
    let b = pkt.as_mut_slice();
    b[0] = 0x60;
    b[4..6].copy_from_slice(&(payload.len() as u16).to_be_bytes());
    b[6] = next;
    b[7] = if hops == 0 { HOP_LIMIT_DEFAULT } else { hops };
    b[8..24].copy_from_slice(&src.0);
    b[24..40].copy_from_slice(&dst.0);
    b[HDR_LEN..].copy_from_slice(payload);
    let hop = match lookup(&dst) {
        Some((d, gw)) if d == dev && !dst.is_multicast() => gw,
        _ => dst,
    };
    crate::arp::output6(dev, hop, pkt)
}
