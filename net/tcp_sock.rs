// SPDX-License-Identifier: GPL-3.0-only
//! TCP sockets (Linux net/ipv4/af_inet.c inet_stream_ops + tcp.c,
//! net/ipv6/af_inet6.c inet6_stream_ops) of both families: a socket drives
//! one net/tcp.rs connection. Traffic to this host is real TCP over
//! loopback, as on Linux.

use core::marker::PhantomData;

use crate::errno::{Errno, Result, EADDRINUSE, EADDRNOTAVAIL, EAGAIN, EALREADY, ECONNREFUSED, EINPROGRESS, EINVAL, EISCONN, ENOBUFS, ENOPROTOOPT, ENOTCONN, EPIPE};
use crate::heap::KVec;
use crate::inet::{self, Endpoint, Family, Inet6Opt, InetOpt, Ip};
use crate::net::{self, Net, NetId, PacketBuf};
use crate::socket::{self, Addr, InetSnap, Msg, Proto, Socket, Waker, IPPROTO_TCP, POLLERR, POLLHUP, POLLRDHUP, POLL_BUSY_LOOP, POLL_READABLE, POLL_WRITABLE, SHUT_BOTH, SHUT_RCV, SHUT_SEND};
use crate::sync::Mutex;
use crate::tcp::{self, Keep};

/// What one sendmsg() hands the connection at most.
const SEND_STEP: usize = 32768;
/// recvmsg() takes this many slices of the receive queue at a time.
const RECV_PARTS: usize = 16;
/// Linux net.core.somaxconn.
const SOMAXCONN: u32 = 4096;

// Linux uapi/linux/tcp.h
const TCP_NODELAY: i32 = 1;
const TCP_MAXSEG: i32 = 2;
const TCP_KEEPIDLE: i32 = 4;
const TCP_KEEPINTVL: i32 = 5;
const TCP_KEEPCNT: i32 = 6;
const TCP_QUICKACK: i32 = 12;
const TCP_USER_TIMEOUT: i32 = 18;
/// Linux include/net/tcp.h: the keepalive bounds and defaults.
const MAX_TCP_KEEPIDLE: i32 = 32767;
const MAX_TCP_KEEPINTVL: i32 = 32767;
const MAX_TCP_KEEPCNT: i32 = 127;
/// Linux TCP_MSS_DEFAULT: the MSS before a connection has one.
const TCP_MSS_DEFAULT: i32 = 536;

/// tcp(7) options as getsockopt() reports them. IR0 sends a segment as
/// soon as the window allows it (no Nagle), which is what TCP_NODELAY
/// asks for; it acks every segment it reads (TCP_QUICKACK).
#[derive(Clone, Copy)]
struct TcpOpt {
    nodelay: bool,
    quickack: bool,
    /// The bounds of set() fit.
    keep: Keep,
    /// SO_KEEPALIVE.
    keepalive: bool,
    /// In ms, or 0.
    user_timeout: i32,
}

impl TcpOpt {
    const fn new() -> Self {
        Self {
            nodelay: false,
            quickack: true,
            keep: Keep { idle: 0, interval: 0, count: 0 },
            keepalive: false,
            user_timeout: 0,
        }
    }

    /// What the connection has to know of them.
    fn keep(&self) -> Option<Keep> {
        self.keepalive.then_some(self.keep)
    }

    /// Connection `id` has them from now on.
    fn apply(&self, id: i32) {
        tcp::set_keepalive(id, self.keep());
        tcp::set_user_timeout(id, self.user_timeout as u32);
    }

    /// Linux do_tcp_setsockopt(). TCP_MAXSEG is not set yet: ENOPROTOOPT.
    fn set(&mut self, name: i32, val: &[u8]) -> Result {
        let v = inet::opt_int(val)?;
        let bounded = |max: i32| if (1..=max).contains(&v) { Ok(v) } else { Err(EINVAL) };
        match name {
            TCP_NODELAY => self.nodelay = v != 0,
            TCP_QUICKACK => self.quickack = v != 0,
            TCP_KEEPIDLE => self.keep.idle = bounded(MAX_TCP_KEEPIDLE)? as u32,
            TCP_KEEPINTVL => self.keep.interval = bounded(MAX_TCP_KEEPINTVL)? as u32,
            TCP_KEEPCNT => self.keep.count = bounded(MAX_TCP_KEEPCNT)? as u8,
            TCP_USER_TIMEOUT if v < 0 => return Err(EINVAL),
            TCP_USER_TIMEOUT => self.user_timeout = v,
            _ => return Err(ENOPROTOOPT),
        }
        Ok(())
    }

