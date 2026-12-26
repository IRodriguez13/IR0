// SPDX-License-Identifier: GPL-3.0-only
//! UDP sockets (Linux net/ipv4/udp.c, net/ipv6/udp.c, SOCK_DGRAM) of both
//! families, in one table keyed by [`Endpoint`]. What goes to this host
//! takes loopback, like any other traffic: net/udp.rs hands each datagram
//! for a port here.

use core::marker::PhantomData;

use crate::errno::{Result, EADDRINUSE, EAFNOSUPPORT, EAGAIN, EDESTADDRREQ, EINVAL, EMSGSIZE, ENETUNREACH, ENOTCONN, EPIPE};
use crate::heap::KVec;
use crate::inet::{self, Dgram, DgramOpt, DgramQueue, Endpoint, Family, Inet6Opt, Ip, RxInfo, TxCtl};
use crate::net::{self, Net, NetId, PacketBuf};
use crate::socket::{Addr, InetSnap, Msg, Proto, Socket, Waker, AF_INET, AF_INET6, AF_UNSPEC, IPV6_MTU, POLLHUP, POLLRDHUP, POLL_BUSY_LOOP, POLL_READABLE, POLL_WRITABLE, SHUT_BOTH, SHUT_RCV, SHUT_SEND};
use crate::sync::SpinLock;

/// Datagrams a socket keeps before it drops new ones.
const RX_MAX: usize = 32;
/// The largest datagram sendmsg() takes (Linux udp_sendmsg()); IP refuses
/// what does not fit its length field.
const MSG_MAX: usize = 0xffff;
/// The largest datagram received: what a UDP length can say, reassembled.
const RX_PKT_MAX: usize = u16::MAX as usize - 8;
/// /proc/net/udp states: Linux TCP_ESTABLISHED, TCP_CLOSE.
const ST_CONNECTED: u8 = 1;
const ST_CLOSE: u8 = 7;

struct Udp {
    net: NetId,
    ip: DgramOpt,
    ip6: Inet6Opt,
    /// AF_INET6.
    v6: bool,
    local: Endpoint,
    /// What bind(2) named: any address, port 0, for what it did not.
    bound: Endpoint,
    peer: Option<Endpoint>,
    shutdown: u8,
    reuseaddr: bool,
    rx: DgramQueue,
    ino: u64,
    /// What wakes the socket: a datagram came.
    waker: Waker,
}

static SOCKS: SpinLock<KVec<Option<Udp>>> = SpinLock::new(KVec::new());

impl Udp {
    /// What it takes: (IPv4, IPv6).
    fn covers(&self) -> (bool, bool) {
        inet::covers(self.v6, self.ip6.v6only, self.local.ip)
    }

    /// Linux udp_disconnect(): the address and the port that connect(2)
    /// chose go with the peer; those of bind(2) stay.
    fn disconnect(&mut self) {
        self.peer = None;
        self.local.ip = self.bound.ip;
        if self.bound.port == 0 {
            self.local.port = 0;
        }
    }
}

/// A UDP socket of family `F`: its slot in SOCKS.
pub struct UdpSock<F> {
    slot: usize,
    family: PhantomData<F>,
}

pub fn create<F: Family>(net: &Net, waker: Waker) -> Result<UdpSock<F>> {
    let udp = Udp {
        net: net.id(),
        ip: DgramOpt::new(),
        ip6: Inet6Opt::new(),
        v6: F::V6,
        local: Endpoint::default(),
        bound: Endpoint::default(),
        peer: None,
        shutdown: 0,
        reuseaddr: false,
        rx: DgramQueue::new(),
        ino: 0,
        waker,
    };
    let slot = inet::slot_insert(&mut SOCKS.lock(), udp)?;
    Ok(UdpSock { slot, family: PhantomData })
}

/// Does a socket other than `me` hold `port` for traffic `cover` takes,
/// as SO_REUSEADDR sees it?
fn port_taken(t: &KVec<Option<Udp>>, net: NetId, me: usize, reuse: bool, cover: (bool, bool), port: u16) -> bool {
    t.iter().enumerate().any(|(i, o)| {
        i != me
            && o.as_ref().is_some_and(|o| {
                o.net == net && o.local.port == port && inet::overlap(cover, o.covers()) && !(reuse && o.reuseaddr)
            })
    })
}

/// Linux udp_lib_get_port(): `want`, or an ephemeral port for 0.
fn bind_locked(t: &mut KVec<Option<Udp>>, me: usize, ip: Ip, want: u16) -> Result {
    let Some(u) = t[me].as_ref() else {
        return Err(EINVAL);
    };
    if u.local.port != 0 {
        return Err(EINVAL);
    }
    let (net, reuse) = (u.net, u.reuseaddr);
    let cover = inet::covers(u.v6, u.ip6.v6only, ip);
    let port = if want != 0 {
        if port_taken(t, net, me, reuse, cover, want) {
            return Err(EADDRINUSE);
        }
        want
    } else {
        inet::pick_port(|p| port_taken(t, net, me, reuse, cover, p)).ok_or(EADDRINUSE)?
    };
    if let Some(u) = t[me].as_mut() {
        u.local = Endpoint { ip, port };
    }
    Ok(())
}

