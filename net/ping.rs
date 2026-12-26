// SPDX-License-Identifier: GPL-3.0-only
//! Ping sockets (Linux net/ipv4/ping.c, net/ipv6/ping.c): SOCK_DGRAM of
//! IPPROTO_ICMP or IPPROTO_ICMPV6, which send echo requests and read the
//! echo replies to them without CAP_NET_RAW. Who may make one is
//! net.ipv4.ping_group_range. A socket's port is the identifier of its
//! requests; both families share one table of them, as Linux ping_table.

use core::fmt::Write;
use core::marker::PhantomData;

use crate::errno::{Result, EACCES, EADDRINUSE, EADDRNOTAVAIL, EAFNOSUPPORT, EAGAIN, EDESTADDRREQ, EINVAL, EMSGSIZE, ENOTCONN};
use crate::heap::KVec;
use crate::inet::{self, Dgram, DgramOpt, DgramQueue, Endpoint, Family, Inet6Opt, Ip, RxInfo, TxCtl};
use crate::net::{self, Net, NetId, PacketBuf};
use crate::socket::{self, Addr, Msg, Proto, Socket, Waker, AF_UNSPEC, POLL_BUSY_LOOP, POLL_READABLE, POLL_WRITABLE};
use crate::sync::SpinLock;
use crate::text::Text;

/// Replies a socket keeps before it drops new ones.
const RX_MAX: usize = 32;
const HDR_LEN: usize = 8;
/// Linux ping_common_sendmsg(): the largest message.
const MSG_MAX: usize = 0xffff;
const ICMP_ECHO: u8 = 8;
pub const ICMPV6_ECHO_REQUEST: u8 = 128;
pub const ICMPV6_ECHO_REPLY: u8 = 129;
/// Linux GID_T_MAX: the largest group the range takes.
const GID_MAX: u64 = u32::MAX as u64 - 1;

struct Ping {
    net: NetId,
    /// AF_INET6.
    v6: bool,
    /// The bound address and identifier (0: none yet).
    local: Endpoint,
    /// connect(2).
    peer: Option<Ip>,
    ip: DgramOpt,
    ip6: Inet6Opt,
    reuse: bool,
    rx: DgramQueue,
    ino: u64,
    /// What wakes the socket: a reply came.
    waker: Waker,
}

struct Table {
    socks: KVec<Option<Ping>>,
    /// Linux ping_port_rover: the identifier picked last.
    rover: u16,
}

static SOCKS: SpinLock<Table> = SpinLock::new(Table { socks: KVec::new(), rover: 0 });

/// A ping socket of family `F`: its slot in SOCKS.
pub struct PingSock<F> {
    slot: usize,
    family: PhantomData<F>,
}

/// /proc/sys/net/ipv4/ping_group_range (Linux proc_doulongvec_minmax()).
pub fn group_range_show(net: &Net, out: &mut Text<'_>) -> Result {
    let (low, high) = *net.ping_range.lock();
    write!(out, "{low}\t{high}\n").map_err(|_| EINVAL)
}

/// Linux ipv4_ping_group_range(): one or two groups up to GID_T_MAX, the
/// second kept when only the first comes; a range that ends below its
/// start is "1 0" again.
pub fn group_range_store(net: &Net, text: &[u8]) -> Result {
    let mut range = *net.ping_range.lock();
    let mut n = 0;
    for word in text.split(|b| b.is_ascii_whitespace()).filter(|w| !w.is_empty()) {
        if n == 2 {
            return Err(EINVAL);
        }
        let mut v: u64 = 0;
        for &b in word {
            if !b.is_ascii_digit() {
                return Err(EINVAL);
            }
            v = v * 10 + u64::from(b - b'0');
            if v > GID_MAX {
                return Err(EINVAL);
            }
        }
        if n == 0 {
            range.0 = v as u32;
        } else {
            range.1 = v as u32;
        }
        n += 1;
    }
    if n == 0 {
        return Err(EINVAL);
    }
    if range.1 < range.0 {
        range = (1, 0);
    }
    *net.ping_range.lock() = range;
    Ok(())
}

/// Linux ping_init_sock(): only for a task whose effective or
/// supplementary group is in the range; AF_INET6 ones are IPV6_V6ONLY.
pub fn create<F: Family>(net: &Net, waker: Waker) -> Result<PingSock<F>> {
    let (low, high) = *net.ping_range.lock();
    if !socket::current_in_groups(low, high) {
        return Err(EACCES);
    }
    let mut ip6 = Inet6Opt::new();
    ip6.v6only = F::V6;
    let ping = Ping {
        net: net.id(),
        v6: F::V6,
        local: Endpoint::default(),
        peer: None,
        ip: DgramOpt::new(),
        ip6,
        reuse: false,
        rx: DgramQueue::new(),
        ino: 0,
        waker,
    };
    let slot = inet::slot_insert(&mut SOCKS.lock().socks, ping)?;
    Ok(PingSock { slot, family: PhantomData })
}

