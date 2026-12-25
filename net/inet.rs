// SPDX-License-Identifier: GPL-3.0-only
//! What the inet socket protocols share (Linux net/ipv4/af_inet.c): which
//! protocol socket(2) makes, address checks, ephemeral ports, the queue of
//! received datagrams, and IP_RECVERR.

use crate::errno::{Result, EACCES, EADDRNOTAVAIL, EINVAL, ENOPROTOOPT, EPERM, EPROTONOSUPPORT, ESOCKTNOSUPPORT};
use crate::heap::KVec;
use crate::net::PacketBuf;
use crate::socket::{self, InetAddr, IPPROTO_ICMP, IPPROTO_IP, IPPROTO_TCP, IPPROTO_UDP, IP_RECVERR, SOCK_DGRAM, SOCK_RAW, SOCK_STREAM};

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
    protocol: i32,
    /// protocol 0 means this one.
    default: bool,
    /// Needs CAP_NET_RAW.
    raw: bool,
}

const INETSW: [ProtoSw; 3] = [
    ProtoSw { kind: Kind::Tcp, sock_type: SOCK_STREAM, protocol: IPPROTO_TCP, default: true, raw: false },
    ProtoSw { kind: Kind::Udp, sock_type: SOCK_DGRAM, protocol: IPPROTO_UDP, default: true, raw: false },
    ProtoSw { kind: Kind::Raw, sock_type: SOCK_RAW, protocol: IPPROTO_ICMP, default: false, raw: true },
];

/// Linux inet_create(): the protocol of (type, protocol), and its number.
pub fn lookup(sock_type: i32, protocol: i32) -> Result<(Kind, i32)> {
    let mut err = ESOCKTNOSUPPORT;
    for p in INETSW.iter().filter(|p| p.sock_type == sock_type) {
        err = EPROTONOSUPPORT;
        if protocol != p.protocol && !(protocol == 0 && p.default) {
            continue;
        }
        if p.raw && !socket::capable_net_raw() {
            return Err(EPERM);
        }
        return Ok((p.kind, p.protocol));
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
        None => crate::ipv4::config().addr,
    }
}

/// One received datagram and where it came from.
pub struct Dgram {
    pub from: InetAddr,
    /// None: an empty datagram.
    data: Option<PacketBuf>,
}

impl Dgram {
    pub fn new(from: InetAddr, data: &[u8]) -> Result<Self> {
        let data = if data.is_empty() { None } else { Some(PacketBuf::copy_from(data)?) };
        Ok(Self { from, data })
    }

    /// A datagram of `head` then `tail` (a raw socket gets the IP header).
    pub fn new2(from: InetAddr, head: &[u8], tail: &[u8]) -> Result<Self> {
        let mut buf = PacketBuf::zeroed(head.len() + tail.len())?;
        let b = buf.as_mut_slice();
        b[..head.len()].copy_from_slice(head);
        b[head.len()..].copy_from_slice(tail);
        Ok(Self { from, data: Some(buf) })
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