    /// Linux do_tcp_getsockopt(); `mss` is the connection's, if any.
    fn get(&self, net: &Net, name: i32, mss: Option<u32>, out: &mut [u8]) -> Result<usize> {
        let keep = self.keep.or(net.tcp.lock().keep);
        let v = match name {
            TCP_NODELAY => i32::from(self.nodelay),
            TCP_QUICKACK => i32::from(self.quickack),
            TCP_KEEPIDLE => keep.idle as i32,
            TCP_KEEPINTVL => keep.interval as i32,
            TCP_KEEPCNT => keep.count.into(),
            TCP_USER_TIMEOUT => self.user_timeout,
            TCP_MAXSEG => mss.map_or(TCP_MSS_DEFAULT, |m| i32::try_from(m).unwrap_or(i32::MAX)),
            _ => return Err(ENOPROTOOPT),
        };
        inet::put_int(out, v)
    }
}

/// The socket's side of the connection (Linux include/net/tcp_states.h).
#[derive(Clone, Copy, PartialEq, Eq)]
enum St {
    Established = 1,
    SynSent = 2,
    Close = 7,
    Listen = 10,
}

struct Tcp {
    net: NetId,
    ip: InetOpt,
    ip6: Inet6Opt,
    /// AF_INET6.
    v6: bool,
    tcp: TcpOpt,
    state: St,
    local: Endpoint,
    remote: Endpoint,
    shutdown: u8,
    /// What connect() learnt, for SO_ERROR or the next call.
    error: Option<Errno>,
    /// The net/tcp.rs connection.
    conn: Option<i32>,
    /// Its net/tcp.rs listener's id, while it listens.
    lid: u16,
    reuseaddr: bool,
    ino: u64,
    /// What wakes the socket; its connection and listener keep a copy.
    waker: Waker,
}

impl Tcp {
    const fn new(net: NetId, v6: bool, waker: Waker) -> Self {
        Self {
            net,
            ip: InetOpt { recverr: false },
            ip6: Inet6Opt::new(),
            v6,
            tcp: TcpOpt::new(),
            state: St::Close,
            local: Endpoint { ip: Ip::ANY, port: 0 },
            remote: Endpoint { ip: Ip::ANY, port: 0 },
            shutdown: 0,
            error: None,
            conn: None,
            lid: 0,
            reuseaddr: false,
            ino: 0,
            waker,
        }
    }

    /// What it takes: (IPv4, IPv6).
    fn covers(&self) -> (bool, bool) {
        inet::covers(self.v6, self.ip6.v6only, self.local.ip)
    }

    /// A connect() in progress: established, or failed.
    fn progress(&mut self) {
        let Some(id) = self.conn.filter(|_| self.state == St::SynSent) else {
            return;
        };
        let m = tcp::poll(id);
        if m & tcp::POLL_CONNECTING != 0 {
            return;
        }
        if m & tcp::POLL_ESTABLISHED != 0 {
            self.state = St::Established;
            return;
        }
        self.error = Some(tcp::take_error(id).unwrap_or(ECONNREFUSED));
        tcp::close(id);
        self.conn = None;
        self.state = St::Close;
    }
}

/// The sockets. A mutex, as connect() and accept() call into the
/// connection table and the loopback path while holding it.
static SOCKS: Mutex<KVec<Option<Tcp>>> = Mutex::new(KVec::new());

/// A TCP socket of family `F`: its slot in SOCKS.
pub struct TcpSock<F> {
    slot: usize,
    family: PhantomData<F>,
}

pub fn create<F: Family>(net: &Net, waker: Waker) -> Result<TcpSock<F>> {
    let slot = inet::slot_insert(&mut SOCKS.lock(), Tcp::new(net.id(), F::V6, waker))?;
    Ok(TcpSock { slot, family: PhantomData })
}

type Table = KVec<Option<Tcp>>;

/// Linux inet_csk_bind_conflict(): another socket on `port` that takes
/// traffic `cover` takes, unless both allow SO_REUSEADDR and the other
/// does not listen.
fn port_taken(t: &Table, net: NetId, me: usize, reuse: bool, cover: (bool, bool), port: u16) -> bool {
    t.iter().enumerate().any(|(i, o)| {
        i != me
            && o.as_ref().is_some_and(|o| {
                o.net == net
                    && o.local.port == port
                    && inet::overlap(cover, o.covers())
                    && !(reuse && o.reuseaddr && o.state != St::Listen)
            })
    })
}

