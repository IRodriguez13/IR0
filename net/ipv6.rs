// SPDX-License-Identifier: GPL-3.0-only
//! IPv6: the packets in and out (Linux net/ipv6/ip6_input.c,
//! ip6_output.c) and the routes (net/ipv6/route.c, the main table).
//!
//! Addresses are [`Ip`], 16 bytes as on the wire. The addresses of the
//! interfaces are net/addrconf.rs, ICMPv6 net/icmpv6.rs, the neighbours
//! net/ndisc.rs and net/arp.rs. Traffic to an address of this host goes
//! by lo. Received fragments are reassembled (net/reassembly.rs); what
//! exceeds the MTU is sent in fragments.

use crate::addrconf;
use crate::icmpv6;
use crate::errno::{Result, EEXIST, EINVAL, EMSGSIZE};
use crate::inet::{Ip, HOP_LIMIT_DEFAULT};
use crate::ipv4::TxOpt;
use crate::net::{Dev, DevRef, Net, PacketBuf, HEADROOM};
use crate::socket::IP_PMTUDISC_PROBE;

pub const HDR_LEN: usize = 40;
/// The fragment header (RFC 8200 4.5).
const FRAG_HDR_LEN: usize = 8;
/// The largest payload length the header says (no jumbograms).
pub const MAX_PAYLOAD: usize = 65535;
pub const NEXTHDR_HOP: u8 = 0;
const NEXTHDR_TCP: u8 = 6;
const NEXTHDR_UDP: u8 = 17;
const NEXTHDR_ROUTING: u8 = 43;
const NEXTHDR_FRAGMENT: u8 = 44;
const NEXTHDR_NONE: u8 = 59;
const NEXTHDR_DEST: u8 = 60;
/// RFC 8200 4.2 padding, RFC 2711 Router Alert.
const OPT_PAD1: u8 = 0;
const OPT_PADN: u8 = 1;
const OPT_ROUTER_ALERT: u8 = 5;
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

/// Linux ip6_route_add(): one route per prefix, device and gateway.
pub fn route_add(net: &Net, r: Route6) -> Result {
    if r.prefixlen > 128 {
        return Err(EINVAL);
    }
    {
        let mut t = net.routes6.lock();
        if t.iter().any(|o| o.same(&r.dst, r.prefixlen, r.oif) && o.gateway == r.gateway) {
            return Err(EEXIST);
        }
        t.push(r)?;
    }
    crate::rtnetlink::notify_route6(net, true, &r);
    Ok(())
}

/// `r`, or its lifetime refreshed when it is there (a Router
/// Advertisement again).
pub fn route_set(net: &Net, r: Route6) {
    {
        let mut t = net.routes6.lock();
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
    crate::rtnetlink::notify_route6(net, true, &r);
}

/// The routes to `dst`/`prefixlen` by `oif` (and by `gateway`, if given).
pub fn route_del(net: &Net, dst: &Ip, prefixlen: u8, oif: i32, gateway: Option<&Ip>) {
    routes_remove(net, |o| o.same(dst, prefixlen, oif) && gateway.is_none_or(|g| o.gateway == *g));
}

/// The routes whose lifetime ended at `now`.
pub fn route_expire(net: &Net, now: u32) {
    routes_remove(net, |o| o.expires.is_some_and(|e| (now.wrapping_sub(e) as i32) >= 0));
}

/// Each route `gone` says, announced.
fn routes_remove(net: &Net, gone: impl Fn(&Route6) -> bool) {
    loop {
        let r = {
            let mut t = net.routes6.lock();
            let Some(i) = t.iter().position(&gone) else { return };
            t.remove(i)
        };
        if let Some(r) = r {
            crate::rtnetlink::notify_route6(net, false, &r);
        }
    }
}

/// `f` on a copy of each route, in the order they were added.
pub fn each_route(net: &Net, mut f: impl FnMut(&Route6)) {
    let mut i = 0;
    loop {
        let r = net.routes6.lock().get(i).copied();
        let Some(r) = r else { return };
        f(&r);
        i += 1;
    }
}

/// Linux fib6_lookup(): the longest prefix that holds `dst`, the lowest
/// metric among those, by a device that is up.
fn lookup<'n>(net: &'n Net, dst: &Ip) -> Option<(DevRef<'n>, Ip)> {
    let t = net.routes6.lock();
    let mut best: Option<&Route6> = None;
    for r in t.iter() {
        if addrconf::prefix(dst, r.prefixlen) != r.dst {
            continue;
        }
        let better = best.is_none_or(|b| (r.prefixlen, core::cmp::Reverse(r.metric)) > (b.prefixlen, core::cmp::Reverse(b.metric)));
        if better && net.dev_by_index(r.oif).is_some_and(|d| d.get().is_up()) {
            best = Some(r);
        }
    }
    let r = best?;
    let dev = net.dev_by_index(r.oif)?;
    Some((dev, if r.gateway == Ip::ANY { *dst } else { r.gateway }))
}

