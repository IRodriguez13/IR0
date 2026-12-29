// SPDX-License-Identifier: GPL-3.0-only
//! What the inet socket protocols share (Linux net/ipv4/af_inet.c,
//! net/ipv6/af_inet6.c): which protocol socket(2) makes, the address both
//! families key their sockets by, address checks, ephemeral ports, the
//! queue of received datagrams, and the ip(7) and ipv6(7) options.

use crate::errno::{Errno, Result, EACCES, EADDRNOTAVAIL, EINVAL, ENETUNREACH, ENODEV, ENOPROTOOPT, EPERM, EPROTONOSUPPORT, ESOCKTNOSUPPORT};
use crate::heap::KVec;
use crate::net::{Dev, DevRef, Net, PacketBuf};
use crate::ipv4::TxOpt;
use crate::socket::{
    self, Addr, Inet6Addr, InetAddr, SockName, AF_INET, IPPROTO_ICMP, IPPROTO_IP, IPPROTO_IPV6, IPPROTO_TCP, IPPROTO_UDP, IPV6_DONTFRAG, IPV6_HOPLIMIT, IPV6_MTU, IPV6_MTU_DISCOVER,
    IPV6_PKTINFO, IPV6_RECVERR, IPV6_RECVHOPLIMIT, IPV6_RECVPKTINFO, IPV6_RECVTCLASS, IPV6_TCLASS, IPV6_UNICAST_HOPS, IPV6_V6ONLY, IP_MTU_DISCOVER, IP_PKTINFO, IP_PMTUDISC_OMIT,
    IP_PMTUDISC_WANT, IP_RECVERR, IP_RECVTOS, IP_RECVTTL, IP_TOS, IP_TTL, SOCK_DGRAM, SOCK_RAW, SOCK_STREAM,
};

/// Linux ip_local_port_range.
pub const EPHEMERAL_FIRST: u16 = 32768;
pub const EPHEMERAL_LAST: u16 = 60999;
/// Below it a bind needs CAP_NET_BIND_SERVICE (Linux PROT_SOCK).
const PROT_SOCK: u16 = 1024;
/// 127.0.0.1, network order.
const LOOPBACK: u32 = 0x7f00_0001u32.to_be();

/// An IP address as the inet sockets key it (Linux keeps sk_v6_daddr the
/// same way): IPv6, an IPv4 address as ::ffff:a.b.c.d, and the IPv4 any
/// address 0.0.0.0 as the IPv6 one, ::.
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Ip(pub [u8; 16]);

impl Ip {
    pub const ANY: Self = Self([0; 16]);
    pub const LOOPBACK6: Self = Self([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1]);

    /// An IPv4 address, network order, as a socket keeps it: 0.0.0.0 is ::.
    pub const fn v4(addr: u32) -> Self {
        if addr == 0 { Self::ANY } else { Self::v4_mapped(addr) }
    }

    /// ::ffff:a.b.c.d of an IPv4 address, network order, 0.0.0.0 too.
    pub const fn v4_mapped(addr: u32) -> Self {
        let a = addr.to_ne_bytes();
        Self([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, a[0], a[1], a[2], a[3]])
    }

    /// ::ffff:a.b.c.d (Linux ipv6_addr_v4mapped()).
    pub fn is_v4mapped(&self) -> bool {
        self.0[..10] == [0; 10] && self.0[10..12] == [0xff, 0xff]
    }

    /// The IPv4 address of a mapped one, network order; 0 for ::.
    pub fn v4_addr(&self) -> u32 {
        if self.is_v4mapped() {
            u32::from_ne_bytes([self.0[12], self.0[13], self.0[14], self.0[15]])
        } else {
            0
        }
    }

    /// :: or ::ffff:0.0.0.0: any address of this host.
    pub fn is_any(&self) -> bool {
        *self == Self::ANY || (self.is_v4mapped() && self.v4_addr() == 0)
    }

    /// ff00::/8, or 224.0.0.0/4 of IPv4.
    pub fn is_multicast(&self) -> bool {
        self.0[0] == 0xff || (self.is_v4mapped() && self.0[12] & 0xf0 == 0xe0)
    }

    /// Does it say nothing without its interface: fe80::/10 and ff02::/16
    /// (Linux __ipv6_addr_needs_scope_id())?
    fn needs_scope(&self) -> bool {
        self.is_link_local() || (self.0[0] == 0xff && matches!(self.0[1] & 0xf, 1 | 2))
    }

    /// fe80::/10.
    pub fn is_link_local(&self) -> bool {
        self.0[0] == 0xfe && self.0[1] & 0xc0 == 0x80
    }
}

/// An address and a port (host order).
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Endpoint {
    pub ip: Ip,
    pub port: u16,
}

