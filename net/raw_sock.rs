// SPDX-License-Identifier: GPL-3.0-only
//! Raw sockets of both families (Linux net/ipv4/raw.c, net/ipv6/raw.c), in
//! one table: a SOCK_RAW socket of protocol P reads a copy of every packet
//! of P this host gets and sends P's payloads. An IPv4 one reads the IP
//! header too and sends whole packets with IP_HDRINCL (always so for
//! IPPROTO_RAW); an IPv6 one reads what follows the IPv6 headers, lets
//! ICMPv6 types through as ICMP6_FILTER says, and has the kernel fill in
//! and check a checksum where IPV6_CHECKSUM says (always for ICMPv6).

use core::marker::PhantomData;

use crate::errno::{Result, EADDRNOTAVAIL, EDESTADDRREQ, EINVAL, EMSGSIZE, ENODEV, ENOPROTOOPT, ENOTCONN, EOPNOTSUPP};
use crate::heap::KVec;
use crate::icmpv6::NEXTHDR_ICMP;
use crate::inet::{self, Dgram, DgramQueue, Endpoint, Family, Inet6Opt, Ip, RxInfo, TxCtl};
use crate::ipv4::TxOpt;
use crate::net::{self, Bytes, Dev, DevRef, Net, NetId, PacketBuf};
use crate::socket::{
    Addr, InetSnap, Msg, Proto, Socket, Waker, AF_UNSPEC, IPPROTO_IP, IPPROTO_IPV6, IPPROTO_RAW, IP_HDRINCL, IP_MULTICAST_IF, IP_TTL, POLL_BUSY_LOOP,
    POLL_READABLE, POLL_WRITABLE, SOL_SOCKET, SO_BINDTODEVICE,
};
use crate::sync::SpinLock;

/// Received messages a socket keeps before it drops new ones.
const RX_MAX: usize = 32;
/// The largest message a raw socket sends (Linux raw_sendmsg()).
const MSG_MAX: usize = 0xffff;
const DEFAULT_TTL: u8 = 64;
const IFNAMSIZ: usize = 16;
/// /proc/net/raw states: Linux TCP_ESTABLISHED, TCP_CLOSE.
const ST_CONNECTED: u8 = 1;
const ST_CLOSE: u8 = 7;
/// Linux SOL_RAW and SOL_ICMPV6: the levels of raw and ICMPv6 options.
const SOL_RAW: i32 = 255;
const SOL_ICMPV6: i32 = NEXTHDR_ICMP as i32;
/// Linux in6.h, icmpv6.h.
const IPV6_CHECKSUM: i32 = 7;
const IPV6_HDRINCL: i32 = 36;
const ICMPV6_FILTER: i32 = 1;
/// struct icmp6_filter: a bit per ICMPv6 type, set for those not taken.
const FILTER_LEN: usize = 32;
/// Where an ICMPv6 message has its checksum (Linux rawv6_init_sk()).
const ICMPV6_CSUM_OFFSET: usize = 2;

struct Raw {
    net: NetId,
    /// AF_INET6.
    v6: bool,
    /// The IP protocol it reads and sends.
    proto: u8,
    /// IP_HDRINCL, IPV6_HDRINCL: what it sends starts with the IP header.
    hdrincl: bool,
    /// bind(2), or ::.
    bind: Ip,
    /// connect(2), or ::.
    peer: Ip,
    mcast_if: u32,
    ttl: u8,
    /// SO_BINDTODEVICE, or empty.
    bind_dev: [u8; IFNAMSIZ],
    ip6: Inet6Opt,
    /// IPV6_CHECKSUM: the offset of the checksum the kernel fills in.
    csum: Option<usize>,
    /// ICMP6_FILTER.
    filter: [u8; FILTER_LEN],
    rx: DgramQueue,
    ino: u64,
    /// What wakes the socket: a packet came.
    waker: Waker,
}

impl Raw {
    /// Does the filter let ICMPv6 type `kind` through (Linux
    /// icmpv6_filter())?
    fn passes(&self, kind: u8) -> bool {
        let at = usize::from(kind >> 5) * 4;
        let word = u32::from_ne_bytes([self.filter[at], self.filter[at + 1], self.filter[at + 2], self.filter[at + 3]]);
        word & (1 << (kind & 31)) == 0
    }