/// The IPv6 MTU of `dev`.
pub fn mtu(dev: Dev<'_>) -> usize {
    addrconf::mtu(dev)
}

/// An address of this host (or ::).
pub fn is_local(net: &Net, addr: Ip) -> bool {
    addrconf::is_local(net, addr)
}

/// The device traffic to `dst` leaves by: lo for this host, else the
/// route's (None: no route).
pub fn route(net: &Net, dst: Ip) -> Option<DevRef<'_>> {
    if dst != Ip::ANY && is_local(net, dst) {
        return net.loopback().map(|d| d.get_ref());
    }
    lookup(net, &dst).map(|r| r.0)
}

/// The device and next hop of what goes to `dst`.
pub fn output(net: &Net, dst: Ip) -> Option<(DevRef<'_>, Ip)> {
    if dst != Ip::ANY && is_local(net, dst) {
        return net.loopback().map(|d| (d.get_ref(), dst));
    }
    lookup(net, &dst)
}

/// The source address of what goes to `dst` by `dev`: over loopback, the
/// address it was sent to when that is this host's.
pub fn source(dev: Dev<'_>, dst: Ip) -> Ip {
    if dev.is_loopback() {
        if dst != Ip::ANY && is_local(dev.net(), dst) { dst } else { Ip::LOOPBACK6 }
    } else {
        addrconf::select(dev, dst)
    }
}

/// RFC 8200 8.1: the checksum of an upper-layer message over the IPv6
/// pseudo-header; 0 over one whose checksum is right.
pub fn l4_checksum(proto: u8, seg: &[u8], src: &Ip, dst: &Ip) -> u16 {
    !crate::ipv4::fold(pseudo_sum(proto, seg.len(), src, dst) + crate::ipv4::sum_words(seg))
}

/// The sum of the pseudo-header of a message of `len` bytes.
pub fn pseudo_sum(proto: u8, len: usize, src: &Ip, dst: &Ip) -> u32 {
    let mut pseudo = [0u8; 40];
    pseudo[..16].copy_from_slice(&src.0);
    pseudo[16..32].copy_from_slice(&dst.0);
    pseudo[32..36].copy_from_slice(&(len as u32).to_be_bytes());
    pseudo[39] = proto;
    crate::ipv4::sum_words(&pseudo)
}

/// Is `dst` for this host, coming in on `dev`? Linux takes any address of
/// any interface (the weak host model), ::1 only by lo, and the groups it
/// joined: all-nodes, the solicited-node ones of its addresses and those
/// of the sockets.
fn for_us(dev: Dev<'_>, dst: &Ip) -> bool {
    if *dst == Ip::ANY {
        return false;
    }
    if dst.is_multicast() {
        return crate::mcast::is_member(dev, dst);
    }
    if dev.is_loopback() {
        return is_local(dev.net(), *dst);
    }
    *dst != Ip::LOOPBACK6 && is_local(dev.net(), *dst)
}

