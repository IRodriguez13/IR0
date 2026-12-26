// SPDX-License-Identifier: GPL-3.0-only
//! Raw IPv4 sockets (Linux net/ipv4/raw.c): a SOCK_RAW socket of protocol
//! P reads a copy of every packet of P this host gets, IP header first, and
//! sends P's payloads, or whole packets with IP_HDRINCL (always so for
//! IPPROTO_RAW).

use crate::errno::{Result, EADDRNOTAVAIL, EDESTADDRREQ, EINVAL, EMSGSIZE, ENETUNREACH, ENODEV, ENOPROTOOPT, ENOTCONN};
use crate::heap::KVec;
use crate::inet::{self, Dgram, DgramQueue, Endpoint, Family, Ip, RxInfo, V4};
use crate::net::{self, NetDev};
use crate::socket::{Addr, InetAddr, InetSnap, Msg, Proto, Socket, Waker, AF_UNSPEC, IPPROTO_IP, IPPROTO_RAW, IP_HDRINCL, IP_MULTICAST_IF, IP_TTL, POLL_BUSY_LOOP, POLL_READABLE, POLL_WRITABLE, SOL_SOCKET, SO_BINDTODEVICE};
use crate::sync::SpinLock;

/// Received messages a socket keeps before it drops new ones.
const RX_MAX: usize = 32;
/// The largest IP packet a raw socket sends or gets.
const PKT_MAX: usize = 1500;
const DEFAULT_TTL: u8 = 64;
const IFNAMSIZ: usize = 16;
/// /proc/net/raw states: Linux TCP_ESTABLISHED, TCP_CLOSE.
const ST_CONNECTED: u8 = 1;
const ST_CLOSE: u8 = 7;

struct Raw {
    /// The IP protocol it reads and sends.
    proto: u8,
    /// IP_HDRINCL: what it sends starts with the IP header.
    hdrincl: bool,
    bind_ip: u32,
    /// connect(2), or 0.
    peer_ip: u32,
    mcast_if: u32,
    ttl: u8,
    /// SO_BINDTODEVICE, or empty.
    bind_dev: [u8; IFNAMSIZ],
    rx: DgramQueue,
    ino: u64,
    /// What wakes the socket: a packet came.
    waker: Waker,
}

static SOCKS: SpinLock<KVec<Option<Raw>>> = SpinLock::new(KVec::new());

/// A raw socket: its slot in SOCKS.
pub struct RawSock {
    slot: usize,
}

/// A socket of `protocol` (inet lookup() keeps it within 1..=255).
pub fn create(protocol: i32, waker: Waker) -> Result<RawSock> {
    let raw = Raw {
        proto: protocol as u8,
        hdrincl: protocol == IPPROTO_RAW,
        bind_ip: 0,
        peer_ip: 0,
        mcast_if: 0,
        ttl: DEFAULT_TTL,
        bind_dev: [0; IFNAMSIZ],
        rx: DgramQueue::new(),
        ino: 0,
        waker,
    };
    let slot = inet::slot_insert(&mut SOCKS.lock(), raw)?;
    Ok(RawSock { slot })
}

impl RawSock {
    /// `f` on this socket's state, under the table lock.
    fn with<R>(&self, sock: &Socket, f: impl FnOnce(&mut Raw) -> R) -> R {
        let mut t = SOCKS.lock();
        let r = t[self.slot].as_mut().expect("a live raw socket has its slot");
        r.ino = sock.ino();
        f(r)
    }
}

/// A packet for this host arrived on `dev`: a copy to every raw socket of
/// its protocol that its addresses and device match (Linux
/// raw_v4_input()). Whether one took it.
pub fn deliver(dev: NetDev, pkt: &[u8], src: u32, dst: u32) -> bool {
    if pkt.len() < 20 || pkt.len() > PKT_MAX {
        return false;
    }
    let name = dev.name();
    let mut took = false;
    for r in SOCKS.lock().iter_mut().flatten() {
        if r.proto != pkt[9]
            || r.rx.len() >= RX_MAX
            || (r.bind_ip != 0 && r.bind_ip != dst)
            || (r.peer_ip != 0 && r.peer_ip != src)
            || (r.bind_dev[0] != 0 && r.bind_dev != name)
        {
            continue;
        }
        if let Ok(d) = Dgram::new(Endpoint { ip: Ip::v4(src), port: 0 }, RxInfo::new(dev, src, dst, pkt[1]), pkt) {
            if r.rx.push(d).is_ok() {
                took = true;
                // The table lock is a subsystem lock: a wake may nest.
                r.waker.wake();
            }
        }
    }
    took
}