/// The address family of an inet socket: its sockaddr, and whether it is
/// AF_INET6. The protocols keep [`Endpoint`]s; a family converts.
pub trait Family: Send + Sync + 'static {
    type Name: SockName;
    const V6: bool;

    /// The address a call gave, in the family's sockaddr.
    fn parse(a: &Addr<'_>) -> Result<Endpoint>;

    /// What getsockname(2) reports of `e`.
    fn name(e: Endpoint) -> Self::Name;

    /// What recvfrom(2) reports of `e`, heard on interface `ifindex`.
    fn name_on(e: Endpoint, ifindex: i32) -> Self::Name {
        let _ = ifindex;
        Self::name(e)
    }

    /// The interface the address of a call names (sin6_scope_id), 0: none.
    fn scope(a: &Addr<'_>) -> i32 {
        let _ = a;
        0
    }

    /// The peer a datagram call names. An AF_INET6 socket takes a
    /// sockaddr_in too, as ::ffff:a.b.c.d (Linux udpv6_sendmsg() and
    /// __ip6_datagram_connect() pass it to the IPv4 code), unless
    /// IPV6_V6ONLY, which is `v6only_err`.
    fn parse_peer(a: &Addr<'_>, v6only: bool, v6only_err: Errno) -> Result<Endpoint> {
        let _ = (v6only, v6only_err);
        Self::parse(a)
    }
}

/// AF_INET: sockaddr_in.
pub struct V4;
/// AF_INET6: sockaddr_in6; IPv4 peers show as ::ffff:a.b.c.d.
pub struct V6;

impl Family for V4 {
    type Name = InetAddr;
    const V6: bool = false;

    fn parse(a: &Addr<'_>) -> Result<Endpoint> {
        let a = a.inet()?;
        Ok(Endpoint { ip: Ip::v4(a.addr), port: a.port })
    }

    fn name(e: Endpoint) -> InetAddr {
        InetAddr { addr: e.ip.v4_addr(), port: e.port }
    }
}

impl Family for V6 {
    type Name = Inet6Addr;
    const V6: bool = true;

    fn parse(a: &Addr<'_>) -> Result<Endpoint> {
        let a = a.inet6()?;
        Ok(Endpoint { ip: Ip(a.addr), port: a.port })
    }

    fn name(e: Endpoint) -> Inet6Addr {
        Inet6Addr { addr: e.ip.0, port: e.port, ..Inet6Addr::default() }
    }

    fn name_on(e: Endpoint, ifindex: i32) -> Inet6Addr {
        let scope_id = if e.ip.needs_scope() { ifindex as u32 } else { 0 };
        Inet6Addr { scope_id, ..Self::name(e) }
    }

    fn scope(a: &Addr<'_>) -> i32 {
        a.inet6().ok().filter(|a| Ip(a.addr).needs_scope()).map_or(0, |a| a.scope_id as i32)
    }

    fn parse_peer(a: &Addr<'_>, v6only: bool, v6only_err: Errno) -> Result<Endpoint> {
        if a.family() != Some(AF_INET) {
            return Self::parse(a);
        }
        if v6only {
            return Err(v6only_err);
        }
        let a = a.inet()?;
        Ok(Endpoint { ip: Ip::v4_mapped(a.addr), port: a.port })
    }
}

/// Which traffic a socket bound to `local` takes: (IPv4, IPv6). An
/// AF_INET6 one on :: takes both unless IPV6_V6ONLY (Linux
/// ipv6_only_sock()); on a v4-mapped address, IPv4 only.
pub fn covers(v6: bool, v6only: bool, local: Ip) -> (bool, bool) {
    match () {
        _ if !v6 || local.is_v4mapped() => (true, false),
        _ if local == Ip::ANY => (!v6only, true),
        _ => (false, true),
    }
}

/// Do two sockets' bindings take some traffic in common?
pub fn overlap(a: (bool, bool), b: (bool, bool)) -> bool {
    (a.0 && b.0) || (a.1 && b.1)
}

/// The protocols socket(AF_INET, ...) makes (Linux inetsw_array).
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    Tcp,
    Udp,
    Ping,
    Raw,
}

struct ProtoSw {
    kind: Kind,
    sock_type: i32,
    /// IPPROTO_IP: any protocol, which must be named (raw).
    protocol: i32,
    /// Needs CAP_NET_RAW.
    raw: bool,
}

const INETSW: [ProtoSw; 4] = [
    ProtoSw { kind: Kind::Tcp, sock_type: SOCK_STREAM, protocol: IPPROTO_TCP, raw: false },
    ProtoSw { kind: Kind::Udp, sock_type: SOCK_DGRAM, protocol: IPPROTO_UDP, raw: false },
    ProtoSw { kind: Kind::Ping, sock_type: SOCK_DGRAM, protocol: IPPROTO_ICMP, raw: false },
    ProtoSw { kind: Kind::Raw, sock_type: SOCK_RAW, protocol: IPPROTO_IP, raw: true },
];