    /// Does a packet from `src` to `dst` that came in on `name` match its
    /// addresses and device?
    fn matches(&self, src: Ip, dst: Ip, name: &[u8; IFNAMSIZ]) -> bool {
        (self.bind.is_any() || self.bind == dst)
            && (self.peer.is_any() || self.peer == src)
            && (self.bind_dev[0] == 0 || self.bind_dev == *name)
    }
}

static SOCKS: SpinLock<KVec<Option<Raw>>> = SpinLock::new(KVec::new());

/// A raw socket of family `F`: its slot in SOCKS.
pub struct RawSock<F> {
    slot: usize,
    family: PhantomData<F>,
}

/// A socket of `protocol` (inet lookup() keeps it within 1..=255).
pub fn create<F: Family>(net: &Net, protocol: i32, waker: Waker) -> Result<RawSock<F>> {
    let proto = protocol as u8;
    let raw = Raw {
        net: net.id(),
        v6: F::V6,
        proto,
        hdrincl: protocol == IPPROTO_RAW,
        bind: Ip::ANY,
        peer: Ip::ANY,
        mcast_if: 0,
        ttl: DEFAULT_TTL,
        bind_dev: [0; IFNAMSIZ],
        ip6: Inet6Opt::new(),
        csum: (F::V6 && proto == NEXTHDR_ICMP).then_some(ICMPV6_CSUM_OFFSET),
        filter: [0; FILTER_LEN],
        rx: DgramQueue::new(),
        ino: 0,
        waker,
    };
    let slot = inet::slot_insert(&mut SOCKS.lock(), raw)?;
    Ok(RawSock { slot, family: PhantomData })
}

impl<F: Family> RawSock<F> {
    /// `f` on this socket's state, under the table lock.
    fn with<R>(&self, sock: &Socket, f: impl FnOnce(&mut Raw) -> R) -> R {
        let mut t = SOCKS.lock();
        let r = t[self.slot].as_mut().expect("a live raw socket has its slot");
        r.ino = sock.ino();
        f(r)
    }
}

/// Queue `data` from `from` on `r`; wakes it. Whether it took it.
fn push(r: &mut Raw, from: Ip, info: RxInfo, data: &[u8]) -> bool {
    if r.rx.len() >= RX_MAX {
        return false;
    }
    let Ok(d) = Dgram::new(Endpoint { ip: from, port: 0 }, info, data) else {
        return false;
    };
    if r.rx.push(d).is_err() {
        return false;
    }
    // The table lock is a subsystem lock: a wake may nest.
    r.waker.wake();
    true
}

/// `part` with the tail of `packet`, which it is of, after it: when there is
/// one, and a socket that may read it.
fn with_tail(socks: &KVec<Option<Raw>>, part: &[u8], packet: &PacketBuf) -> Option<Bytes> {
    let tail = packet.tail().filter(|_| socks.iter().any(Option::is_some))?;
    let mut all = Bytes::with_capacity(part.len() + tail.len()).ok()?;
    (all.append(part) && all.append(tail)).then_some(all)
}

/// An IPv4 packet for this host arrived on `dev`: a copy to every raw
/// socket of its protocol that its addresses and device match (Linux
/// raw_v4_input()). The tail of `packet` follows `pkt`. Whether one took it.
pub fn deliver(dev: Dev<'_>, pkt: &[u8], packet: &PacketBuf, src: u32, dst: u32) -> bool {
    if pkt.len() < 20 {
        return false;
    }
    let name = dev.name();
    let (from, to) = (Ip::v4(src), Ip::v4(dst));
    let info = RxInfo::new(dev, src, dst, pkt[1], pkt[8]);
    let mut took = false;
    let mut t = SOCKS.lock();
    let whole = with_tail(&t, pkt, packet);
    for r in t.iter_mut().flatten().filter(|r| r.net == dev.net().id()) {
        if !r.v6 && r.proto == pkt[9] && r.matches(from, to, &name) {
            took |= push(r, from, info, whole.as_ref().map_or(pkt, |w| w));
        }
    }
    took
}