fn pick_for(t: &Table, net: NetId, me: usize, reuse: bool, cover: (bool, bool)) -> Result<u16> {
    inet::pick_port(|p| port_taken(t, net, me, reuse, cover, p)).ok_or(EADDRNOTAVAIL)
}

fn pick(t: &Table, net: NetId, me: usize) -> Result<u16> {
    let (reuse, cover) = t[me].as_ref().map_or((false, (true, true)), |s| (s.reuseaddr, s.covers()));
    pick_for(t, net, me, reuse, cover)
}

impl<F: Family> TcpSock<F> {
    fn with<R>(&self, sock: &Socket, f: impl FnOnce(&mut Table, usize) -> R) -> R {
        let mut t = SOCKS.lock();
        if let Some(s) = t[self.slot].as_mut() {
            s.ino = sock.ino();
            s.reuseaddr = sock.reuseaddr();
            s.progress();
        }
        f(&mut t, self.slot)
    }

    fn with_me<R>(&self, sock: &Socket, f: impl FnOnce(&mut Tcp) -> R) -> R {
        self.with(sock, |t, me| f(t[me].as_mut().expect("a live TCP socket has its slot")))
    }

    /// Linux inet_wait_for_connect().
    fn wait_connected(&self, sock: &Socket) -> Result {
        socket::wait(sock, sock.send_deadline(), |busy| {
            // A card without an interrupt line is polled.
            *busy = net::poll_devices();
            self.with_me(sock, |s| s.state != St::SynSent)
        })?;
        self.with_me(sock, |s| match s.state {
            St::Established => Ok(()),
            _ => Err(s.error.take().unwrap_or(ECONNREFUSED)),
        })
    }
}

/// /proc/net/tcp, tcp6: the sockets with a port of AF_INET6 (`v6`) or
/// AF_INET.
pub fn walk(net: NetId, v6: bool, mut f: impl FnMut(&InetSnap) -> i32) -> i32 {
    for s in SOCKS.lock().iter().flatten().filter(|s| s.net == net && s.local.port != 0 && s.v6 == v6) {
        let state = match (s.state, s.conn) {
            (St::Established, Some(id)) => tcp::info(id).map_or(St::Close as u8, |i| i.4),
            (st, _) => st as u8,
        };
        let err = f(&InetSnap { local: s.local, remote: s.remote, state, ino: s.ino });
        if err != 0 {
            return err;
        }
    }
    0
}

impl<F: Family> Proto for TcpSock<F> {
    type Name = F::Name;

    fn release(self) {
        let s = SOCKS.lock()[self.slot].take();
        if let Some(s) = s {
            if s.state == St::Listen {
                tcp::unlisten(s.lid);
            }
            if let Some(id) = s.conn {
                tcp::close(id);
            }
        }
    }

    fn bind(&self, sock: &Socket, addr: &Addr<'_>) -> Result {
        let a = F::parse(addr)?;
        let v6only = self.with_me(sock, |s| s.ip6.v6only);
        let a = inet::bind_check(sock.net(), a, F::V6, v6only)?;
        self.with(sock, |t, me| {
            let s = t[me].as_ref().expect("a live TCP socket has its slot");
            if s.state != St::Close || s.local.port != 0 {
                return Err(EINVAL);
            }
            let (reuse, cover) = (s.reuseaddr, inet::covers(s.v6, s.ip6.v6only, a.ip));
            let port = match a.port {
                0 => pick_for(t, sock.net().id(), me, reuse, cover).map_err(|_| EADDRINUSE)?,
                p if port_taken(t, sock.net().id(), me, reuse, cover, p) => return Err(EADDRINUSE),
                p => p,
            };
            if let Some(s) = t[me].as_mut() {
                s.local = Endpoint { ip: a.ip, port };
            }
            Ok(())
        })
    }

