// SPDX-License-Identifier: GPL-3.0-only
//! TCP sockets (Linux net/ipv4/af_inet.c inet_stream_ops + tcp.c): a
//! socket drives one net/tcp.rs connection. Traffic to this host is real
//! TCP over loopback, as on Linux.

use crate::errno::{Errno, Result, EADDRINUSE, EADDRNOTAVAIL, EAGAIN, EALREADY, ECONNREFUSED, EINPROGRESS, EINVAL, EISCONN, ENOBUFS, ENOPROTOOPT, ENOTCONN, EPIPE};
use crate::heap::KVec;
use crate::inet::{self, InetOpt};
use crate::net::{self, PacketBuf};
use crate::socket::{self, Addr, InetAddr, InetSnap, Msg, Proto, Socket, Waker, IPPROTO_TCP, POLLERR, POLLHUP, POLLRDHUP, POLL_BUSY_LOOP, POLL_READABLE, POLL_WRITABLE, SHUT_BOTH, SHUT_RCV, SHUT_SEND};
use crate::sync::Mutex;
use crate::tcp;

/// What one sendmsg() hands the connection at most.
const SEND_STEP: usize = 32768;
/// recvmsg() copies through a kernel buffer of this size.
const RECV_BOUNCE: usize = 16384;
/// Linux net.core.somaxconn.
const SOMAXCONN: u32 = 4096;

// Linux uapi/linux/tcp.h
const TCP_NODELAY: i32 = 1;
const TCP_MAXSEG: i32 = 2;
const TCP_KEEPIDLE: i32 = 4;
const TCP_KEEPINTVL: i32 = 5;
const TCP_KEEPCNT: i32 = 6;
const TCP_QUICKACK: i32 = 12;
/// Linux include/net/tcp.h: the keepalive bounds and defaults.
const MAX_TCP_KEEPIDLE: i32 = 32767;
const MAX_TCP_KEEPINTVL: i32 = 32767;
const MAX_TCP_KEEPCNT: i32 = 127;
const TCP_KEEPALIVE_TIME: i32 = 7200;
const TCP_KEEPALIVE_INTVL: i32 = 75;
const TCP_KEEPALIVE_PROBES: i32 = 9;
/// Linux TCP_MSS_DEFAULT: the MSS before a connection has one.
const TCP_MSS_DEFAULT: i32 = 536;

/// tcp(7) options as getsockopt() reports them. IR0 sends a segment as
/// soon as the window allows it (no Nagle), which is what TCP_NODELAY
/// asks for; it acks every segment it reads (TCP_QUICKACK) and sends no
/// keepalive probes yet, so the keepalive times are kept.
#[derive(Clone, Copy)]
struct TcpOpt {
    nodelay: bool,
    quickack: bool,
    keepidle: i32,
    keepintvl: i32,
    keepcnt: i32,
}

impl TcpOpt {
    const fn new() -> Self {
        Self {
            nodelay: false,
            quickack: true,
            keepidle: TCP_KEEPALIVE_TIME,
            keepintvl: TCP_KEEPALIVE_INTVL,
            keepcnt: TCP_KEEPALIVE_PROBES,
        }
    }

    /// Linux do_tcp_setsockopt(). TCP_MAXSEG is not set yet: ENOPROTOOPT.
    fn set(&mut self, name: i32, val: &[u8]) -> Result {
        let v = inet::opt_int(val)?;
        let bounded = |max: i32| if (1..=max).contains(&v) { Ok(v) } else { Err(EINVAL) };
        match name {
            TCP_NODELAY => self.nodelay = v != 0,
            TCP_QUICKACK => self.quickack = v != 0,
            TCP_KEEPIDLE => self.keepidle = bounded(MAX_TCP_KEEPIDLE)?,
            TCP_KEEPINTVL => self.keepintvl = bounded(MAX_TCP_KEEPINTVL)?,
            TCP_KEEPCNT => self.keepcnt = bounded(MAX_TCP_KEEPCNT)?,
            _ => return Err(ENOPROTOOPT),
        }
        Ok(())
    }

