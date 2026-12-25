// SPDX-License-Identifier: GPL-3.0-only
//! UDP sockets (Linux net/ipv4/udp.c, SOCK_DGRAM). What goes to this host
//! takes loopback, like any other traffic: net/udp.rs hands each datagram
//! for a port here.

use crate::errno::{Result, EADDRINUSE, EAGAIN, EDESTADDRREQ, EINVAL, EMSGSIZE, ENETUNREACH, ENOTCONN, EPIPE};
use crate::heap::KVec;
use crate::inet::{self, Dgram, DgramQueue, DgramOpt, RxInfo};
use crate::net;
use crate::socket::{Addr, InetAddr, InetSnap, Msg, Proto, Socket, Waker, AF_UNSPEC, POLLHUP, POLLRDHUP, POLL_BUSY_LOOP, POLL_READABLE, POLL_WRITABLE, SHUT_BOTH, SHUT_RCV, SHUT_SEND};
use crate::sync::SpinLock;

/// Datagrams a socket keeps before it drops new ones.
const RX_MAX: usize = 32;
/// The largest datagram: one Ethernet frame (IR0 does not reassemble).
const PKT_MAX: usize = 1472;
/// /proc/net/udp states: Linux TCP_ESTABLISHED, TCP_CLOSE.
const ST_CONNECTED: u8 = 1;
const ST_CLOSE: u8 = 7;

struct Udp {
    ip: DgramOpt,
    local: InetAddr,
    peer: Option<InetAddr>,
    shutdown: u8,
    reuseaddr: bool,
    rx: DgramQueue,
    ino: u64,
    /// What wakes the socket: a datagram came.
    waker: Waker,
}

static SOCKS: SpinLock<KVec<Option<Udp>>> = SpinLock::new(KVec::new());

/// A UDP socket: its slot in SOCKS.
pub struct UdpSock {
    slot: usize,
}

pub fn create(waker: Waker) -> Result<UdpSock> {
    let udp = Udp {
        ip: DgramOpt::new(),
        local: InetAddr::default(),
        peer: None,
        shutdown: 0,
        reuseaddr: false,
        rx: DgramQueue::new(),
        ino: 0,
        waker,
    };
    let slot = inet::slot_insert(&mut SOCKS.lock(), udp)?;
    Ok(UdpSock { slot })
}

/// Does a socket other than `me` hold `port`, as SO_REUSEADDR sees it?
fn port_taken(t: &KVec<Option<Udp>>, me: usize, reuse: bool, port: u16) -> bool {
    t.iter()
        .enumerate()
        .any(|(i, o)| i != me && o.as_ref().is_some_and(|o| o.local.port == port && !(reuse && o.reuseaddr)))
}

/// Linux udp_v4_get_port(): `want`, or an ephemeral port for 0.
fn bind_locked(t: &mut KVec<Option<Udp>>, me: usize, addr: u32, want: u16) -> Result {
    let reuse = t[me].as_ref().is_some_and(|u| u.reuseaddr);
    if t[me].as_ref().is_some_and(|u| u.local.port != 0) {
        return Err(EINVAL);
    }
    let port = if want != 0 {
        if port_taken(t, me, reuse, want) {
            return Err(EADDRINUSE);
        }
        want
    } else {
        inet::pick_port(|p| port_taken(t, me, reuse, p)).ok_or(EADDRINUSE)?
    };
    if let Some(u) = t[me].as_mut() {
        u.local = InetAddr { addr, port };
    }
    Ok(())
}