/// Linux inet_autobind(): a port for a socket that has none.
fn autobind_locked(t: &mut KVec<Option<Udp>>, me: usize) -> Result {
    let ip = t[me].as_ref().map_or(Ip::ANY, |u| u.local.ip);
    bind_locked(t, me, ip, 0)
}

impl<F: Family> UdpSock<F> {
    fn with<R>(&self, sock: &Socket, f: impl FnOnce(&mut KVec<Option<Udp>>, usize) -> R) -> R {
        let mut t = SOCKS.lock();
        if let Some(u) = t[self.slot].as_mut() {
            u.ino = sock.ino();
            u.reuseaddr = sock.reuseaddr();
        }
        f(&mut t, self.slot)
    }

    fn with_me<R>(&self, sock: &Socket, f: impl FnOnce(&mut Udp) -> R) -> R {
        self.with(sock, |t, me| f(t[me].as_mut().expect("a live UDP socket has its slot")))
    }
}

/// A datagram from `from` for `dst`:`dport` (Linux __udp4_lib_rcv(),
/// __udp6_lib_rcv()): to the socket connected to its source, else to one
/// bound to the port that takes its family. false when no socket has the
/// port.
pub fn deliver(net: &Net, from: Endpoint, dst: Ip, info: RxInfo, dport: u16, data: &[u8]) -> bool {
    let v4 = dst.is_v4mapped();
    let bcast = v4 && crate::ipv4::is_broadcast(net, dst.v4_addr());
    let mut t = SOCKS.lock();
    let mut any = None;
    let mut hit = None;
    for (i, u) in t.iter().enumerate() {
        let Some(u) = u else { continue };
        let (c4, c6) = u.covers();
        if u.net != net.id() || u.local.port != dport || !(if v4 { c4 } else { c6 }) {
            continue;
        }
        if !u.local.ip.is_any() && u.local.ip != dst && !bcast {
            continue;
        }
        match u.peer {
            Some(p) if p == from => {
                hit = Some(i);
                break;
            }
            Some(_) => {}
            None => any = any.or(Some(i)),
        }
    }
    let Some(i) = hit.or(any) else {
        return false;
    };
    let u = t[i].as_mut().expect("found above");
    if data.len() <= RX_PKT_MAX && u.rx.len() < RX_MAX {
        if let Ok(d) = Dgram::new(from, info, data) {
            if u.rx.push(d).is_ok() {
                let w = u.waker;
                drop(t);
                w.wake();
            }
        }
    }
    true
}

/// /proc/net/udp, udp6: the sockets with a port of AF_INET6 (`v6`) or
/// AF_INET.
pub fn walk(net: NetId, v6: bool, mut f: impl FnMut(&InetSnap) -> i32) -> i32 {
    for u in SOCKS.lock().iter().flatten().filter(|u| u.net == net && u.local.port != 0 && u.v6 == v6) {
        let snap = InetSnap {
            local: u.local,
            remote: u.peer.unwrap_or_default(),
            state: if u.peer.is_some() { ST_CONNECTED } else { ST_CLOSE },
            ino: u.ino,
        };
        let err = f(&snap);
        if err != 0 {
            return err;
        }
    }
    0
}

impl<F: Family> Proto for UdpSock<F> {
    type Name = F::Name;

    fn release(self) {
        SOCKS.lock()[self.slot] = None;
    }

    fn bind(&self, sock: &Socket, addr: &Addr<'_>) -> Result {
        let e = F::parse(addr)?;
        let v6only = self.with_me(sock, |u| u.ip6.v6only);
        let e = inet::bind_check(sock.net(), e, F::V6, v6only)?;
        self.with(sock, |t, me| {
            bind_locked(t, me, e.ip, e.port)?;
            t[me].as_mut().expect("a live UDP socket has its slot").bound = e;
            Ok(())
        })
    }

    fn connect(&self, sock: &Socket, addr: &Addr<'_>, _nonblock: bool) -> Result {
        if addr.family() == Some(AF_UNSPEC) {
            self.with_me(sock, Udp::disconnect);
            return Ok(());
        }
        let v6only = self.with_me(sock, |u| u.ip6.v6only);
        let a = F::parse_peer(addr, v6only, EAFNOSUPPORT)?;
        let peer = Endpoint { ip: inet::route_dst(a.ip, F::V6, v6only)?, port: a.port };
        let src = inet::source_for(sock.net(), peer.ip);
        self.with(sock, |t, me| {
            if t[me].as_ref().is_some_and(|u| u.local.port == 0) {
                // Linux: no free ephemeral port is EAGAIN here.
                autobind_locked(t, me).map_err(|_| EAGAIN)?;
            }
            let u = t[me].as_mut().expect("a live UDP socket has its slot");
            u.peer = Some(peer);
            if u.local.ip.is_any() {
                u.local.ip = src;
            }
            Ok(())
        })
    }

    fn getname(&self, sock: &Socket, peer: bool) -> Result<F::Name> {
        let (local, rem) = self.with_me(sock, |u| (u.local, u.peer));
        if peer { rem.map(F::name).ok_or(ENOTCONN) } else { Ok(F::name(local)) }
    }