    /// Linux do_tcp_getsockopt(); `mss` is the connection's, if any.
    fn get(&self, name: i32, mss: Option<u32>, out: &mut [u8]) -> Result<usize> {
        let v = match name {
            TCP_NODELAY => i32::from(self.nodelay),
            TCP_QUICKACK => i32::from(self.quickack),
            TCP_KEEPIDLE => self.keepidle,
            TCP_KEEPINTVL => self.keepintvl,
            TCP_KEEPCNT => self.keepcnt,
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
    ip: InetOpt,
    tcp: TcpOpt,
    state: St,
    local: InetAddr,
    remote: InetAddr,
    shutdown: u8,
    /// What connect() learnt, for SO_ERROR or the next call.
    error: Option<Errno>,
    /// The net/tcp.rs connection.
    conn: Option<i32>,
    reuseaddr: bool,
    ino: u64,
    /// What wakes the socket; its connection and listener keep a copy.
    waker: Waker,
}

impl Tcp {
    const fn new(waker: Waker) -> Self {
        Self {
            ip: InetOpt { recverr: false },
            tcp: TcpOpt::new(),
            state: St::Close,
            local: InetAddr { addr: 0, port: 0 },
            remote: InetAddr { addr: 0, port: 0 },
            shutdown: 0,
            error: None,
            conn: None,
            reuseaddr: false,
            ino: 0,
            waker,
        }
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

/// A TCP socket: its slot in SOCKS.
pub struct TcpSock {
    slot: usize,
}

pub fn create(waker: Waker) -> Result<TcpSock> {
    let slot = inet::slot_insert(&mut SOCKS.lock(), Tcp::new(waker))?;
    Ok(TcpSock { slot })
}

type Table = KVec<Option<Tcp>>;

/// Linux inet_csk_bind_conflict(): another socket on `port`, unless both
/// allow SO_REUSEADDR and the other does not listen.
fn port_taken(t: &Table, me: usize, reuse: bool, port: u16) -> bool {
    t.iter().enumerate().any(|(i, o)| {
        i != me && o.as_ref().is_some_and(|o| o.local.port == port && !(reuse && o.reuseaddr && o.state != St::Listen))
    })
}

fn pick(t: &Table, me: usize) -> Result<u16> {
    let reuse = t[me].as_ref().is_some_and(|s| s.reuseaddr);
    inet::pick_port(|p| port_taken(t, me, reuse, p)).ok_or(EADDRNOTAVAIL)
}

impl TcpSock {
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
            *busy = net::devices_polled();
            net::poll_devices();
            self.with_me(sock, |s| s.state != St::SynSent)
        })?;
        self.with_me(sock, |s| match s.state {
            St::Established => Ok(()),
            _ => Err(s.error.take().unwrap_or(ECONNREFUSED)),
        })
    }
}

/// /proc/net/tcp: the sockets with a port.
pub fn walk(mut f: impl FnMut(&InetSnap) -> i32) -> i32 {
    for s in SOCKS.lock().iter().flatten().filter(|s| s.local.port != 0) {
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

impl Proto for TcpSock {
    type Name = InetAddr;

    fn release(self) {
        let s = SOCKS.lock()[self.slot].take();
        if let Some(s) = s {
            if s.state == St::Listen {
                tcp::unlisten(s.local.port);
            }
            if let Some(id) = s.conn {
                tcp::close(id);
            }
        }
    }

    fn bind(&self, sock: &Socket, addr: &Addr<'_>) -> Result {
        let a = inet::bind_check(addr.inet()?)?;
        self.with(sock, |t, me| {
            let s = t[me].as_ref().expect("a live TCP socket has its slot");
            if s.state != St::Close || s.local.port != 0 {
                return Err(EINVAL);
            }
            let port = match a.port {
                0 => pick(t, me).map_err(|_| EADDRINUSE)?,
                p if port_taken(t, me, s.reuseaddr, p) => return Err(EADDRINUSE),
                p => p,
            };
            if let Some(s) = t[me].as_mut() {
                s.local = InetAddr { addr: a.addr, port };
            }
            Ok(())
        })
    }

    fn connect(&self, sock: &Socket, addr: &Addr<'_>, nonblock: bool) -> Result {
        let a = addr.inet()?;
        let dst = inet::route_dst(a.addr);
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
                let port = pick(t, me)?;
                if let Some(s) = t[me].as_mut() {
                    s.local.port = port;
                }
            }
            let s = t[me].as_mut().expect("a live TCP socket has its slot");
            let id = tcp::connect(dst, a.port, s.local.port, s.waker)?;
            if s.local.addr == 0 {
                s.local.addr = inet::source_for(dst);
            }
            s.remote = InetAddr { addr: dst, port: a.port };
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
                let port = pick(t, me)?;
                if let Some(s) = t[me].as_mut() {
                    s.local.port = port;
                }
            }
            let s = t[me].as_mut().expect("a live TCP socket has its slot");
            let backlog = u32::try_from(backlog).map_or(SOMAXCONN, |b| b.min(SOMAXCONN));
            tcp::listen(s.local.port, backlog, s.waker)?;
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
            let (id, raddr, rport, laddr) = tcp::accept(port, waker)?;
            let mut c = Tcp::new(waker);
            c.state = St::Established;
            c.local = InetAddr { addr: laddr, port };
            c.remote = InetAddr { addr: raddr, port: rport };
            c.conn = Some(id);
            c.reuseaddr = reuseaddr;
            // Linux sk_clone_lock(): the listener's tcp(7) options.
            c.tcp = opts;
            inet::slot_insert(t, c).inspect_err(|_| tcp::close(id))
        })?;
        Ok(TcpSock { slot: child })
    }

    fn getname(&self, sock: &Socket, peer: bool) -> Result<InetAddr> {
        self.with_me(sock, |s| match peer {
            false => Ok(s.local),
            true if s.state == St::Established && s.shutdown != SHUT_BOTH => Ok(s.remote),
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
                Some(id) if mask & SHUT_SEND != 0 => tcp::shutdown(id),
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
        let mut buf = PacketBuf::zeroed(len).map_err(|_| ENOBUFS)?;
        msg.read_ahead(buf.as_mut_slice())?;
        let n = tcp::send(id, buf.as_slice())?;
        msg.advance(n);
        Ok(n)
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
        let mut bounce = PacketBuf::zeroed(RECV_BOUNCE).map_err(|_| ENOBUFS)?;
        let mut done = 0;
        while !msg.is_empty() {
            let len = msg.len().min(RECV_BOUNCE);
            let b = &mut bounce.as_mut_slice()[..len];
            let n = match tcp::recv(id, Some(b), len, true) {
                Ok(0) => break,
                Ok(n) => n,
                Err(e) if done == 0 => return Err(e),
                Err(_) => break,
            };
            if let Err(e) = msg.write(&bounce.as_slice()[..n]) {
                if done == 0 {
                    return Err(e);
                }
                break;
            }
            done += n;
            if peek {
                break;
            }
            // What was copied out goes from the connection.
            let _ = tcp::recv(id, None, n, false);
        }
        Ok(done)
    }

    fn poll(&self, sock: &Socket) -> u32 {
        net::poll_devices();
        self.with_me(sock, |s| {
            let mut mask = if net::devices_polled() { POLL_BUSY_LOOP } else { 0 };
            let mut shut = s.shutdown;
            let (mut readable, mut writable) = (false, false);
            match (s.state, s.conn) {
                (St::Listen, _) => readable = tcp::accept_pending(s.local.port),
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
        self.with_me(sock, |s| match level {
            IPPROTO_TCP => s.tcp.set(name, val),
            _ => s.ip.set(level, name, val),
        })
    }

    fn getsockopt(&self, sock: &Socket, level: i32, name: i32, out: &mut [u8]) -> Result<usize> {
        self.with_me(sock, |s| match level {
            IPPROTO_TCP => s.tcp.get(name, s.conn.and_then(tcp::mss), out),
            _ => s.ip.get(level, name, out),
        })
    }
}