/// Linux inetsw6: the same, with ICMPv6 ping sockets.
const INET6SW: [ProtoSw; 4] = [
    ProtoSw { kind: Kind::Tcp, sock_type: SOCK_STREAM, protocol: IPPROTO_TCP, raw: false },
    ProtoSw { kind: Kind::Udp, sock_type: SOCK_DGRAM, protocol: IPPROTO_UDP, raw: false },
    ProtoSw { kind: Kind::Ping, sock_type: SOCK_DGRAM, protocol: crate::icmpv6::NEXTHDR_ICMP as i32, raw: false },
    ProtoSw { kind: Kind::Raw, sock_type: SOCK_RAW, protocol: IPPROTO_IP, raw: true },
];

/// Linux IPPROTO_MAX.
const IPPROTO_MAX: i32 = 263;

/// Linux inet_create(), inet6_create() (`v6`): the protocol of (type,
/// protocol), and its number. Protocol 0 picks the type's own; a raw
/// socket takes any protocol that fits its header's byte, and none by
/// default.
pub fn lookup(net: &Net, v6: bool, sock_type: i32, protocol: i32) -> Result<(Kind, i32)> {
    if !(0..IPPROTO_MAX).contains(&protocol) {
        return Err(EINVAL);
    }
    let mut err = ESOCKTNOSUPPORT;
    let table = if v6 { &INET6SW } else { &INETSW };
    for p in table.iter().filter(|p| p.sock_type == sock_type) {
        err = EPROTONOSUPPORT;
        let hit = if protocol == p.protocol {
            protocol != IPPROTO_IP
        } else {
            protocol == IPPROTO_IP || p.protocol == IPPROTO_IP
        };
        if !hit || (p.raw && protocol > 255) {
            continue;
        }
        if p.raw && !net.may_raw() {
            return Err(EPERM);
        }
        return Ok((p.kind, if protocol == IPPROTO_IP { p.protocol } else { protocol }));
    }
    Err(err)
}

/// Linux inet_bind(), inet6_bind(): a local address, of the socket's
/// family (an AF_INET6 one takes ::ffff:a.b.c.d unless IPV6_V6ONLY), and
/// a privileged port only with CAP_NET_BIND_SERVICE.
pub fn bind_check(net: &Net, e: Endpoint, v6: bool, v6only: bool) -> Result<Endpoint> {
    let local = if !v6 || e.ip.is_v4mapped() {
        if v6only {
            return Err(EINVAL);
        }
        crate::ipv4::is_local(net, e.ip.v4_addr())
    } else {
        crate::ipv6::is_local(net, e.ip)
    };
    if !local {
        return Err(EADDRNOTAVAIL);
    }
    bind_port_check(net, e)
}

/// A privileged port only with CAP_NET_BIND_SERVICE.
pub fn bind_port_check(net: &Net, e: Endpoint) -> Result<Endpoint> {
    if e.port != 0 && e.port < PROT_SOCK && !net.may_bind_service() {
        return Err(EACCES);
    }
    Ok(e)
}

/// A free ephemeral port by `taken`, from a random start (Linux
/// __inet_hash_connect() walks the range from a random offset).
pub fn pick_port(taken: impl Fn(u16) -> bool) -> Option<u16> {
    let span = u32::from(EPHEMERAL_LAST - EPHEMERAL_FIRST) + 1;
    let start = crate::random::get_u32() % span;
    (0..span)
        .map(|i| EPHEMERAL_FIRST + ((start + i) % span) as u16)
        .find(|&p| !taken(p))
}

/// Linux ip_route_connect(), ip6_datagram_connect(): no destination
/// means this host, 127.0.0.1 or ::1. A v4-mapped one is ENETUNREACH on an
/// IPV6_V6ONLY socket.
pub fn route_dst(dst: Ip, v6: bool, v6only: bool) -> Result<Ip> {
    if v6 && v6only && dst.is_v4mapped() {
        return Err(ENETUNREACH);
    }
    Ok(match () {
        _ if v6 && dst == Ip::ANY => Ip::LOOPBACK6,
        _ if dst.is_any() => Ip::v4(LOOPBACK),
        _ => dst,
    })
}

/// The device traffic to `dst` leaves by (None: no route).
pub fn route(net: &Net, dst: Ip) -> Option<DevRef<'_>> {
    if dst.is_v4mapped() {
        crate::ipv4::route(net, dst.v4_addr())
    } else {
        crate::ipv6::route(net, dst)
    }
}

/// The source address of what goes to `dst` by `dev`.
pub fn source(dev: Dev<'_>, dst: Ip) -> Ip {
    if dst.is_v4mapped() {
        Ip::v4(crate::ipv4::source(dev, dst.v4_addr()))
    } else {
        crate::ipv6::source(dev, dst)
    }
}

/// The source address of what goes to `dst`: loopback's for this host,
/// else the route's.
pub fn source_for(net: &Net, dst: Ip) -> Ip {
    route(net, dst).map_or(Ip::ANY, |dev| source(dev.get(), dst))
}

/// The MTU of the path to `dst` (Linux dst_mtu()), None without a route.
pub fn path_mtu(net: &Net, dst: Ip) -> Option<usize> {
    let dev = route(net, dst)?;
    let dev = dev.get();
    Some(if dst.is_v4mapped() { dev.mtu() } else { crate::ipv6::mtu(dev) })
}