/// Linux ping_get_port(): `want`, unless a socket of either family holds
/// it without SO_REUSEADDR on both; for 0 the next free one after the
/// last picked.
fn get_port(t: &mut Table, me: usize, want: u16) -> Result {
    let Some((net, reuse)) = t.socks[me].as_ref().map(|p| (p.net, p.reuse)) else {
        return Err(EINVAL);
    };
    let taken = |t: &Table, id: u16, shared: bool| {
        t.socks.iter().enumerate().any(|(i, o)| {
            i != me && o.as_ref().is_some_and(|o| o.net == net && o.local.port == id && !(shared && reuse && o.reuse))
        })
    };
    let id = if want != 0 {
        if taken(t, want, true) {
            return Err(EADDRINUSE);
        }
        want
    } else {
        let mut id = t.rover;
        let mut found = None;
        for _ in 0..=u16::MAX {
            id = id.wrapping_add(1);
            if id != 0 && !taken(t, id, false) {
                found = Some(id);
                break;
            }
        }
        let id = found.ok_or(EAGAIN)?;
        t.rover = id;
        id
    };
    if let Some(p) = t.socks[me].as_mut() {
        p.local.port = id;
    }
    Ok(())
}

impl<F: Family> PingSock<F> {
    fn with<R>(&self, sock: &Socket, f: impl FnOnce(&mut Table, usize) -> R) -> R {
        let mut t = SOCKS.lock();
        if let Some(p) = t.socks[self.slot].as_mut() {
            p.ino = sock.ino();
            p.reuse = sock.reuseaddr();
        }
        f(&mut t, self.slot)
    }

    fn with_me<R>(&self, sock: &Socket, f: impl FnOnce(&mut Ping) -> R) -> R {
        self.with(sock, |t, me| f(t.socks[me].as_mut().expect("a live ping socket has its slot")))
    }

    /// Linux inet_autobind(): an identifier before the first send or
    /// connect.
    fn autobind(&self, sock: &Socket) -> Result<u16> {
        self.with(sock, |t, me| {
            if t.socks[me].as_ref().is_some_and(|p| p.local.port == 0) {
                get_port(t, me, 0)?;
            }
            Ok(t.socks[me].as_ref().map_or(0, |p| p.local.port))
        })
    }
}

/// The identifier of an echo reply.
fn echo_id(msg: &[u8]) -> u16 {
    u16::from_be_bytes([msg[4], msg[5]])
}

/// Linux ping_rcv(): an echo reply `msg` from `from` to `dst` goes to the
/// socket of its family whose identifier it carries, if its bound address
/// takes `dst`. Whether one took it.
pub fn deliver(net: &Net, from: Ip, dst: Ip, info: RxInfo, msg: &[u8]) -> bool {
    if msg.len() < HDR_LEN {
        return false;
    }
    let v6 = !dst.is_v4mapped();
    let id = echo_id(msg);
    let mut t = SOCKS.lock();
    let Some(p) = t.socks.iter_mut().flatten().find(|p| {
        p.net == net.id() && p.v6 == v6 && p.local.port == id && (p.local.ip.is_any() || p.local.ip == dst)
    }) else {
        return false;
    };
    if p.rx.len() < RX_MAX {
        if let Ok(d) = Dgram::new(Endpoint { ip: from, port: 0 }, info, msg) {
            if p.rx.push(d).is_ok() {
                let w = p.waker;
                drop(t);
                w.wake();
            }
        }
    }
    true
}

impl<F: Family> Proto for PingSock<F> {
    type Name = F::Name;

    fn release(self) {
        SOCKS.lock().socks[self.slot] = None;
    }

    /// Linux ping_bind(): an address of this host, or any; its port is
    /// the identifier, which needs no privilege.
    fn bind(&self, sock: &Socket, addr: &Addr<'_>) -> Result {
        let e = F::parse(addr)?;
        let local = if F::V6 {
            !e.ip.is_v4mapped() && crate::ipv6::is_local(sock.net(), e.ip)
        } else {
            e.ip.is_any() || crate::ipv4::is_local(sock.net(), e.ip.v4_addr())
        };
        if !local {
            return Err(EADDRNOTAVAIL);
        }
        self.with(sock, |t, me| {
            if t.socks[me].as_ref().is_some_and(|p| p.local.port != 0) {
                return Err(EINVAL);
            }
            get_port(t, me, e.port)?;
            if let Some(p) = t.socks[me].as_mut() {
                p.local.ip = e.ip;
            }
            Ok(())
        })
    }

