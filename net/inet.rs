// SPDX-License-Identifier: GPL-3.0-only
//! What the inet socket protocols share (Linux net/ipv4/af_inet.c): which
//! protocol socket(2) makes, address checks, ephemeral ports, the queue of
//! received datagrams, and the ip(7) options.

use crate::errno::{Result, EACCES, EADDRNOTAVAIL, EINVAL, ENOPROTOOPT, EPERM, EPROTONOSUPPORT, ESOCKTNOSUPPORT};
use crate::heap::KVec;
use crate::net::{NetDev, PacketBuf};
use crate::ipv4::TxOpt;
use crate::socket::{
    self, InetAddr, IPPROTO_IP, IPPROTO_TCP, IPPROTO_UDP, IP_MTU_DISCOVER, IP_PKTINFO, IP_PMTUDISC_OMIT, IP_PMTUDISC_WANT,
    IP_RECVERR, IP_RECVTOS, IP_TOS, SOCK_DGRAM, SOCK_RAW, SOCK_STREAM,
};

/// Linux ip_local_port_range.
pub const EPHEMERAL_FIRST: u16 = 32768;
pub const EPHEMERAL_LAST: u16 = 60999;
/// Below it a bind needs CAP_NET_BIND_SERVICE (Linux PROT_SOCK).
const PROT_SOCK: u16 = 1024;
/// 127.0.0.1, network order.
const LOOPBACK: u32 = 0x7f00_0001u32.to_be();

/// The protocols socket(AF_INET, ...) makes (Linux inetsw_array).
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    Tcp,
    Udp,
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

const INETSW: [ProtoSw; 3] = [
    ProtoSw { kind: Kind::Tcp, sock_type: SOCK_STREAM, protocol: IPPROTO_TCP, raw: false },
    ProtoSw { kind: Kind::Udp, sock_type: SOCK_DGRAM, protocol: IPPROTO_UDP, raw: false },
    ProtoSw { kind: Kind::Raw, sock_type: SOCK_RAW, protocol: IPPROTO_IP, raw: true },
];

/// Linux IPPROTO_MAX.
const IPPROTO_MAX: i32 = 263;

/// Linux inet_create(): the protocol of (type, protocol), and its number.
/// Protocol 0 picks the type's own; a raw socket takes any protocol that
/// fits its header's byte, and none by default.
pub fn lookup(sock_type: i32, protocol: i32) -> Result<(Kind, i32)> {
    if !(0..IPPROTO_MAX).contains(&protocol) {
        return Err(EINVAL);
    }
    let mut err = ESOCKTNOSUPPORT;
    for p in INETSW.iter().filter(|p| p.sock_type == sock_type) {
        err = EPROTONOSUPPORT;
        let hit = if protocol == p.protocol {
            protocol != IPPROTO_IP
        } else {
            protocol == IPPROTO_IP || p.protocol == IPPROTO_IP
        };
        if !hit || (p.raw && protocol > 255) {
            continue;
        }
        if p.raw && !socket::capable_net_raw() {
            return Err(EPERM);
        }
        return Ok((p.kind, if protocol == IPPROTO_IP { p.protocol } else { protocol }));
    }
    Err(err)
}

/// An address of this host: 0.0.0.0, 127/8, or the configured one.
pub fn addr_local(addr: u32) -> bool {
    crate::ipv4::is_local(addr)
}