/// The checksum of a UDP or TCP segment over the pseudo-header of its
/// family (RFC 768, RFC 8200 8.1); 0 over one whose checksum is right.
pub fn l4_checksum(proto: u8, seg: &[u8], src: Ip, dst: Ip) -> u16 {
    if dst.is_v4mapped() {
        crate::ipv4::l4_checksum(proto, seg, src.v4_addr(), dst.v4_addr())
    } else {
        crate::ipv6::l4_checksum(proto, seg, &src, &dst)
    }
}

/// Send the UDP or TCP segment `seg`, whose checksum goes at `at`: computed
/// when a card sends it, or here when it goes in fragments.
pub fn send_segment(dev: Dev<'_>, src: Ip, dst: Ip, proto: u8, mut seg: PacketBuf, at: usize, opt: TxOpt) -> Result {
    let len = seg.total();
    let v4 = dst.is_v4mapped();
    let (pseudo, room) = if v4 {
        (crate::ipv4::pseudo_sum(proto, len, src.v4_addr(), dst.v4_addr()), dev.mtu().saturating_sub(crate::ipv4::HDR_LEN))
    } else {
        let mtu = crate::ipv6::tx_mtu(dev, &opt);
        (crate::ipv6::pseudo_sum(proto, len, &src, &dst), mtu.saturating_sub(crate::ipv6::HDR_LEN))
    };
    seg.as_mut_slice()[at..at + 2].copy_from_slice(&crate::ipv4::fold(pseudo).to_be_bytes());
    if len > room {
        seg = seg.linear()?;
        crate::ipv4::finish_checksum(seg.as_mut_slice(), at);
        return send(dev, src, dst, proto, seg.as_slice(), opt);
    }
    seg.set_partial(at);
    if v4 {
        crate::ipv4::send_whole(dev, src.v4_addr(), dst.v4_addr(), proto, seg, opt)
    } else {
        crate::ipv6::send_whole(dev, src, dst, proto, seg, opt)
    }
}

/// Send `payload` of protocol `proto` from `src` to `dst` by `dev`.
pub fn send(dev: Dev<'_>, src: Ip, dst: Ip, proto: u8, payload: &[u8], opt: TxOpt) -> Result {
    if dst.is_v4mapped() {
        crate::ipv4::send(dev, src.v4_addr(), dst.v4_addr(), proto, payload, opt)
    } else {
        crate::ipv6::send(dev, src, dst, proto, payload, opt)
    }
}

/// How a datagram arrived (Linux in_pktinfo, in6_pktinfo and the IP
/// header): what the IP_PKTINFO, IP_TOS, IP_TTL messages report, and the
/// IPV6_PKTINFO, IPV6_TCLASS and IPV6_HOPLIMIT ones.
#[derive(Clone, Copy, Default)]
pub struct RxInfo {
    pub ifindex: i32,
    /// The address a reply goes from (Linux fib_compute_spec_dst()); IPv4.
    pub spec_dst: u32,
    /// The destination of the IP header, an IPv4 one as ::ffff:a.b.c.d.
    pub dst: Ip,
    /// The TOS, or the traffic class of IPv6.
    pub tos: u8,
    /// The TTL, or the hop limit of IPv6.
    pub ttl: u8,
}

impl RxInfo {
    /// A packet from `src` to `dst` with `tos` and `ttl` that came in on
    /// `dev`.
    pub fn new(dev: Dev<'_>, src: u32, dst: u32, tos: u8, ttl: u8) -> Self {
        // Linux fib_compute_spec_dst(): the destination when it is ours,
        // else (a broadcast) our address towards the sender.
        let spec_dst = if crate::ipv4::is_local(dev.net(), dst) { dst } else { crate::ipv4::source(dev, src) };
        Self { ifindex: dev.ifindex(), spec_dst, dst: Ip::v4_mapped(dst), tos, ttl }
    }

    /// An IPv6 packet to `dst` with traffic class `tclass` and hop limit
    /// `hops` that came in on `dev`.
    pub fn new6(dev: Dev<'_>, dst: Ip, tclass: u8, hops: u8) -> Self {
        Self { ifindex: dev.ifindex(), spec_dst: 0, dst, tos: tclass, ttl: hops }
    }
}

/// What the control messages of one sendmsg(2) make of it (Linux
/// ipcm_cookie, ipcm6_cookie): its options, and the source address and
/// interface IP_PKTINFO or IPV6_PKTINFO ask for (:: and 0: none).
pub struct TxCtl {
    pub opt: TxOpt,
    pub src: Ip,
    pub ifindex: i32,
}

/// Linux in6.h: the RFC 2292 names of IPV6_PKTINFO and IPV6_HOPLIMIT.
const IPV6_2292PKTINFO: i32 = 2;
const IPV6_2292HOPLIMIT: i32 = 8;