impl UdpSock {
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

/// A datagram for `dst`:`dport` (Linux __udp4_lib_rcv()): to the socket
/// connected to its source, else to one bound to the port. false when no
/// socket has the port.
pub fn deliver(src: u32, sport: u16, info: RxInfo, dport: u16, data: &[u8]) -> bool {
    let dst = info.dst;
    let from = InetAddr { addr: src, port: sport };
    let mut t = SOCKS.lock();
    let mut any = None;
    let mut hit = None;
    for (i, u) in t.iter().enumerate() {
        let Some(u) = u else { continue };
        if u.local.port != dport || (u.local.addr != 0 && u.local.addr != dst && !crate::ipv4::is_broadcast(dst)) {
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
    if data.len() <= PKT_MAX && u.rx.len() < RX_MAX {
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

/// /proc/net/udp: the sockets with a port.
pub fn walk(mut f: impl FnMut(&InetSnap) -> i32) -> i32 {
    for u in SOCKS.lock().iter().flatten().filter(|u| u.local.port != 0) {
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

impl Proto for UdpSock {
    type Name = InetAddr;

    fn release(self) {
        SOCKS.lock()[self.slot] = None;
    }

    fn bind(&self, sock: &Socket, addr: &Addr<'_>) -> Result {
        let a = inet::bind_check(addr.inet()?)?;
        self.with(sock, |t, me| bind_locked(t, me, a.addr, a.port))
    }

    fn connect(&self, sock: &Socket, addr: &Addr<'_>, _nonblock: bool) -> Result {
        if addr.family() == Some(AF_UNSPEC) {
            self.with_me(sock, |u| u.peer = None);
            return Ok(());
        }
        let a = addr.inet()?;
        let peer = InetAddr { addr: inet::route_dst(a.addr), port: a.port };
        let src = inet::source_for(peer.addr);
        self.with(sock, |t, me| {
            if t[me].as_ref().is_some_and(|u| u.local.port == 0) {
                // Linux: no free ephemeral port is EAGAIN here.
                bind_locked(t, me, 0, 0).map_err(|_| EAGAIN)?;
            }
            let u = t[me].as_mut().expect("a live UDP socket has its slot");
            u.peer = Some(peer);
            if u.local.addr == 0 {
                u.local.addr = src;
            }
            Ok(())
        })
    }

    fn getname(&self, sock: &Socket, peer: bool) -> Result<InetAddr> {
        let (local, rem) = self.with_me(sock, |u| (u.local, u.peer));
        if peer { rem.ok_or(ENOTCONN) } else { Ok(local) }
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
        let named = msg.dest::<InetAddr>()?;
        if named.is_some_and(|a| a.port == 0) {
            return Err(EINVAL);
        }
        let len = msg.len();
        if len > PKT_MAX {
            return Err(EMSGSIZE);
        }
        let mut buf = [0u8; PKT_MAX];
        msg.read(&mut buf[..len])?;
        let (dst, sport, tx) = self.with(sock, |t, me| {
            let u = t[me].as_ref().expect("a live UDP socket has its slot");
            if u.shutdown & SHUT_SEND != 0 {
                return Err(EPIPE);
            }
            let dst = named.or(u.peer).ok_or(EDESTADDRREQ)?;
            if u.local.port == 0 {
                bind_locked(t, me, 0, 0).map_err(|_| EAGAIN)?;
            }
            let u = t[me].as_ref().expect("a live UDP socket has its slot");
            Ok((dst, u.local.port, u.ip.tx()))
        })?;
        let to = inet::route_dst(dst.addr);
        let dev = crate::ipv4::route(to).ok_or(ENETUNREACH)?;
        crate::udp::send(dev, to, sport, dst.port, &buf[..len], tx)?;
        Ok(len)
    }

    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        net::poll_devices();
        let peek = msg.peek();
        let (d, shut, ip) = self.with_me(sock, |u| {
            let d = if peek { u.rx.front().map(Dgram::try_clone) } else { u.rx.pop().map(Ok) };
            (d, u.shutdown & SHUT_RCV != 0, u.ip)
        });
        match d {
            Some(d) => {
                let d = d?;
                let n = inet::recv_dgram(&d, msg)?;
                ip.put_cmsgs(&d, msg);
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
        self.with_me(sock, |u| u.ip.set(level, name, val))
    }

    fn getsockopt(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        self.with_me(sock, |u| u.ip.get(level, name, out))
    }
}