/// The upper-layer message `msg` of protocol `next`, from `src` to `dst`
/// with traffic class `tclass` and hop limit `hops`, arrived on `dev`: a
/// copy to every IPv6 raw socket of that protocol whose addresses,
/// device, ICMPv6 filter and checksum take it (Linux ipv6_raw_deliver()).
/// Whether one took it.
pub fn deliver6(dev: Dev<'_>, next: u8, msg: &[u8], packet: &PacketBuf, (src, dst): (Ip, Ip), (tclass, hops): (u8, u8)) -> bool {
    let name = dev.name();
    let info = RxInfo::new6(dev, dst, tclass, hops);
    let mut took = false;
    let mut t = SOCKS.lock();
    let whole = with_tail(&t, msg, packet);
    let msg = whole.as_ref().map_or(msg, |w| w);
    for r in t.iter_mut().flatten().filter(|r| r.net == dev.net().id()) {
        if !r.v6 || r.proto != next || !r.matches(src, dst, &name) {
            continue;
        }
        if next == NEXTHDR_ICMP && msg.first().is_some_and(|t| !r.passes(*t)) {
            continue;
        }
        if r.csum.is_some() && packet.partial().is_none() && crate::ipv6::l4_checksum(next, msg, &src, &dst) != 0 {
            continue;
        }
        took |= push(r, src, info, msg);
    }
    took
}

/// /proc/net/raw (`v6` false) and raw6.
pub fn walk(net: NetId, v6: bool, mut f: impl FnMut(&InetSnap) -> i32) -> i32 {
    for r in SOCKS.lock().iter().flatten().filter(|r| r.net == net && r.v6 == v6) {
        let snap = InetSnap {
            local: Endpoint { ip: r.bind, port: u16::from(r.proto) },
            remote: Endpoint { ip: r.peer, port: 0 },
            state: if r.peer.is_any() { ST_CLOSE } else { ST_CONNECTED },
            ino: r.ino,
        };
        let err = f(&snap);
        if err != 0 {
            return err;
        }
    }
    0
}

fn bound_dev<'n>(net: &'n Net, name: &[u8; IFNAMSIZ]) -> Option<Result<DevRef<'n>>> {
    (name[0] != 0).then(|| net.dev_by_name(name).ok_or(ENODEV))
}

/// Linux rawv6_push_pending_frames(): the checksum of `msg` at `offset`,
/// over the pseudo-header, whatever the caller left there. EINVAL when it
/// does not fit.
fn fill_checksum(msg: &mut [u8], offset: usize, proto: u8, src: &Ip, dst: &Ip) -> Result {
    if offset + 1 >= msg.len() {
        return Err(EINVAL);
    }
    msg[offset..offset + 2].fill(0);
    let sum = crate::ipv6::l4_checksum(proto, msg, src, dst);
    msg[offset..offset + 2].copy_from_slice(&sum.to_be_bytes());
    Ok(())
}

impl<F: Family> RawSock<F> {
    /// Linux raw_setsockopt() of an AF_INET socket.
    fn set_v4(&self, sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        if level != IPPROTO_IP {
            return Err(ENOPROTOOPT);
        }
        match name {
            // ip(7): a struct in_addr, or from 8 bytes up a struct ip_mreqn
            // whose address is the second word.
            IP_MULTICAST_IF => {
                let at = if val.len() >= 8 { 4 } else { 0 };
                let ip = inet::opt_int(&val[at..])? as u32;
                self.with(sock, |r| r.mcast_if = ip);
                Ok(())
            }
            IP_HDRINCL => {
                let on = inet::opt_int(val)? != 0;
                self.with(sock, |r| r.hdrincl = on);
                Ok(())
            }
            IP_TTL => {
                let v = inet::opt_int(val)?;
                let ttl = match v {
                    -1 => DEFAULT_TTL,
                    1..=255 => v as u8,
                    _ => return Err(EINVAL),
                };
                self.with(sock, |r| r.ttl = ttl);
                Ok(())
            }
            _ => Err(ENOPROTOOPT),
        }
    }