    fn connect(&self, sock: &Socket, addr: &Addr<'_>, nonblock: bool) -> Result {
        let a = F::parse(addr)?;
        let v6only = self.with_me(sock, |s| s.ip6.v6only);
        let dst = inet::route_dst(a.ip, F::V6, v6only)?;
        self.with(sock, |t, me| {
            let s = t[me].as_mut().expect("a live TCP socket has its slot");
            if let Some(e) = s.error.take() {
                return Err(e);
            }
            match s.state {
                St::SynSent => return Err(EALREADY),
                St::Close => {}
                _ => return Err(EISCONN),
            }
            if s.local.port == 0 {
                let port = pick(t, sock.net().id(), me)?;
                if let Some(s) = t[me].as_mut() {
                    s.local.port = port;
                }
            }
            let s = t[me].as_mut().expect("a live TCP socket has its slot");
            let id = tcp::connect(sock.net(), dst, a.port, s.local.port, s.waker)?;
            if s.local.ip.is_any() {
                s.local.ip = inet::source_for(sock.net(), dst);
            }
            s.remote = Endpoint { ip: dst, port: a.port };
            s.tcp.apply(id);
            s.conn = Some(id);
            s.state = St::SynSent;
            Ok(())
        })?;
        // Linux inet_stream_connect() returns before the SYN-ACK is
        // processed, even over loopback.
        if nonblock {
            return Err(EINPROGRESS);
        }
        self.wait_connected(sock)
    }

    fn listen(&self, sock: &Socket, backlog: i32) -> Result {
        self.with(sock, |t, me| {
            let s = t[me].as_ref().expect("a live TCP socket has its slot");
            if s.state != St::Close && s.state != St::Listen {
                return Err(EINVAL);
            }
            if s.local.port == 0 {
                let port = pick(t, sock.net().id(), me)?;
                if let Some(s) = t[me].as_mut() {
                    s.local.port = port;
                }
            }
            let s = t[me].as_mut().expect("a live TCP socket has its slot");
            let backlog = u32::try_from(backlog).map_or(SOMAXCONN, |b| b.min(SOMAXCONN));
            s.lid = tcp::listen(sock.net().id(), s.local.port, s.covers(), backlog, s.waker)?;
            s.state = St::Listen;
            Ok(())
        })
    }

    fn accept(&self, sock: &Socket, waker: Waker) -> Result<Self> {
        net::poll_devices();
        let child = self.with(sock, |t, me| {
            let s = t[me].as_ref().expect("a live TCP socket has its slot");
            if s.state != St::Listen {
                return Err(EINVAL);
            }
            let port = s.local.port;
            let reuseaddr = s.reuseaddr;
            let opts = s.tcp;
            let ip6 = s.ip6;
            let (id, raddr, rport, laddr) = tcp::accept(s.lid, waker)?;
            let mut c = Tcp::new(sock.net().id(), F::V6, waker);
            c.state = St::Established;
            c.local = Endpoint { ip: laddr, port };
            c.remote = Endpoint { ip: raddr, port: rport };
            c.ip6 = ip6;
            c.conn = Some(id);
            c.reuseaddr = reuseaddr;
            // Linux sk_clone_lock(): the listener's tcp(7) options.
            c.tcp = opts;
            opts.apply(id);
            inet::slot_insert(t, c).inspect_err(|_| tcp::close(id))
        })?;
        Ok(TcpSock { slot: child, family: PhantomData })
    }

    fn getname(&self, sock: &Socket, peer: bool) -> Result<F::Name> {
        self.with_me(sock, |s| match peer {
            false => Ok(F::name(s.local)),
            true if s.state == St::Established && s.shutdown != SHUT_BOTH => Ok(F::name(s.remote)),
            true => Err(ENOTCONN),
        })
    }

    fn shutdown(&self, sock: &Socket, how: i32) -> Result {
        let r = self.with_me(sock, |s| {
            if s.state != St::Established {
                return Err(ENOTCONN);
            }
            let mask = (how + 1) as u8 & SHUT_BOTH;
            s.shutdown |= mask;
            match s.conn {
                Some(id) if mask & SHUT_SEND != 0 => tcp::shutdown(sock.net(), id),
                _ => Ok(()),
            }
        });
        // Its other waiters see the end (Linux sk_state_change); the peer
        // learns it from the FIN.
        sock.waker().wake();
        r
    }