/// Linux ipv6_rcv(): the header, then what follows it.
pub fn rcv(dev: Dev<'_>, pkt: &[u8], packet: &PacketBuf) {
    if pkt.len() < HDR_LEN || pkt[0] >> 4 != 6 {
        return;
    }
    let len = HDR_LEN + usize::from(u16::from_be_bytes([pkt[4], pkt[5]]));
    let tail = packet.tail().map_or(0, |t| t.len());
    if len > pkt.len() + tail || len < HDR_LEN + tail {
        dev.count_rx_dropped();
        return;
    }
    // The part of it that is here.
    let pkt = &pkt[..len - tail];
    let mut dst = Ip::ANY;
    dst.0.copy_from_slice(&pkt[24..40]);
    if !for_us(dev, &dst) {
        return;
    }
    input(dev, pkt, false, packet);
}

/// Linux ip6_parse_tlv(): the options of a hop-by-hop or destination
/// options header (`opts`, at `at` in `pkt`). Padding and `known` ones
/// are skipped; an unknown one acts as the two high bits of its type say
/// (RFC 8200 4.2): skip, discard, or discard with a Parameter Problem
/// (not to a multicast destination for 11). false: discard the packet.
fn parse_tlv(net: &Net, pkt: &[u8], at: usize, opts: &[u8], known: &[u8]) -> bool {
    let mut i = 0;
    while i < opts.len() {
        let kind = opts[i];
        if kind == OPT_PAD1 {
            i += 1;
            continue;
        }
        let Some(&len) = opts.get(i + 1) else { return false };
        let next = i + 2 + usize::from(len);
        if next > opts.len() {
            return false;
        }
        if kind != OPT_PADN && !known.contains(&kind) {
            let multicast = pkt[24] == 0xff;
            match kind >> 6 {
                0 => {}
                1 => return false,
                3 if multicast => return false,
                _ => {
                    icmpv6::send_error(net, pkt, icmpv6::PARAM_PROB, icmpv6::CODE_UNK_OPTION, (at + i) as u32);
                    return false;
                }
            }
        }
        i = next;
    }
    true
}