    /// Linux rawv6_setsockopt(): IPV6_CHECKSUM and IPV6_HDRINCL at
    /// SOL_RAW or IPPROTO_IPV6 (not IPV6_CHECKSUM of ICMPv6 there, RFC
    /// 3542), ICMP6_FILTER at SOL_ICMPV6, the ipv6(7) options else.
    fn set_v6(&self, sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        let raw_opt = level == SOL_RAW || (level == IPPROTO_IPV6 && matches!(name, IPV6_CHECKSUM | IPV6_HDRINCL));
        if level == SOL_ICMPV6 {
            return self.with(sock, |r| {
                if r.proto != NEXTHDR_ICMP {
                    return Err(EOPNOTSUPP);
                }
                if name != ICMPV6_FILTER {
                    return Err(ENOPROTOOPT);
                }
                let n = val.len().min(FILTER_LEN);
                r.filter[..n].copy_from_slice(&val[..n]);
                Ok(())
            });
        }
        if !raw_opt {
            if level != IPPROTO_IPV6 {
                return Err(ENOPROTOOPT);
            }
            return self.with(sock, |r| r.ip6.set(name, val, false));
        }
        let v = inet::opt_int(val)?;
        self.with(sock, |r| match name {
            IPV6_HDRINCL => {
                r.hdrincl = v != 0;
                Ok(())
            }
            IPV6_CHECKSUM if r.proto == NEXTHDR_ICMP && level == IPPROTO_IPV6 => Err(EINVAL),
            IPV6_CHECKSUM if v > 0 && v & 1 != 0 => Err(EINVAL),
            IPV6_CHECKSUM => {
                r.csum = usize::try_from(v).ok();
                Ok(())
            }
            _ => Err(ENOPROTOOPT),
        })
    }

    /// Linux rawv6_getsockopt().
    fn get_v6(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        let raw_opt = level == SOL_RAW || (level == IPPROTO_IPV6 && matches!(name, IPV6_CHECKSUM | IPV6_HDRINCL));
        self.with(sock, |r| {
            if level == SOL_ICMPV6 {
                if r.proto != NEXTHDR_ICMP {
                    return Err(EOPNOTSUPP);
                }
                if name != ICMPV6_FILTER {
                    return Err(ENOPROTOOPT);
                }
                let n = out.len().min(FILTER_LEN);
                out[..n].copy_from_slice(&r.filter[..n]);
                return Ok(n);
            }
            if !raw_opt {
                return if level == IPPROTO_IPV6 { r.ip6.get(name, out) } else { Err(ENOPROTOOPT) };
            }
            match name {
                IPV6_HDRINCL => inet::put_int(out, i32::from(r.hdrincl)),
                IPV6_CHECKSUM => inet::put_int(out, r.csum.map_or(-1, |o| o as i32)),
                _ => Err(ENOPROTOOPT),
            }
        })
    }
}

impl<F: Family> Proto for RawSock<F> {
    type Name = F::Name;

    fn release(self) {
        SOCKS.lock()[self.slot] = None;
    }

    fn bind(&self, sock: &Socket, addr: &Addr<'_>) -> Result {
        let ip = F::parse(addr)?.ip;
        let local = if F::V6 {
            !ip.is_v4mapped() && crate::ipv6::is_local(sock.net(), ip)
        } else {
            crate::ipv4::is_local(sock.net(), ip.v4_addr())
        };
        if !local {
            return Err(EADDRNOTAVAIL);
        }
        self.with(sock, |r| r.bind = ip);
        Ok(())
    }

    fn connect(&self, sock: &Socket, addr: &Addr<'_>, _nonblock: bool) -> Result {
        let peer = if addr.family() == Some(AF_UNSPEC) { Ip::ANY } else { F::parse(addr)?.ip };
        self.with(sock, |r| r.peer = peer);
        Ok(())
    }

    fn getname(&self, sock: &Socket, peer: bool) -> Result<F::Name> {
        let (bind, rem, proto) = self.with(sock, |r| (r.bind, r.peer, r.proto));
        match peer {
            true if rem.is_any() => Err(ENOTCONN),
            true => Ok(F::name(Endpoint { ip: rem, port: 0 })),
            false => Ok(F::name(Endpoint { ip: bind, port: u16::from(proto) })),
        }
    }