    fn sendmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let len = msg.len().min(SEND_STEP);
        let id = self.with_me(sock, |s| {
            if let Some(e) = s.error.take() {
                return Err(e);
            }
            match (s.state, s.conn) {
                (St::SynSent, _) => Err(EAGAIN),
                (St::Established, Some(id)) if s.shutdown & SHUT_SEND == 0 => Ok(id),
                _ => Err(EPIPE),
            }
        })?;
        if len == 0 {
            return Ok(0);
        }
        tcp::may_send(id)?;
        let mut buf = PacketBuf::zeroed(len).map_err(|_| ENOBUFS)?;
        msg.read_ahead(buf.as_mut_slice())?;
        tcp::send(sock.net(), id, buf.into_bytes())?;
        msg.advance(len);
        Ok(len)
    }

    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let id = self.with_me(sock, |s| {
            if let Some(e) = s.error.take() {
                return Err(e);
            }
            match (s.state, s.conn) {
                (St::SynSent, _) => Err(EAGAIN),
                (St::Established, Some(id)) => Ok((s.shutdown & SHUT_RCV == 0).then_some(id)),
                _ => Err(ENOTCONN),
            }
        })?;
        let Some(id) = id else {
            return Ok(0);
        };
        net::poll_devices();
        let peek = msg.peek();
        let mut done = 0;
        while !msg.is_empty() {
            let mut parts = [const { None }; RECV_PARTS];
            let n = match tcp::peek(id, msg.len(), &mut parts) {
                Ok(0) => break,
                Ok(n) => n,
                Err(e) if done == 0 => return Err(e),
                Err(_) => break,
            };
            // The copy to the caller's memory is done without the lock.
            let mut went = Ok(());
            let mut copied = 0;
            for p in parts.iter().flatten() {
                went = msg.write(p);
                if went.is_err() {
                    break;
                }
                copied += p.len();
            }
            done += copied;
            // What was copied out goes from the connection.
            if copied != 0 && !peek {
                drop(parts);
                tcp::consume(sock.net(), id, copied);
            }
            if let (Err(e), 0) = (went, done) {
                return Err(e);
            }
            if peek || copied < n {
                break;
            }
        }
        Ok(done)
    }

    fn poll(&self, sock: &Socket) -> u32 {
        let busy = net::poll_devices();
        self.with_me(sock, |s| {
            let mut mask = if busy { POLL_BUSY_LOOP } else { 0 };
            let mut shut = s.shutdown;
            let (mut readable, mut writable) = (false, false);
            match (s.state, s.conn) {
                (St::Listen, _) => readable = tcp::accept_pending(s.lid),
                (St::Close, _) => mask |= POLLHUP | POLL_WRITABLE,
                (St::Established, Some(id)) => {
                    let m = tcp::poll(id);
                    readable = m & tcp::POLL_READABLE != 0;
                    writable = m & tcp::POLL_WRITABLE != 0;
                    if m & tcp::POLL_PEER_FIN != 0 {
                        shut |= SHUT_RCV;
                    }
                    if m & tcp::POLL_CLOSED != 0 {
                        shut = SHUT_BOTH;
                        readable = true;
                    }
                }
                _ => {}
            }
            if s.error.is_some() {
                mask |= POLLERR | POLL_READABLE | POLL_WRITABLE;
            }
            if shut == SHUT_BOTH {
                mask |= POLLHUP;
            }
            if shut & SHUT_RCV != 0 {
                mask |= POLLRDHUP | POLL_READABLE;
            }
            if shut & SHUT_SEND != 0 {
                writable = true;
            }
            mask | if readable { POLL_READABLE } else { 0 } | if writable { POLL_WRITABLE } else { 0 }
        })
    }

    fn take_error(&self, sock: &Socket) -> Option<Errno> {
        self.with_me(sock, |s| s.error.take().or_else(|| s.conn.and_then(tcp::take_error)))
    }

    fn readable(&self, sock: &Socket) -> usize {
        self.with_me(sock, |s| s.conn.map_or(0, tcp::readable))
    }

    fn setsockopt(&self, sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        let v6 = inet::ipv6_level(level, F::V6)?;
        self.with_me(sock, |s| match level {
            IPPROTO_TCP => {
                s.tcp.set(name, val)?;
                if let Some(id) = s.conn {
                    s.tcp.apply(id);
                }
                Ok(())
            }
            _ if v6 => s.ip6.set(name, val, s.local.port != 0),
            _ => s.ip.set(level, name, val),
        })
    }

    fn keepalive(&self, sock: &Socket, on: bool) {
        self.with_me(sock, |s| {
            s.tcp.keepalive = on;
            if let Some(id) = s.conn {
                s.tcp.apply(id);
            }
        });
    }

    fn getsockopt(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        let v6 = inet::ipv6_level(level, F::V6)?;
        self.with_me(sock, |s| match level {
            IPPROTO_TCP => s.tcp.get(sock.net(), name, s.conn.and_then(tcp::mss), out),
            _ if v6 => s.ip6.get(name, out),
            _ => s.ip.get(level, name, out),
        })
    }
}
