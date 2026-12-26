// SPDX-License-Identifier: GPL-3.0-only
//! IPv6: the packets in and out (Linux net/ipv6/ip6_input.c,
//! ip6_output.c) and the routes (net/ipv6/route.c, the main table).
//!
//! Addresses are [`Ip`], 16 bytes as on the wire. The addresses of the
//! interfaces are net/addrconf.rs. Traffic to an address of this host
//! goes by lo. Fragments and extension headers other than hop-by-hop
//! options are not taken yet: such packets are dropped.

use crate::addrconf;
use crate::errno::{Result, EEXIST, EINVAL, EMSGSIZE, ENETUNREACH};
use crate::heap::KVec;
use crate::inet::{Ip, HOP_LIMIT_DEFAULT};
use crate::net::{self, NetDev, PacketBuf};
use crate::net_core::{self, ETHERTYPE_IPV6};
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
}

impl Default for Route6 {
    fn default() -> Self {
        Self { dst: Ip::ANY, prefixlen: 0, oif: 0, gateway: Ip::ANY, metric: METRIC_DEFAULT, protocol: RTPROT_KERNEL }
    }
}

/// Taken with no other IPv6 lock held: level 2c, as the FIB's.
static ROUTES: SpinLock<KVec<Route6>> = SpinLock::new_inner(KVec::new());

/// Linux ip6_route_add(): one route per prefix, device and gateway.
pub fn route_add(r: Route6) -> Result {
    if r.prefixlen > 128 {
        return Err(EINVAL);
    }
    let mut t = ROUTES.lock();
    if t.iter().any(|o| o.dst == r.dst && o.prefixlen == r.prefixlen && o.oif == r.oif && o.gateway == r.gateway) {
        return Err(EEXIST);
    }
    t.push(r)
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
/// any interface (the weak host model); ::1 only by lo.
fn for_us(dev: NetDev, dst: &Ip) -> bool {
    if *dst == Ip::ANY {
        return false;
    }
    if dev.is_loopback() {
        return is_local(*dst);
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
            let _ = crate::udp::rcv6(dev, payload, src, dst, tclass);
        }
        _ => dev.count_rx_dropped(),
    }
}

/// Linux ip6_xmit(): the header and the link. `hops` 0 is the default hop
/// limit. No fragments: a packet larger than the device's MTU is EMSGSIZE.
pub fn send(dev: NetDev, src: Ip, dst: Ip, next: u8, payload: &[u8], hops: u8) -> Result {
    if payload.len() > MAX_PAYLOAD || HDR_LEN + payload.len() > dev.mtu() {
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
    if dev.is_loopback() {
        return net_core::send(dev, ETHERTYPE_IPV6, &dev.mac(), pkt.as_slice());
    }
    Err(ENETUNREACH)
}
