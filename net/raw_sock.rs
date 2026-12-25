// SPDX-License-Identifier: GPL-3.0-only
//! Raw ICMP sockets (Linux net/ipv4/raw.c, SOCK_RAW + IPPROTO_ICMP): a
//! socket sends ICMP messages and reads every one this host gets, IP header
//! first.

use crate::errno::{Result, EADDRNOTAVAIL, EDESTADDRREQ, EINVAL, EMSGSIZE, ENETUNREACH, ENODEV, ENOPROTOOPT, ENOTCONN};
use crate::heap::KVec;
use crate::inet::{self, Dgram, DgramQueue};
use crate::net::{self, NetDev};
use crate::socket::{Addr, InetAddr, InetSnap, Msg, Proto, Socket, AF_UNSPEC, IPPROTO_ICMP, IPPROTO_IP, IP_MULTICAST_IF, IP_TTL, POLL_BUSY_LOOP, POLL_READABLE, POLL_WRITABLE, SOL_SOCKET, SO_BINDTODEVICE};
use crate::sync::SpinLock;

/// Received messages a socket keeps before it drops new ones.
const RX_MAX: usize = 32;
/// The largest IP packet a raw socket sends or gets.
const PKT_MAX: usize = 1500;
const IP_HDR: usize = 20;
const DEFAULT_TTL: u8 = 64;
const IFNAMSIZ: usize = 16;
/// /proc/net/raw states: Linux TCP_ESTABLISHED, TCP_CLOSE.
const ST_CONNECTED: u8 = 1;
const ST_CLOSE: u8 = 7;

struct Raw {
    bind_ip: u32,
    /// connect(2), or 0.
    peer_ip: u32,
    mcast_if: u32,
    ttl: u8,
    /// SO_BINDTODEVICE, or empty.
    bind_dev: [u8; IFNAMSIZ],
    rx: DgramQueue,
    ino: u64,
}

static SOCKS: SpinLock<KVec<Option<Raw>>> = SpinLock::new(KVec::new());

/// A raw socket: its slot in SOCKS.
pub struct RawSock {
    slot: usize,
}

pub fn create() -> Result<RawSock> {
    let raw = Raw {
        bind_ip: 0,
        peer_ip: 0,
        mcast_if: 0,
        ttl: DEFAULT_TTL,
        bind_dev: [0; IFNAMSIZ],
        rx: DgramQueue::new(),
        ino: 0,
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

/// An ICMP message for this host: a copy, IP header first, to every raw
/// socket it matches (Linux raw_v4_input()).
pub fn deliver(src: u32, dst: u32, ttl: u8, icmp: &[u8]) {
    let total = IP_HDR + icmp.len();
    if total > PKT_MAX {
        return;
    }
    let mut ip = [0u8; IP_HDR];
    ip[0] = 0x45;
    ip[2..4].copy_from_slice(&(total as u16).to_be_bytes());
    ip[8] = ttl;
    ip[9] = IPPROTO_ICMP as u8;
    ip[12..16].copy_from_slice(&src.to_ne_bytes());
    ip[16..20].copy_from_slice(&dst.to_ne_bytes());
    let sum = crate::ipv4::checksum(&ip);
    ip[10..12].copy_from_slice(&sum.to_be_bytes());
    let mut woke = false;
    for r in SOCKS.lock().iter_mut().flatten() {
        if r.rx.len() >= RX_MAX || (r.bind_ip != 0 && r.bind_ip != dst) || (r.peer_ip != 0 && r.peer_ip != src) {
            continue;
        }
        if let Ok(d) = Dgram::new2(InetAddr { addr: src, port: 0 }, &ip, icmp) {
            woke |= r.rx.push(d).is_ok();
        }
    }
    if woke {
        crate::poll::wake();
    }
}

/// /proc/net/raw.
pub fn walk(mut f: impl FnMut(&InetSnap) -> i32) -> i32 {
    for r in SOCKS.lock().iter().flatten() {
        let snap = InetSnap {
            local: InetAddr { addr: r.bind_ip, port: IPPROTO_ICMP as u16 },
            remote: InetAddr { addr: r.peer_ip, port: 0 },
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
        if !inet::addr_local(a.addr) {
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
        let (bind, rem) = self.with(sock, |r| (r.bind_ip, r.peer_ip));
        match peer {
            true if rem == 0 => Err(ENOTCONN),
            true => Ok(InetAddr { addr: rem, port: 0 }),
            false => Ok(InetAddr { addr: bind, port: IPPROTO_ICMP as u16 }),
        }
    }

    fn sendmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let (name, peer, ttl) = self.with(sock, |r| (r.bind_dev, r.peer_ip, r.ttl));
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
        crate::ipv4::send(dev, dst, IPPROTO_ICMP as u8, &buf[..len], ttl)?;
        Ok(len)
    }

    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        net::poll_devices();
        let peek = msg.peek();
        let d = self.with(sock, |r| {
            if peek {
                r.rx.front().map(|d| Dgram::new(d.from, d.bytes()))
            } else {
                r.rx.pop().map(Ok)
            }
        });
        // The copy to the caller's memory is done without the lock.
        let d = d.ok_or(crate::errno::EAGAIN)??;
        inet::recv_dgram(&d, msg)
    }

    fn poll(&self, sock: &Socket) -> u32 {
        net::poll_devices();
        let ready = self.with(sock, |r| !r.rx.is_empty());
        POLL_BUSY_LOOP | POLL_WRITABLE | if ready { POLL_READABLE } else { 0 }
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
        if level != IPPROTO_IP || name != IP_TTL {
            return Err(ENOPROTOOPT);
        }
        let ttl = self.with(sock, |r| r.ttl);
        inet::put_int(out, i32::from(ttl))
    }
}