/// The int of a control message that holds exactly one; EINVAL else.
fn cmsg_int(data: &[u8]) -> Result<i32> {
    if data.len() != 4 {
        return Err(EINVAL);
    }
    opt_int(data)
}

impl TxCtl {
    /// Linux ip_cmsg_send(), ip6_datagram_send_ctl() (`v6`): the messages
    /// of the socket's level over its options `opt` and interface `oif`
    /// (0: none). Other levels are not theirs; an unknown type, a bad
    /// value or length is EINVAL.
    pub fn parse(net: &Net, msg: &socket::Msg<'_>, v6: bool, opt: TxOpt, oif: i32) -> Result<Self> {
        let mut ctl = Self { opt, src: Ip::ANY, ifindex: oif };
        for c in msg.cmsgs() {
            match c.level {
                IPPROTO_IP if !v6 => ctl.ip(c.kind, c.data)?,
                IPPROTO_IPV6 if v6 => ctl.ip6(net, c.kind, c.data)?,
                _ => {}
            }
        }
        Ok(ctl)
    }

    /// IP_PKTINFO (struct in_pktinfo: the interface, the source in
    /// ipi_spec_dst), IP_TTL, and IP_TOS as an int or a byte.
    fn ip(&mut self, kind: i32, data: &[u8]) -> Result {
        match kind {
            IP_PKTINFO => {
                if data.len() != 12 {
                    return Err(EINVAL);
                }
                let ifindex = opt_int(data)?;
                if ifindex != 0 {
                    self.ifindex = ifindex;
                }
                self.src = Ip::v4(u32::from_ne_bytes([data[4], data[5], data[6], data[7]]));
            }
            IP_TTL => {
                let v = cmsg_int(data)?;
                self.opt.ttl = u8::try_from(v).ok().filter(|t| *t != 0).ok_or(EINVAL)?;
            }
            IP_TOS => {
                let v = match data {
                    [b] => i32::from(*b),
                    _ => cmsg_int(data)?,
                };
                self.opt.tos = u8::try_from(v).map_err(|_| EINVAL)?;
            }
            _ => return Err(EINVAL),
        }
        Ok(())
    }

    /// IPV6_PKTINFO (struct in6_pktinfo): an interface that is there
    /// (ENODEV) and agrees with the one the socket has, and a source of
    /// this host (a link-local one only with an interface); IPV6_HOPLIMIT
    /// and IPV6_TCLASS from -1 (the socket's) to 255; IPV6_DONTFRAG 0 or 1.
    fn ip6(&mut self, net: &Net, kind: i32, data: &[u8]) -> Result {
        match kind {
            IPV6_PKTINFO | IPV6_2292PKTINFO => {
                if data.len() < 20 {
                    return Err(EINVAL);
                }
                let mut addr = Ip::ANY;
                addr.0.copy_from_slice(&data[..16]);
                let ifindex = opt_int(&data[16..])?;
                if ifindex != 0 {
                    if self.ifindex != 0 && ifindex != self.ifindex {
                        return Err(EINVAL);
                    }
                    self.ifindex = ifindex;
                }
                if self.ifindex != 0 {
                    net.dev_by_index(self.ifindex).ok_or(ENODEV)?;
                } else if addr.is_link_local() {
                    return Err(EINVAL);
                }
                if addr != Ip::ANY {
                    if addr.is_v4mapped() || !crate::ipv6::is_local(net, addr) {
                        return Err(EINVAL);
                    }
                    self.src = addr;
                }
            }
            IPV6_HOPLIMIT | IPV6_2292HOPLIMIT => {
                let v = cmsg_int(data)?;
                if !(-1..=255).contains(&v) {
                    return Err(EINVAL);
                }
                if v >= 0 {
                    self.opt.ttl = v as u8;
                }
            }
            IPV6_TCLASS => {
                let v = cmsg_int(data)?;
                if !(-1..=255).contains(&v) {
                    return Err(EINVAL);
                }
                if v >= 0 {
                    self.opt.tos = v as u8;
                }
            }
            IPV6_DONTFRAG => {
                let v = cmsg_int(data)?;
                if !(0..=1).contains(&v) {
                    return Err(EINVAL);
                }
                self.opt.dontfrag = v != 0;
            }
            _ => return Err(EINVAL),
        }
        Ok(())
    }

    /// The interface `oif` (of the address, of IPV6_PKTINFO as an option,
    /// of IP_MULTICAST_IF), unless something before it asked for one.
    pub fn or_oif(mut self, oif: i32) -> Self {
        if self.ifindex == 0 {
            self.ifindex = oif;
        }
        self
    }