    fn connect(&self, sock: &Socket, addr: &Addr<'_>, _nonblock: bool) -> Result {
        if addr.family() == Some(AF_UNSPEC) {
            self.with_me(sock, |p| p.peer = None);
            return Ok(());
        }
        let a = F::parse_peer(addr, true, EAFNOSUPPORT)?;
        let peer = inet::route_dst(a.ip, F::V6, true)?;
        self.autobind(sock).map_err(|_| EAGAIN)?;
        self.with_me(sock, |p| p.peer = Some(peer));
        Ok(())
    }

    fn getname(&self, sock: &Socket, peer: bool) -> Result<F::Name> {
        let (local, rem) = self.with_me(sock, |p| (p.local, p.peer));
        if peer {
            rem.map(|ip| F::name(Endpoint { ip, port: 0 })).ok_or(ENOTCONN)
        } else {
            Ok(F::name(local))
        }
    }

    /// Linux ping_v4_sendmsg(), ping_v6_sendmsg(): an echo request of at
    /// most 64 KiB, header included, to an address of the family; the
    /// kernel puts in the identifier and the checksum.
    fn sendmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let len = msg.len();
        if len > MSG_MAX {
            return Err(EMSGSIZE);
        }
        if len < HDR_LEN {
            return Err(EINVAL);
        }
        let mut pkt = PacketBuf::zeroed(len)?;
        let b = pkt.as_mut_slice();
        msg.read(b)?;
        let echo = if F::V6 { ICMPV6_ECHO_REQUEST } else { ICMP_ECHO };
        if b[0] != echo || b[1] != 0 {
            return Err(EINVAL);
        }
        let named = match msg.name() {
            Some(a) => {
                let e = F::parse(&a)?;
                if F::V6 && e.ip.is_v4mapped() {
                    return Err(EINVAL);
                }
                Some(e.ip)
            }
            None => None,
        };
        let id = self.autobind(sock)?;
        let (peer, local, tx, oif) =
            self.with_me(sock, |p| (p.peer, p.local.ip, if F::V6 { p.ip6.tx() } else { p.ip.tx() }, p.ip6.oif()));
        let dst = named.or(peer).ok_or(EDESTADDRREQ)?;
        let dst = inet::route_dst(dst, F::V6, true)?;
        let ctl = TxCtl::parse(sock.net(), msg, F::V6, tx, 0)?.or_oif(oif);
        let (dev, src) = ctl.route(sock.net(), dst, local)?;
        b[2..4].fill(0);
        b[4..6].copy_from_slice(&id.to_be_bytes());
        let sum = if F::V6 {
            crate::ipv6::l4_checksum(crate::icmpv6::NEXTHDR_ICMP, b, &src, &dst)
        } else {
            crate::ipv4::checksum(b)
        };
        b[2..4].copy_from_slice(&sum.to_be_bytes());
        let proto = if F::V6 { crate::icmpv6::NEXTHDR_ICMP } else { crate::icmp::IPPROTO_ICMP };
        inet::send(dev.get(), src, dst, proto, pkt.as_slice(), ctl.opt)?;
        Ok(len)
    }

    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        net::poll_devices();
        let peek = msg.peek();
        let (d, ip, ip6) = self.with_me(sock, |p| {
            let d = if peek { p.rx.front().map(Dgram::try_clone) } else { p.rx.pop().map(Ok) };
            (d, p.ip, p.ip6)
        });
        let d = d.ok_or(EAGAIN)??;
        let n = inet::recv_dgram(&d, &F::name(d.from), msg)?;
        if F::V6 {
            ip6.put_cmsgs(&d, msg);
        } else {
            ip.put_cmsgs(&d, msg);
        }
        Ok(n)
    }

    fn poll(&self, sock: &Socket) -> u32 {
        net::poll_devices();
        let ready = self.with_me(sock, |p| !p.rx.is_empty());
        let busy = if net::devices_polled() { POLL_BUSY_LOOP } else { 0 };
        busy | POLL_WRITABLE | if ready { POLL_READABLE } else { 0 }
    }

    fn readable(&self, sock: &Socket) -> usize {
        self.with_me(sock, |p| p.rx.front().map_or(0, |d| d.bytes().len()))
    }

    fn setsockopt(&self, sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        let v6 = inet::ipv6_level(level, F::V6)?;
        self.with_me(sock, |p| if v6 { p.ip6.set(name, val, p.local.port != 0) } else { p.ip.set(level, name, val) })
    }

    fn getsockopt(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        let v6 = inet::ipv6_level(level, F::V6)?;
        self.with_me(sock, |p| if v6 { p.ip6.get(name, out) } else { p.ip.get(level, name, out) })
    }
}