    /// Linux raw_sendmsg(), rawv6_sendmsg(): to the address named (whose
    /// port, on AF_INET6, is 0 or the protocol), else the connected one.
    fn sendmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let (name, peer, ttl, proto, hdrincl, csum, ip6, local) =
            self.with(sock, |r| (r.bind_dev, r.peer, r.ttl, r.proto, r.hdrincl, r.csum, r.ip6, r.bind));
        let len = msg.len();
        if len > MSG_MAX {
            return Err(EMSGSIZE);
        }
        let dst = match msg.name() {
            Some(a) => {
                let e = F::parse(&a)?;
                if F::V6 && e.port != 0 && e.port != u16::from(proto) && proto as i32 != IPPROTO_RAW {
                    return Err(EINVAL);
                }
                e.ip
            }
            None if !peer.is_any() => peer,
            None => return Err(EDESTADDRREQ),
        };
        let dst = if F::V6 { inet::route_dst(dst, true, true)? } else { Ip::v4_mapped(dst.v4_addr()) };
        let oif = bound_dev(sock.net(), &name).transpose()?.map_or(0, |d| d.get().ifindex());
        let base = if F::V6 { ip6.tx() } else { TxOpt { ttl, ..TxOpt::KERNEL } };
        let ctl = TxCtl::parse(sock.net(), msg, F::V6, base, oif)?.or_oif(ip6.oif());
        let (dev, src) = ctl.route(sock.net(), dst, local)?;
        let dev = dev.get();
        let mut buf = PacketBuf::zeroed(len)?;
        let b = buf.as_mut_slice();
        msg.read(b)?;
        match (F::V6, hdrincl) {
            (false, true) => crate::ipv4::send_hdrincl(dev, dst.v4_addr(), b)?,
            (true, true) => crate::ipv6::send_hdrincl(dev, dst, b)?,
            (v6, false) => {
                if let Some(offset) = csum.filter(|_| v6) {
                    fill_checksum(b, offset, proto, &src, &dst)?;
                }
                inet::send(dev, src, dst, proto, b, ctl.opt)?;
            }
        }
        Ok(len)
    }

    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        net::poll_devices();
        let peek = msg.peek();
        let (d, ip6) = self.with(sock, |r| {
            let d = if peek { r.rx.front().map(Dgram::try_clone) } else { r.rx.pop().map(Ok) };
            (d, r.ip6)
        });
        // The copy to the caller's memory is done without the lock.
        let d = d.ok_or(crate::errno::EAGAIN)??;
        let n = inet::recv_dgram(&d, &F::name(d.from), msg)?;
        if F::V6 {
            ip6.put_cmsgs(&d, msg);
        }
        Ok(n)
    }

    fn poll(&self, sock: &Socket) -> u32 {
        let busy = if net::poll_devices() { POLL_BUSY_LOOP } else { 0 };
        let ready = self.with(sock, |r| !r.rx.is_empty());
        busy | POLL_WRITABLE | if ready { POLL_READABLE } else { 0 }
    }

    fn setsockopt(&self, sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        if level == SOL_SOCKET && name == SO_BINDTODEVICE {
            let mut dev = [0u8; IFNAMSIZ];
            let n = val.len().min(IFNAMSIZ - 1);
            dev[..n].copy_from_slice(&val[..n]);
            if let Some(found) = bound_dev(sock.net(), &dev) {
                found?;
            }
            self.with(sock, |r| r.bind_dev = dev);
            return Ok(());
        }
        if F::V6 { self.set_v6(sock, level, name, val) } else { self.set_v4(sock, level, name, val) }
    }

    fn getsockopt(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        if F::V6 {
            return self.get_v6(sock, level, name, out);
        }
        if level != IPPROTO_IP {
            return Err(ENOPROTOOPT);
        }
        let (ttl, hdrincl) = self.with(sock, |r| (r.ttl, r.hdrincl));
        match name {
            IP_TTL => inet::put_int(out, i32::from(ttl)),
            IP_HDRINCL => inet::put_int(out, i32::from(hdrincl)),
            _ => Err(ENOPROTOOPT),
        }
    }
}