    /// Linux ip_route_output_flow(), ip6_dst_lookup_flow() for a datagram
    /// to `dst`: the device of the interface asked for (ENODEV when it is
    /// not there) or of the route (ENETUNREACH), and the source asked
    /// for, which must be this host's (ENETUNREACH), else the bound one
    /// (`bound`, of `dst`'s family), else the device's towards `dst`.
    pub fn route<'n>(&self, net: &'n Net, dst: Ip, bound: Ip) -> Result<(DevRef<'n>, Ip)> {
        let dev = match self.ifindex {
            0 => route(net, dst).ok_or(ENETUNREACH)?,
            i => net.dev_by_index(i).ok_or(ENODEV)?,
        };
        let src = if !self.src.is_any() {
            if dst.is_v4mapped() && !crate::ipv4::is_local(net, self.src.v4_addr()) {
                return Err(ENETUNREACH);
            }
            self.src
        } else if !bound.is_any() && bound.is_v4mapped() == dst.is_v4mapped() {
            bound
        } else {
            source(dev.get(), dst)
        };
        Ok((dev, src))
    }
}

/// One received datagram and where it came from.
pub struct Dgram {
    pub from: Endpoint,
    pub info: RxInfo,
    /// None: an empty datagram.
    data: Option<PacketBuf>,
}

impl Dgram {
    pub fn new(from: Endpoint, info: RxInfo, data: &[u8]) -> Result<Self> {
        let data = if data.is_empty() { None } else { Some(PacketBuf::copy_from(data)?) };
        Ok(Self { from, info, data })
    }

    /// A copy, for MSG_PEEK.
    pub fn try_clone(&self) -> Result<Self> {
        Self::new(self.from, self.info, self.bytes())
    }

    pub fn bytes(&self) -> &[u8] {
        self.data.as_ref().map_or(&[], PacketBuf::as_slice)
    }
}

/// The received datagrams of a socket, oldest first, at most `max`.
pub struct DgramQueue {
    q: KVec<Dgram>,
}

impl DgramQueue {
    pub const fn new() -> Self {
        Self { q: KVec::new() }
    }

    pub fn len(&self) -> usize {
        self.q.len()
    }

    pub fn is_empty(&self) -> bool {
        self.q.is_empty()
    }

    pub fn push(&mut self, d: Dgram) -> Result {
        self.q.push(d)
    }

    pub fn front(&self) -> Option<&Dgram> {
        self.q.first()
    }

    pub fn pop(&mut self) -> Option<Dgram> {
        self.q.remove(0)
    }
}

/// recvmsg() of one datagram, from `from`: what MSG_TRUNC reports, the
/// bytes copied.
pub fn recv_dgram<N: SockName>(d: &Dgram, from: &N, msg: &mut socket::Msg<'_>) -> Result<usize> {
    let data = d.bytes();
    let take = data.len().min(msg.len());
    if take < data.len() {
        msg.set_truncated();
    }
    msg.set_source(from);
    msg.write(&data[..take])?;
    Ok(if msg.want_full_len() { data.len() } else { take })
}

/// Linux do_ip_setsockopt(): an int, or from 1 to 3 bytes the first one;
/// 0 for none.
pub fn opt_int_or_byte(val: &[u8]) -> i32 {
    opt_int(val).unwrap_or_else(|_| val.first().map_or(0, |b| i32::from(*b)))
}

/// An int option value (setsockopt): EINVAL when shorter.
pub fn opt_int(val: &[u8]) -> Result<i32> {
    match val {
        [a, b, c, d, ..] => Ok(i32::from_ne_bytes([*a, *b, *c, *d])),
        _ => Err(EINVAL),
    }
}

/// getsockopt() of an int.
pub fn put_int(out: &mut [u8], v: i32) -> Result<usize> {
    let b = v.to_ne_bytes();
    out.get_mut(..b.len()).ok_or(EINVAL)?.copy_from_slice(&b);
    Ok(b.len())
}

/// ip(7) options every inet socket has. IP_RECVERR is kept (IR0 queues
/// no ICMP errors yet).
#[derive(Clone, Copy, Default)]
pub struct InetOpt {
    pub recverr: bool,
}

impl InetOpt {
    pub fn set(&mut self, level: i32, name: i32, val: &[u8]) -> Result {
        if level != IPPROTO_IP || name != IP_RECVERR {
            return Err(ENOPROTOOPT);
        }
        if let Ok(v) = opt_int(val) {
            self.recverr = v != 0;
        }
        Ok(())
    }

    pub fn get(&self, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        if level != IPPROTO_IP || name != IP_RECVERR {
            return Err(ENOPROTOOPT);
        }
        put_int(out, i32::from(self.recverr))
    }
}

/// ipv6(7) options of an AF_INET6 socket (Linux ipv6_pinfo).
/// IPV6_RECVERR is kept, as IP_RECVERR is.
#[derive(Clone, Copy)]
pub struct Inet6Opt {
    pub v6only: bool,
    recverr: bool,
    /// IPV6_RECVPKTINFO, IPV6_RECVHOPLIMIT, IPV6_RECVTCLASS.
    rxpktinfo: bool,
    rxhoplimit: bool,
    rxtclass: bool,
    /// IPV6_PKTINFO as an option: the interface what it sends leaves by
    /// (0: none). Linux keeps its address too, but no send uses it.
    sticky_ifindex: i32,
    /// -1: the default.
    hops: i32,
    tclass: u8,
    pmtudisc: u8,
    dontfrag: bool,
    /// IPV6_MTU: the largest packet it sends unfragmented (0: the path's).
    frag_size: usize,
}