/// /proc/net/raw.
pub fn walk(mut f: impl FnMut(&InetSnap) -> i32) -> i32 {
    for r in SOCKS.lock().iter().flatten() {
        let snap = InetSnap {
            local: Endpoint { ip: Ip::v4(r.bind_ip), port: u16::from(r.proto) },
            remote: Endpoint { ip: Ip::v4(r.peer_ip), port: 0 },
            state: if r.peer_ip != 0 { ST_CONNECTED } else { ST_CLOSE },
            ino: r.ino,
        };
        let err = f(&snap);
        if err != 0 {
            return err;
        }
    }
    0
}

fn bound_dev(name: &[u8; IFNAMSIZ]) -> Option<Result<NetDev>> {
    (name[0] != 0).then(|| net::dev_by_name(name).ok_or(ENODEV))
}

impl Proto for RawSock {
    type Name = InetAddr;

    fn release(self) {
        SOCKS.lock()[self.slot] = None;
    }

    fn bind(&self, sock: &Socket, addr: &Addr<'_>) -> Result {
        let a = addr.inet()?;
        if !crate::ipv4::is_local(a.addr) {
            return Err(EADDRNOTAVAIL);
        }
        self.with(sock, |r| r.bind_ip = a.addr);
        Ok(())
    }

    fn connect(&self, sock: &Socket, addr: &Addr<'_>, _nonblock: bool) -> Result {
        let peer = if addr.family() == Some(AF_UNSPEC) { 0 } else { addr.inet()?.addr };
        self.with(sock, |r| r.peer_ip = peer);
        Ok(())
    }

    fn getname(&self, sock: &Socket, peer: bool) -> Result<InetAddr> {
        let (bind, rem, proto) = self.with(sock, |r| (r.bind_ip, r.peer_ip, r.proto));
        match peer {
            true if rem == 0 => Err(ENOTCONN),
            true => Ok(InetAddr { addr: rem, port: 0 }),
            false => Ok(InetAddr { addr: bind, port: u16::from(proto) }),
        }
    }

    fn sendmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let (name, peer, ttl, proto, hdrincl) =
            self.with(sock, |r| (r.bind_dev, r.peer_ip, r.ttl, r.proto, r.hdrincl));
        let dst = match msg.dest::<InetAddr>()? {
            Some(a) => a.addr,
            None if peer != 0 => peer,
            None => return Err(EDESTADDRREQ),
        };
        let len = msg.len();
        if len > PKT_MAX {
            return Err(EMSGSIZE);
        }
        let dev = match bound_dev(&name) {
            Some(dev) => dev?,
            None => crate::ipv4::route(dst).ok_or(ENETUNREACH)?,
        };
        let mut buf = [0u8; PKT_MAX];
        msg.read(&mut buf[..len])?;
        if hdrincl {
            crate::ipv4::send_hdrincl(dev, dst, &mut buf[..len])?;
        } else {
            crate::ipv4::send(dev, dst, proto, &buf[..len], crate::ipv4::TxOpt { ttl, ..crate::ipv4::TxOpt::KERNEL })?;
        }
        Ok(len)
    }

    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        net::poll_devices();
        let peek = msg.peek();
        let d = self.with(sock, |r| {
            if peek {
                r.rx.front().map(Dgram::try_clone)
            } else {
                r.rx.pop().map(Ok)
            }
        });
        // The copy to the caller's memory is done without the lock.
        let d = d.ok_or(crate::errno::EAGAIN)??;
        inet::recv_dgram(&d, &V4::name(d.from), msg)
    }

    fn poll(&self, sock: &Socket) -> u32 {
        net::poll_devices();
        let ready = self.with(sock, |r| !r.rx.is_empty());
        let busy = if net::devices_polled() { POLL_BUSY_LOOP } else { 0 };
        busy | POLL_WRITABLE | if ready { POLL_READABLE } else { 0 }
    }

    fn setsockopt(&self, sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        if level == SOL_SOCKET && name == SO_BINDTODEVICE {
            let mut dev = [0u8; IFNAMSIZ];
            let n = val.len().min(IFNAMSIZ - 1);
            dev[..n].copy_from_slice(&val[..n]);
            if let Some(found) = bound_dev(&dev) {
                found?;
            }
            self.with(sock, |r| r.bind_dev = dev);
            return Ok(());
        }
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

    fn getsockopt(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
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