/// Linux ip6_input_finish(): the extension headers of `pkt`, hop-by-hop
/// options (first only), destination options and routing headers with no
/// segment left skipped, fragments to net/reassembly.rs, then the upper
/// layer, after a copy to the raw sockets of its protocol. `whole`: a
/// reassembled datagram, which holds no fragment header.
fn input(dev: Dev<'_>, pkt: &[u8], whole: bool, packet: &PacketBuf) {
    let mut src = Ip::ANY;
    let mut dst = Ip::ANY;
    src.0.copy_from_slice(&pkt[8..24]);
    dst.0.copy_from_slice(&pkt[24..40]);
    let tclass = (pkt[0] & 0xf) << 4 | pkt[1] >> 4;
    let hops = pkt[7];
    let mut next = pkt[6];
    // The byte that names `next`.
    let mut nh_at = 6;
    let mut off = HDR_LEN;
    loop {
        if !matches!(next, NEXTHDR_HOP | NEXTHDR_ROUTING | NEXTHDR_FRAGMENT | NEXTHDR_DEST) {
            break;
        }
        if next == NEXTHDR_FRAGMENT {
            if whole {
                dev.count_rx_dropped();
            } else if let Some(d) = crate::reassembly::add(dev, pkt, off, nh_at) {
                input(dev, d.as_slice(), true, &d);
            }
            return;
        }
        if next == NEXTHDR_HOP && off != HDR_LEN {
            // RFC 8200 4.1: only right after the IPv6 header.
            icmpv6::send_error(dev.net(), pkt, icmpv6::PARAM_PROB, icmpv6::CODE_UNK_NEXTHDR, nh_at as u32);
            return;
        }
        let Some(ext) = pkt.get(off..off + 8) else {
            dev.count_rx_dropped();
            return;
        };
        let len = (usize::from(ext[1]) + 1) * 8;
        let Some(body) = pkt.get(off + 2..off + len) else {
            dev.count_rx_dropped();
            return;
        };
        let ok = match next {
            NEXTHDR_HOP => parse_tlv(dev.net(), pkt, off + 2, body, &[OPT_ROUTER_ALERT]),
            NEXTHDR_DEST => parse_tlv(dev.net(), pkt, off + 2, body, &[]),
            // Linux ipv6_rthdr_rcv(): no segment left, skipped; else no
            // type is taken (type 0 is deprecated, RFC 5095).
            _ if ext[3] == 0 => true,
            _ => {
                icmpv6::send_error(dev.net(), pkt, icmpv6::PARAM_PROB, icmpv6::CODE_HDR_FIELD, (off + 2) as u32);
                false
            }
        };
        if !ok {
            dev.count_rx_dropped();
            return;
        }
        nh_at = off;
        next = ext[0];
        off += len;
    }
    let payload = &pkt[off..];
    let raw = crate::raw_sock::deliver6(dev, next, payload, packet, (src, dst), (tclass, hops));
    match next {
        NEXTHDR_TCP => crate::tcp::rcv(dev, payload, src, dst, packet),
        NEXTHDR_UDP => {
            if !crate::udp::rcv6(dev, payload, (src, dst), (tclass, hops), packet.partial().is_some()) {
                icmpv6::send_error(dev.net(), pkt, icmpv6::DEST_UNREACH, icmpv6::CODE_PORT_UNREACH, 0);
            }
        }
        icmpv6::NEXTHDR_ICMP => icmpv6::rcv(dev, src, dst, tclass, hops, payload),
        NEXTHDR_NONE => {}
        // Linux ip6_protocol_deliver_rcu(): a raw socket took it.
        _ if raw => {}
        _ => {
            // No such protocol.
            dev.count_rx_dropped();
            icmpv6::send_error(dev.net(), pkt, icmpv6::PARAM_PROB, icmpv6::CODE_UNK_NEXTHDR, nh_at as u32);
        }
    }
}

/// Linux ip6_setup_cork(): the largest packet `opt` sends unfragmented
/// by `dev`: the device's MTU for IPV6_PMTUDISC_PROBE and above, else the
/// path's, IPV6_MTU lowering either.
pub fn tx_mtu(dev: Dev<'_>, opt: &TxOpt) -> usize {
    let mtu = if opt.pmtudisc >= IP_PMTUDISC_PROBE { dev.mtu() } else { mtu(dev) };
    if opt.frag_size != 0 && opt.frag_size < mtu { opt.frag_size } else { mtu }
}