/// Linux IPV6_MIN_MTU.
pub const IPV6_MIN_MTU: usize = 1280;

/// Linux ipv6_devconf hop_limit.
pub const HOP_LIMIT_DEFAULT: u8 = 64;

impl Inet6Opt {
    pub const fn new() -> Self {
        Self {
            v6only: false,
            recverr: false,
            rxpktinfo: false,
            rxhoplimit: false,
            rxtclass: false,
            sticky_ifindex: 0,
            hops: -1,
            tclass: 0,
            pmtudisc: IP_PMTUDISC_WANT,
            dontfrag: false,
            frag_size: 0,
        }
    }

    /// Linux do_ipv6_setsockopt(). IPV6_V6ONLY changes only while the
    /// socket has no port (`bound` false).
    pub fn set(&mut self, name: i32, val: &[u8], bound: bool) -> Result {
        if name == IPV6_PKTINFO {
            if val.len() < 20 {
                return Err(EINVAL);
            }
            self.sticky_ifindex = opt_int(&val[16..])?;
            return Ok(());
        }
        let v = opt_int(val)?;
        let byte = || if (-1..=255).contains(&v) { Ok(v) } else { Err(EINVAL) };
        match name {
            IPV6_V6ONLY if bound => return Err(EINVAL),
            IPV6_V6ONLY => self.v6only = v != 0,
            IPV6_RECVERR => self.recverr = v != 0,
            IPV6_RECVPKTINFO => self.rxpktinfo = v != 0,
            IPV6_RECVHOPLIMIT => self.rxhoplimit = v != 0,
            IPV6_RECVTCLASS => self.rxtclass = v != 0,
            IPV6_UNICAST_HOPS => self.hops = byte()?,
            IPV6_TCLASS => self.tclass = byte()?.max(0) as u8,
            IPV6_MTU_DISCOVER => {
                self.pmtudisc = u8::try_from(v).ok().filter(|m| *m <= IP_PMTUDISC_OMIT).ok_or(EINVAL)?;
            }
            IPV6_DONTFRAG => self.dontfrag = v != 0,
            IPV6_MTU if v != 0 && (v as usize) < IPV6_MIN_MTU => return Err(EINVAL),
            IPV6_MTU => self.frag_size = v as usize,
            _ => return Err(ENOPROTOOPT),
        }
        Ok(())
    }

    pub fn get(&self, name: i32, out: &mut [u8]) -> Result<usize> {
        let v = match name {
            IPV6_V6ONLY => i32::from(self.v6only),
            IPV6_RECVERR => i32::from(self.recverr),
            IPV6_RECVPKTINFO => i32::from(self.rxpktinfo),
            IPV6_RECVHOPLIMIT => i32::from(self.rxhoplimit),
            IPV6_RECVTCLASS => i32::from(self.rxtclass),
            IPV6_UNICAST_HOPS if self.hops < 0 => i32::from(HOP_LIMIT_DEFAULT),
            IPV6_UNICAST_HOPS => self.hops,
            IPV6_TCLASS => i32::from(self.tclass),
            IPV6_MTU_DISCOVER => i32::from(self.pmtudisc),
            IPV6_DONTFRAG => i32::from(self.dontfrag),
            _ => return Err(ENOPROTOOPT),
        };
        put_int(out, v)
    }

    /// The interface IPV6_PKTINFO set for what it sends (0: none).
    pub fn oif(&self) -> i32 {
        self.sticky_ifindex
    }

    /// What its packets carry; the hop limit 0 is the default.
    pub fn tx(&self) -> TxOpt {
        TxOpt { ttl: self.hops.max(0) as u8, tos: self.tclass, pmtudisc: self.pmtudisc, dontfrag: self.dontfrag, frag_size: self.frag_size }
    }

    /// Linux ip6_datagram_recv_specific_ctl() of `d`, as the options
    /// ask: IPV6_PKTINFO (struct in6_pktinfo: the destination, an IPv4
    /// one mapped, and the interface), then the IPV6_HOPLIMIT and the
    /// IPV6_TCLASS of its header, each an int. A fault loses a message,
    /// not the data.
    pub fn put_cmsgs(&self, d: &Dgram, msg: &mut socket::Msg<'_>) {
        if self.rxpktinfo {
            let mut pi = [0u8; 20];
            pi[..16].copy_from_slice(&d.info.dst.0);
            pi[16..].copy_from_slice(&d.info.ifindex.to_ne_bytes());
            let _ = msg.put_cmsg(IPPROTO_IPV6, IPV6_PKTINFO, &pi);
        }
        if self.rxhoplimit {
            let _ = msg.put_cmsg(IPPROTO_IPV6, IPV6_HOPLIMIT, &i32::from(d.info.ttl).to_ne_bytes());
        }
        if self.rxtclass {
            let _ = msg.put_cmsg(IPPROTO_IPV6, IPV6_TCLASS, &i32::from(d.info.tos).to_ne_bytes());
        }
    }
}