/// Linux inet_bind(): a local address, and a privileged port only with
/// CAP_NET_BIND_SERVICE.
pub fn bind_check(a: InetAddr) -> Result<InetAddr> {
    if !addr_local(a.addr) {
        return Err(EADDRNOTAVAIL);
    }
    if a.port != 0 && a.port < PROT_SOCK && !socket::capable_net_bind_service() {
        return Err(EACCES);
    }
    Ok(a)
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

/// Linux ip_route_connect(): no destination (0.0.0.0) means this host.
pub fn route_dst(dst: u32) -> u32 {
    if dst == 0 { LOOPBACK } else { dst }
}

/// The source address of what goes to `dst`: loopback's for this host,
/// else the configured one.
pub fn source_for(dst: u32) -> u32 {
    match crate::ipv4::route(dst) {
        Some(dev) => crate::ipv4::source(dev, dst),
        None => 0,
    }
}

/// How a datagram arrived (Linux in_pktinfo and the IP header): what
/// IP_PKTINFO and IP_RECVTOS report.
#[derive(Clone, Copy, Default)]
pub struct RxInfo {
    pub ifindex: i32,
    /// The address a reply goes from (Linux fib_compute_spec_dst()).
    pub spec_dst: u32,
    /// The destination of the IP header.
    pub dst: u32,
    pub tos: u8,
}

impl RxInfo {
    /// A packet from `src` to `dst` with `tos` that came in on `dev`.
    pub fn new(dev: NetDev, src: u32, dst: u32, tos: u8) -> Self {
        // Linux fib_compute_spec_dst(): the destination when it is ours,
        // else (a broadcast) our address towards the sender.
        let spec_dst = if crate::ipv4::is_local(dst) { dst } else { crate::ipv4::source(dev, src) };
        Self { ifindex: dev.ifindex(), spec_dst, dst, tos }
    }
}

/// One received datagram and where it came from.
pub struct Dgram {
    pub from: InetAddr,
    pub info: RxInfo,
    /// None: an empty datagram.
    data: Option<PacketBuf>,
}

impl Dgram {
    pub fn new(from: InetAddr, info: RxInfo, data: &[u8]) -> Result<Self> {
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

/// recvmsg() of one datagram: what MSG_TRUNC reports, the bytes copied.
pub fn recv_dgram(d: &Dgram, msg: &mut socket::Msg<'_>) -> Result<usize> {
    let data = d.bytes();
    let take = data.len().min(msg.len());
    if take < data.len() {
        msg.set_truncated();
    }
    msg.set_source(&d.from);
    msg.write(&data[..take])?;
    Ok(if msg.want_full_len() { data.len() } else { take })
}

/// Linux do_ip_setsockopt(): an int, or from 1 to 3 bytes the first one;
/// 0 for none.
fn opt_int_or_byte(val: &[u8]) -> i32 {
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

/// ip(7) options of a datagram socket (Linux inet_sock): those of every
/// inet socket, the TOS and IP_MTU_DISCOVER mode of what it sends, and the
/// control messages its recvmsg() brings.
#[derive(Clone, Copy)]
pub struct DgramOpt {
    inet: InetOpt,
    tos: u8,
    pmtudisc: u8,
    pktinfo: bool,
    recvtos: bool,
}

impl DgramOpt {
    /// Linux inet_create() with ip_no_pmtu_disc 0: IP_PMTUDISC_WANT.
    pub const fn new() -> Self {
        Self { inet: InetOpt { recverr: false }, tos: 0, pmtudisc: IP_PMTUDISC_WANT, pktinfo: false, recvtos: false }
    }

    pub fn set(&mut self, level: i32, name: i32, val: &[u8]) -> Result {
        if level != IPPROTO_IP {
            return self.inet.set(level, name, val);
        }
        let v = opt_int_or_byte(val);
        match name {
            IP_TOS => self.tos = v as u8,
            IP_PKTINFO => self.pktinfo = v != 0,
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
            IP_TOS => put_int(out, i32::from(self.tos)),
            IP_PKTINFO => put_int(out, i32::from(self.pktinfo)),
            IP_RECVTOS => put_int(out, i32::from(self.recvtos)),
            IP_MTU_DISCOVER => put_int(out, i32::from(self.pmtudisc)),
            _ => self.inet.get(level, name, out),
        }
    }

    /// What its packets carry.
    pub fn tx(&self) -> TxOpt {
        TxOpt { ttl: 0, tos: self.tos, pmtudisc: self.pmtudisc }
    }

    /// Linux ip_cmsg_recv() of `d`: IP_PKTINFO (struct in_pktinfo), then
    /// IP_TOS, as the options ask. A fault loses a message, not the data.
    pub fn put_cmsgs(&self, d: &Dgram, msg: &mut socket::Msg<'_>) {
        if self.pktinfo {
            let mut pi = [0u8; 12];
            pi[0..4].copy_from_slice(&d.info.ifindex.to_ne_bytes());
            pi[4..8].copy_from_slice(&d.info.spec_dst.to_ne_bytes());
            pi[8..12].copy_from_slice(&d.info.dst.to_ne_bytes());
            let _ = msg.put_cmsg(IPPROTO_IP, IP_PKTINFO, &pi);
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