/// Linux ip6_xmit(), __ip6_append_data() and ip6_fragment(): the header
/// and the link, with the traffic class and hop limit (0: the default)
/// of `opt`. What exceeds the MTU goes in fragments (RFC 8200 4.5) of
/// 8-byte multiples, one id for all, unless IPV6_DONTFRAG or
/// IPV6_MTU_DISCOVER forbid it: EMSGSIZE then.
pub fn send(dev: Dev<'_>, src: Ip, dst: Ip, next: u8, payload: &[u8], opt: TxOpt) -> Result {
    if payload.len() > MAX_PAYLOAD {
        return Err(EMSGSIZE);
    }
    let mtu = tx_mtu(dev, &opt);
    let room = (mtu.saturating_sub(HDR_LEN) & !7).saturating_sub(FRAG_HDR_LEN);
    let whole = HDR_LEN + payload.len() <= mtu;
    if !whole && (opt.dontfrag || !opt.may_fragment() || room == 0) {
        return Err(EMSGSIZE);
    }
    let hop = next_hop(dev, dst);
    let hops = if opt.ttl == 0 { HOP_LIMIT_DEFAULT } else { opt.ttl };
    if whole {
        let mut pkt = PacketBuf::with_room(HEADROOM, payload.len())?;
        pkt.as_mut_slice().copy_from_slice(payload);
        return send_whole(dev, src, dst, next, pkt, opt);
    }
    let id = crate::random::get_u32();
    let mut offset = 0;
    while offset < payload.len() {
        let chunk = room.min(payload.len() - offset);
        let more = offset + chunk < payload.len();
        let mut pkt = PacketBuf::zeroed(HDR_LEN + FRAG_HDR_LEN + chunk)?;
        let b = pkt.as_mut_slice();
        put_header(b, src, dst, NEXTHDR_FRAGMENT, opt.tos, hops, FRAG_HDR_LEN + chunk);
        let f = &mut b[HDR_LEN..HDR_LEN + FRAG_HDR_LEN];
        f[0] = next;
        f[2..4].copy_from_slice(&(offset as u16 | u16::from(more)).to_be_bytes());
        f[4..8].copy_from_slice(&id.to_be_bytes());
        b[HDR_LEN + FRAG_HDR_LEN..].copy_from_slice(&payload[offset..offset + chunk]);
        crate::arp::output6(dev, hop, pkt)?;
        offset += chunk;
    }
    Ok(())
}

/// As send(), for a segment that has its buffer and fits in one packet.
pub fn send_whole(dev: Dev<'_>, src: Ip, dst: Ip, next: u8, mut pkt: PacketBuf, opt: TxOpt) -> Result {
    let len = pkt.total();
    if len > MAX_PAYLOAD || HDR_LEN + len > tx_mtu(dev, &opt) {
        return Err(EMSGSIZE);
    }
    let hops = if opt.ttl == 0 { HOP_LIMIT_DEFAULT } else { opt.ttl };
    put_header(pkt.push(HDR_LEN)?, src, dst, next, opt.tos, hops, len);
    crate::arp::output6(dev, next_hop(dev, dst), pkt)
}

/// The IPv6 header of a packet of `len` bytes of payload at `b`.
fn put_header(b: &mut [u8], src: Ip, dst: Ip, next: u8, tclass: u8, hops: u8, len: usize) {
    b[0] = 0x60 | tclass >> 4;
    b[1] = tclass << 4;
    b[2..4].fill(0);
    b[4..6].copy_from_slice(&(len as u16).to_be_bytes());
    b[6] = next;
    b[7] = hops;
    b[8..24].copy_from_slice(&src.0);
    b[24..40].copy_from_slice(&dst.0);
}

/// The neighbour what goes to `dst` by `dev` is sent to: the route's
/// gateway when the route leaves by `dev`, else `dst` itself, on the link.
fn next_hop(dev: Dev<'_>, dst: Ip) -> Ip {
    match lookup(dev.net(), &dst) {
        Some((d, gw)) if d.get() == dev && !dst.is_multicast() => gw,
        _ => dst,
    }
}

/// Linux rawv6_send_hdrinc(): the caller's IPv6 header goes as it is, to
/// the next hop of `dst`. Not fragmented: what exceeds the device's MTU
/// is EMSGSIZE.
pub fn send_hdrincl(dev: Dev<'_>, dst: Ip, pkt: &[u8]) -> Result {
    if pkt.len() > dev.mtu() {
        return Err(EMSGSIZE);
    }
    if pkt.len() < HDR_LEN {
        return Err(EINVAL);
    }
    crate::arp::output6(dev, next_hop(dev, dst), PacketBuf::copy_from(pkt)?)
}

/// `dev` leaves its namespace: the routes by it go.
pub fn dev_gone(dev: Dev<'_>) {
    routes_remove(dev.net(), |r| r.oif == dev.ifindex());
}