/// The options of an inet socket at a level: SOL_IPV6 only on AF_INET6
/// sockets (Linux ip_setsockopt() is ENOPROTOOPT for any level but SOL_IP).
pub fn ipv6_level(level: i32, v6: bool) -> Result<bool> {
    match level {
        IPPROTO_IPV6 if v6 => Ok(true),
        IPPROTO_IPV6 => Err(ENOPROTOOPT),
        _ => Ok(false),
    }
}

/// ip(7) options of a datagram socket (Linux inet_sock): those of every
/// inet socket, the TTL, TOS and IP_MTU_DISCOVER mode of what it sends,
/// and the control messages its recvmsg() brings.
#[derive(Clone, Copy)]
pub struct DgramOpt {
    inet: InetOpt,
    /// 0: the default.
    ttl: u8,
    tos: u8,
    pmtudisc: u8,
    pktinfo: bool,
    recvttl: bool,
    recvtos: bool,
}

impl DgramOpt {
    /// Linux inet_create() with ip_no_pmtu_disc 0: IP_PMTUDISC_WANT.
    pub const fn new() -> Self {
        Self { inet: InetOpt { recverr: false }, ttl: 0, tos: 0, pmtudisc: IP_PMTUDISC_WANT, pktinfo: false, recvttl: false, recvtos: false }
    }

    pub fn set(&mut self, level: i32, name: i32, val: &[u8]) -> Result {
        if level != IPPROTO_IP {
            return self.inet.set(level, name, val);
        }
        let v = opt_int_or_byte(val);
        match name {
            IP_TTL if val.is_empty() || !(v == -1 || (1..=255).contains(&v)) => return Err(EINVAL),
            IP_TTL => self.ttl = v.max(0) as u8,
            IP_TOS => self.tos = v as u8,
            IP_PKTINFO => self.pktinfo = v != 0,
            IP_RECVTTL => self.recvttl = v != 0,
            IP_RECVTOS => self.recvtos = v != 0,
            IP_MTU_DISCOVER => {
                self.pmtudisc = u8::try_from(v).ok().filter(|m| *m <= IP_PMTUDISC_OMIT).ok_or(EINVAL)?;
            }
            _ => return self.inet.set(level, name, val),
        }
        Ok(())
    }

    pub fn get(&self, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        if level != IPPROTO_IP {
            return self.inet.get(level, name, out);
        }
        match name {
            IP_TTL if self.ttl == 0 => put_int(out, i32::from(crate::ipv4::DEFAULT_TTL)),
            IP_TTL => put_int(out, i32::from(self.ttl)),
            IP_TOS => put_int(out, i32::from(self.tos)),
            IP_PKTINFO => put_int(out, i32::from(self.pktinfo)),
            IP_RECVTTL => put_int(out, i32::from(self.recvttl)),
            IP_RECVTOS => put_int(out, i32::from(self.recvtos)),
            IP_MTU_DISCOVER => put_int(out, i32::from(self.pmtudisc)),
            _ => self.inet.get(level, name, out),
        }
    }

    /// What its packets carry.
    pub fn tx(&self) -> TxOpt {
        TxOpt { ttl: self.ttl, tos: self.tos, pmtudisc: self.pmtudisc, ..TxOpt::KERNEL }
    }

    /// Linux ip_cmsg_recv() of `d`: IP_PKTINFO (struct in_pktinfo), then
    /// IP_TTL (an int) and IP_TOS (a byte), as the options ask. A fault
    /// loses a message, not the data.
    pub fn put_cmsgs(&self, d: &Dgram, msg: &mut socket::Msg<'_>) {
        if self.pktinfo {
            let mut pi = [0u8; 12];
            pi[0..4].copy_from_slice(&d.info.ifindex.to_ne_bytes());
            pi[4..8].copy_from_slice(&d.info.spec_dst.to_ne_bytes());
            pi[8..12].copy_from_slice(&d.info.dst.v4_addr().to_ne_bytes());
            let _ = msg.put_cmsg(IPPROTO_IP, IP_PKTINFO, &pi);
        }
        if self.recvttl {
            let _ = msg.put_cmsg(IPPROTO_IP, IP_TTL, &i32::from(d.info.ttl).to_ne_bytes());
        }
        if self.recvtos {
            let _ = msg.put_cmsg(IPPROTO_IP, IP_TOS, &[d.info.tos]);
        }
    }
}

/// The slot of a socket in a protocol's table: the table grows; a freed
/// slot is reused.
pub fn slot_insert<T>(table: &mut KVec<Option<T>>, value: T) -> Result<usize> {
    if let Some(i) = table.iter().position(Option::is_none) {
        table[i] = Some(value);
        return Ok(i);
    }
    table.push(Some(value))?;
    Ok(table.len() - 1)
}