    fn shutdown(&self, sock: &Socket, how: i32) -> Result {
        let r = self.with_me(sock, |u| {
            if u.peer.is_none() {
                return Err(ENOTCONN);
            }
            u.shutdown |= (how + 1) as u8 & SHUT_BOTH;
            Ok(())
        });
        sock.waker().wake();
        r
    }

    fn sendmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let v6only = self.with_me(sock, |u| u.ip6.v6only);
        // Linux udpv6_sendmsg(): AF_UNSPEC names nobody, an unknown family
        // is EINVAL.
        let named = match msg.name() {
            Some(a) if F::V6 && a.family() == Some(AF_UNSPEC) => None,
            Some(a) if F::V6 && a.family().is_some_and(|f| f != AF_INET && f != AF_INET6) => return Err(EINVAL),
            Some(a) => Some(F::parse_peer(&a, v6only, ENETUNREACH)?),
            None => None,
        };
        if named.is_some_and(|a| a.port == 0) {
            return Err(EINVAL);
        }
        let len = msg.len();
        if len > MSG_MAX {
            return Err(EMSGSIZE);
        }
        let mut buf = PacketBuf::zeroed(len)?;
        msg.read(buf.as_mut_slice())?;
        let (dst, sport, tx, oif, bound) = self.with(sock, |t, me| {
            let u = t[me].as_ref().expect("a live UDP socket has its slot");
            if u.shutdown & SHUT_SEND != 0 {
                return Err(EPIPE);
            }
            let dst = named.or(u.peer).ok_or(EDESTADDRREQ)?;
            if u.local.port == 0 {
                autobind_locked(t, me).map_err(|_| EAGAIN)?;
            }
            let u = t[me].as_ref().expect("a live UDP socket has its slot");
            let tx = if dst.ip.is_v4mapped() || !F::V6 { u.ip.tx() } else { u.ip6.tx() };
            Ok((dst, u.local.port, tx, u.ip6.oif(), u.local.ip))
        })?;
        let to = inet::route_dst(dst.ip, F::V6, v6only)?;
        let v6 = !to.is_v4mapped();
        let ctl = TxCtl::parse(sock.net(), msg, v6, tx, 0)?.or_oif(if v6 { oif } else { 0 });
        let (dev, src) = ctl.route(sock.net(), to, bound)?;
        crate::udp::send(dev.get(), src, to, sport, dst.port, buf.as_slice(), ctl.opt)?;
        Ok(len)
    }

    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        net::poll_devices();
        let peek = msg.peek();
        let (d, shut, ip, ip6) = self.with_me(sock, |u| {
            let d = if peek { u.rx.front().map(Dgram::try_clone) } else { u.rx.pop().map(Ok) };
            (d, u.shutdown & SHUT_RCV != 0, u.ip, u.ip6)
        });
        match d {
            Some(d) => {
                let d = d?;
                let n = inet::recv_dgram(&d, &F::name(d.from), msg)?;
                // Linux udpv6_recvmsg(): the ip(7) messages of an IPv4
                // datagram, then the ipv6(7) ones.
                if !F::V6 || d.info.dst.is_v4mapped() {
                    ip.put_cmsgs(&d, msg);
                }
                if F::V6 {
                    ip6.put_cmsgs(&d, msg);
                }
                Ok(n)
            }
            None if shut && !msg.dontwait() => Ok(0),
            None => Err(EAGAIN),
        }
    }

    fn poll(&self, sock: &Socket) -> u32 {
        net::poll_devices();
        let (ready, shut) = self.with_me(sock, |u| (!u.rx.is_empty(), u.shutdown));
        let mut mask = POLL_WRITABLE | if net::devices_polled() { POLL_BUSY_LOOP } else { 0 };
        if ready {
            mask |= POLL_READABLE;
        }
        if shut & SHUT_RCV != 0 {
            mask |= POLL_READABLE | POLLRDHUP;
        }
        if shut == SHUT_BOTH {
            mask |= POLLHUP;
        }
        mask
    }

    fn readable(&self, sock: &Socket) -> usize {
        self.with_me(sock, |u| u.rx.front().map_or(0, |d| d.bytes().len()))
    }

    fn setsockopt(&self, sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        let v6 = inet::ipv6_level(level, F::V6)?;
        self.with_me(sock, |u| if v6 { u.ip6.set(name, val, u.local.port != 0) } else { u.ip.set(level, name, val) })
    }

    fn getsockopt(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        let v6 = inet::ipv6_level(level, F::V6)?;
        if v6 && name == IPV6_MTU {
            // Linux do_ipv6_getsockopt(): the MTU of the connected route.
            let peer = self.with_me(sock, |u| u.peer).ok_or(ENOTCONN)?;
            let mtu = inet::path_mtu(sock.net(), peer.ip).ok_or(ENOTCONN)?;
            return inet::put_int(out, mtu as i32);
        }
        self.with_me(sock, |u| if v6 { u.ip6.get(name, out) } else { u.ip.get(level, name, out) })
    }
}
