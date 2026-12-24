// SPDX-License-Identifier: GPL-3.0-only
//! TCP (Linux net/ipv4/tcp*.c, RFC 9293). Each connection has its own
//! control block with a send ring of what is not acknowledged and a
//! receive ring whose free space is the window; segments out of order
//! wait in it. Retransmission is timed (RFC 6298) and congestion
//! control is NewReno (RFC 5681, 6582). The sockets are still
//! net/sock_tcp.c: they hold a connection by its id.
//!
//! Every segment is built with the table locked and sent after it is
//! released, as the IPv4 and neighbour locks are at the same level.

#[path = "tcp_input.rs"]
mod input;
#[path = "tcp_output.rs"]
mod output;
#[path = "tcp_ring.rs"]
mod ring;

use crate::clock;
use crate::heap::HeapArray;
use crate::errno::{
    Errno, Result, EADDRINUSE, EADDRNOTAVAIL, EAGAIN, EINVAL, ENETUNREACH, ENOTCONN, EPIPE,
};
use crate::net::{self, NetDev};
use crate::sync::SpinLock;
use output::Outbox;
use ring::{Ooo, Ring};

pub use input::rcv;

pub const IPPROTO_TCP: u8 = 6;
const NCONN: usize = 64;
const NLISTEN: usize = 16;
const RX_BUF: usize = 128 * 1024;
const TX_BUF: usize = 64 * 1024;
/// Our window scale; 128 KiB needs a shift of 2 at most.
const WSCALE: u8 = 2;
/// RFC 6298: 1 s at first, Linux TCP_RTO_MIN 200 ms, TCP_RTO_MAX 120 s.
const RTO_INIT: u32 = 1000;
const RTO_MIN: u32 = 200;
const RTO_MAX: u32 = 120_000;
/// Linux tcp_syn_retries 6, tcp_retries2 15.
const SYN_RETRIES: u8 = 6;
const DATA_RETRIES: u8 = 15;
/// Linux TCP_TIMEWAIT_LEN and tcp_fin_timeout: 60 s.
const TIME_WAIT_MS: u32 = 60_000;
const FIN_TIMEOUT_MS: u32 = 60_000;
/// The receive thread looks at the timers at least this often.
const TICK_MAX_MS: u32 = 1000;
const EPHEMERAL_FIRST: u16 = 32768;
const EPHEMERAL_LAST: u16 = 60999;

/// What tcp_conn_poll() reports (net/tcp.h has the same bits).
pub const POLL_ESTABLISHED: u32 = 1;
pub const POLL_READABLE: u32 = 2;
pub const POLL_WRITABLE: u32 = 4;
pub const POLL_PEER_FIN: u32 = 8;
pub const POLL_CLOSED: u32 = 16;
pub const POLL_CONNECTING: u32 = 32;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum State {
    SynSent,
    SynRcvd,
    Established,
    FinWait1,
    FinWait2,
    CloseWait,
    Closing,
    LastAck,
    TimeWait,
    Closed,
}

pub struct Tcb {
    state: State,
    dev: NetDev,
    laddr: u32,
    lport: u16,
    raddr: u32,
    rport: u16,
    /// A socket holds the id; when false, the block goes once closed.
    owned: bool,
    /// The port of the listener that has it in its accept queue, or 0.
    listener: u16,
    accept_order: u32,
    error: Option<Errno>,
    // Sending: iss < una <= nxt <= max_sent; the data in tx starts at
    // tx_seq; a FIN, once queued, follows it.
    iss: u32,
    una: u32,
    nxt: u32,
    max_sent: u32,
    tx_seq: u32,
    tx: Ring,
    fin_queued: bool,
    wnd: u32,
    wl1: u32,
    wl2: u32,
    mss: u32,
    snd_wscale: u8,
    rcv_wscale: u8,
    cwnd: u32,
    ssthresh: u32,
    dupacks: u8,
    in_recovery: bool,
    recover: u32,
    // Receiving.
    rcv_nxt: u32,
    rcv_adv: u32,
    rx: Ring,
    ooo: Ooo,
    peer_fin: bool,
    ack_now: bool,
    // Timers, in uptime ms.
    srtt: u32,
    rttvar: u32,
    rto: u32,
    rtt_sample: Option<(u32, u32)>,
    rexmit_at: Option<u32>,
    retries: u8,
    deadline: Option<u32>,
}

struct Listener {
    port: u16,
    backlog: u32,
}

struct Tcp {
    /// On the heap, made with the first connection.
    conns: Option<HeapArray<Option<Tcb>>>,
    gens: [u16; NCONN],
    listeners: [Option<Listener>; NLISTEN],
    accept_seq: u32,
    next_port: u16,
}

static STATE: SpinLock<Tcp> = SpinLock::new_inner(Tcp {
    conns: None,
    gens: [1; NCONN],
    listeners: [const { None }; NLISTEN],
    accept_seq: 0,
    next_port: 0,
});

pub fn seq_lt(a: u32, b: u32) -> bool {
    (a.wrapping_sub(b) as i32) < 0
}

pub fn seq_le(a: u32, b: u32) -> bool {
    !seq_lt(b, a)
}

fn due(now: u32, at: u32) -> bool {
    seq_le(at, now)
}

impl Tcb {
    /// `laddr` is known before the table is locked: the IPv4 lock is at
    /// the same level.
    fn new(dev: NetDev, laddr: u32, raddr: u32, rport: u16, lport: u16, rings: (Ring, Ring)) -> Self {
        let iss = crate::random::get_u32();
        let mss = mss_of(dev);
        Self {
            state: State::Closed,
            dev,
            laddr,
            lport,
            raddr,
            rport,
            owned: false,
            listener: 0,
            accept_order: 0,
            error: None,
            iss,
            una: iss,
            nxt: iss,
            max_sent: iss,
            tx_seq: iss.wrapping_add(1),
            tx: rings.1,
            fin_queued: false,
            wnd: 0,
            wl1: 0,
            wl2: 0,
            mss,
            snd_wscale: 0,
            rcv_wscale: 0,
            cwnd: 10 * mss,
            ssthresh: u32::MAX / 2,
            dupacks: 0,
            in_recovery: false,
            recover: iss,
            rcv_nxt: 0,
            rcv_adv: 0,
            rx: rings.0,
            ooo: Ooo::default(),
            peer_fin: false,
            ack_now: false,
            srtt: 0,
            rttvar: 0,
            rto: RTO_INIT,
            rtt_sample: None,
            rexmit_at: None,
            retries: 0,
            deadline: None,
        }
    }

    fn fin_seq(&self) -> u32 {
        self.tx_seq.wrapping_add(self.tx.len() as u32)
    }

    fn fin_acked(&self) -> bool {
        self.fin_queued && seq_lt(self.fin_seq(), self.una)
    }

    fn synced(&self) -> bool {
        !matches!(self.state, State::SynSent | State::SynRcvd | State::Closed)
    }

    /// The window we can offer from rcv_nxt.
    fn rcv_window(&self) -> u32 {
        self.rx.free() as u32
    }

    fn abort(&mut self, err: Errno) {
        self.error = Some(err);
        self.state = State::Closed;
        self.rexmit_at = None;
        self.deadline = None;
    }

    fn time_wait(&mut self, now: u32) {
        self.state = State::TimeWait;
        self.rexmit_at = None;
        self.deadline = Some(now.wrapping_add(TIME_WAIT_MS));
    }

    /// RFC 6298 2.2-2.4, in ms.
    fn rtt_update(&mut self, r: u32) {
        if self.srtt == 0 {
            self.srtt = r;
            self.rttvar = r / 2;
        } else {
            let diff = self.srtt.abs_diff(r);
            self.rttvar = (3 * self.rttvar + diff) / 4;
            self.srtt = (7 * self.srtt + r) / 8;
        }
        self.rto = (self.srtt + (4 * self.rttvar).max(10)).clamp(RTO_MIN, RTO_MAX);
    }

    fn poll(&self) -> u32 {
        let mut m = 0;
        match self.state {
            State::SynSent | State::SynRcvd => m |= POLL_CONNECTING,
            State::Closed => m |= POLL_CLOSED,
            _ => m |= POLL_ESTABLISHED,
        }
        if self.rx.len() != 0 {
            m |= POLL_READABLE;
        }
        if self.peer_fin {
            m |= POLL_PEER_FIN;
        }
        if matches!(self.state, State::Established | State::CloseWait)
            && !self.fin_queued
            && self.tx.free() != 0
        {
            m |= POLL_WRITABLE;
        }
        m
    }
}

/// Our MSS: the device MTU less the IPv4 and TCP headers.
fn mss_of(dev: NetDev) -> u32 {
    (dev.mtu() as u32).saturating_sub(40).max(536)
}

impl Tcp {
    fn conns(&mut self) -> &mut [Option<Tcb>] {
        HeapArray::lazy(&mut self.conns, NCONN, |_| None).unwrap_or(&mut [])
    }

    fn conns_ref(&self) -> &[Option<Tcb>] {
        self.conns.as_deref().unwrap_or(&[])
    }

    fn id(&self, i: usize) -> i32 {
        (i32::from(self.gens[i]) << 8) | i as i32
    }

    fn get(&mut self, id: i32) -> Result<&mut Tcb> {
        let i = (id & 0xff) as usize;
        if id < 0 || i >= NCONN || i32::from(self.gens[i]) != id >> 8 {
            return Err(EINVAL);
        }
        self.conns().get_mut(i).and_then(Option::as_mut).ok_or(EINVAL)
    }

    fn free(&mut self, i: usize) {
        if let Some(c) = self.conns().get_mut(i) {
            *c = None;
        }
        self.gens[i] = if self.gens[i] >= 0x7fff { 1 } else { self.gens[i] + 1 };
    }

    fn find(&self, raddr: u32, rport: u16, lport: u16) -> Option<usize> {
        self.conns_ref().iter().position(|c| {
            c.as_ref().is_some_and(|t| t.raddr == raddr && t.rport == rport && t.lport == lport)
        })
    }

    /// A free slot; else the oldest TIME_WAIT is given up (Linux
    /// inet_twsk_kill() under pressure).
    fn slot(&mut self) -> Option<usize> {
        if let Some(i) = self.conns().iter().position(|c| c.is_none()) {
            return Some(i);
        }
        let i = self
            .conns()
            .iter()
            .position(|c| c.as_ref().is_some_and(|t| t.state == State::TimeWait))?;
        self.free(i);
        Some(i)
    }

    fn listener(&self, port: u16) -> Option<&Listener> {
        self.listeners.iter().flatten().find(|l| l.port == port)
    }

    fn queued(&self, port: u16) -> u32 {
        self.conns_ref().iter().flatten().filter(|t| t.listener == port).count() as u32
    }

    /// A block nobody holds goes once it is closed.
    fn reap(&mut self, i: usize) {
        if let Some(Some(t)) = self.conns_ref().get(i) {
            if t.state == State::Closed && !t.owned && t.listener == 0 {
                self.free(i);
            }
        }
    }
}

fn rings() -> Result<(Ring, Ring)> {
    Ok((Ring::new(RX_BUF)?, Ring::new(TX_BUF)?))
}

/// Linux inet_hash_connect(): a port for a connection; the socket layer
/// checks it against its own sockets.
pub fn pick_ephemeral() -> u16 {
    let mut st = STATE.lock();
    if st.next_port < EPHEMERAL_FIRST || st.next_port > EPHEMERAL_LAST {
        let span = u32::from(EPHEMERAL_LAST - EPHEMERAL_FIRST) + 1;
        st.next_port = EPHEMERAL_FIRST + (crate::random::get_u32() % span) as u16;
    }
    let p = st.next_port;
    st.next_port = if p == EPHEMERAL_LAST { EPHEMERAL_FIRST } else { p + 1 };
    p
}

/// Linux tcp_v4_connect(): send a SYN from `lport` and return the id;
/// tcp_conn_poll() says when it is connected.
pub fn connect(raddr: u32, rport: u16, lport: u16) -> Result<i32> {
    let dev = net::output_dev().ok_or(ENETUNREACH)?;
    if raddr == 0 || rport == 0 || lport == 0 {
        return Err(EINVAL);
    }
    let r = rings()?;
    let laddr = crate::ipv4::local_addr(dev);
    let mut out = Outbox::new();
    let id = {
        let mut st = STATE.lock();
        if st.find(raddr, rport, lport).is_some() {
            return Err(EADDRINUSE);
        }
        let i = st.slot().ok_or(EADDRNOTAVAIL)?;
        let mut t = Tcb::new(dev, laddr, raddr, rport, lport, r);
        t.state = State::SynSent;
        t.owned = true;
        t.rcv_wscale = WSCALE;
        output::output(&mut t, clock::uptime_ms(), &mut out);
        st.conns()[i] = Some(t);
        st.id(i)
    };
    out.flush();
    crate::net_core::kick();
    Ok(id)
}

/// Take connections for `port`; again, a new backlog (Linux listen(2)).
pub fn listen(port: u16, backlog: u32) -> Result {
    let mut st = STATE.lock();
    if let Some(l) = st.listeners.iter_mut().flatten().find(|l| l.port == port) {
        l.backlog = backlog;
        return Ok(());
    }
    let slot = st.listeners.iter_mut().find(|l| l.is_none()).ok_or(EADDRINUSE)?;
    *slot = Some(Listener { port, backlog });
    Ok(())
}

/// The listener goes; the connections it did not hand out are reset.
pub fn unlisten(port: u16) {
    let mut out = Outbox::new();
    {
        let mut st = STATE.lock();
        for l in st.listeners.iter_mut() {
            if l.as_ref().is_some_and(|l| l.port == port) {
                *l = None;
            }
        }
        for i in 0..st.conns().len() {
            if let Some(t) = st.conns()[i].as_mut() {
                if t.listener == port {
                    output::reset(t, &mut out);
                    st.free(i);
                }
            }
        }
    }
    out.flush();
}

pub fn accept_pending(port: u16) -> bool {
    let st = STATE.lock();
    st.conns_ref().iter().flatten().any(|t| t.listener == port && t.synced())
}

/// The oldest connection established for `port`: (id, raddr, rport, laddr).
pub fn accept(port: u16) -> Result<(i32, u32, u16, u32)> {
    let mut st = STATE.lock();
    let i = st
        .conns_ref()
        .iter()
        .enumerate()
        .filter_map(|(i, c)| c.as_ref().map(|t| (i, t)))
        .filter(|(_, t)| t.listener == port && t.synced())
        .min_by_key(|(_, t)| t.accept_order)
        .map(|(i, _)| i)
        .ok_or(EAGAIN)?;
    let id = st.id(i);
    let t = st.conns()[i].as_mut().ok_or(EAGAIN)?;
    t.listener = 0;
    t.owned = true;
    Ok((id, t.raddr, t.rport, t.laddr))
}

/// Queue what fits of `data`; Err(EAGAIN) when nothing does.
pub fn send(id: i32, data: &[u8]) -> Result<usize> {
    let mut out = Outbox::new();
    let n = {
        let mut st = STATE.lock();
        let t = st.get(id)?;
        if let Some(e) = t.error.take() {
            return Err(e);
        }
        match t.state {
            State::SynSent | State::SynRcvd => return Err(EAGAIN),
            State::Established | State::CloseWait if !t.fin_queued => {}
            _ => return Err(EPIPE),
        }
        let n = t.tx.push(data);
        if n == 0 {
            return Err(EAGAIN);
        }
        output::output(t, clock::uptime_ms(), &mut out);
        n
    };
    out.flush();
    crate::net_core::kick();
    Ok(n)
}

/// Copy out up to `out.len()` bytes, leaving them when `peek`; with no
/// buffer, drop `len` bytes. Ok(0): the peer has sent all it will.
pub fn recv(id: i32, buf: Option<&mut [u8]>, len: usize, peek: bool) -> Result<usize> {
    let mut out = Outbox::new();
    let n = {
        let mut st = STATE.lock();
        let t = st.get(id)?;
        if t.rx.len() == 0 {
            if let Some(e) = t.error.take() {
                return Err(e);
            }
            return match t.state {
                _ if t.peer_fin => Ok(0),
                State::Closed => Ok(0),
                State::SynSent | State::SynRcvd => Err(EAGAIN),
                _ => Err(EAGAIN),
            };
        }
        let n = match buf {
            Some(b) => t.rx.read(0, b),
            None => len.min(t.rx.len()),
        };
        if !peek {
            let before = t.rcv_adv.wrapping_sub(t.rcv_nxt);
            t.rx.consume(n);
            // RFC 9293 3.8.6.2.2: tell the peer once the window has grown
            // by half the buffer or two segments.
            let grown = t.rcv_window().saturating_sub(before);
            if t.synced() && grown >= (t.rx.cap() as u32 / 2).min(2 * t.mss) {
                t.ack_now = true;
                output::output(t, clock::uptime_ms(), &mut out);
            }
        }
        n
    };
    out.flush();
    Ok(n)
}

pub fn readable(id: i32) -> usize {
    STATE.lock().get(id).map_or(0, |t| t.rx.len())
}

pub fn poll(id: i32) -> u32 {
    let mut st = STATE.lock();
    match st.get(id) {
        Ok(t) => t.poll() | if t.error.is_some() { POLL_CLOSED } else { 0 },
        Err(_) => POLL_CLOSED,
    }
}

/// The pending error as a positive errno, cleared; 0 if none.
pub fn take_error(id: i32) -> i32 {
    STATE.lock().get(id).ok().and_then(|t| t.error.take()).map_or(0, |e| -e.to_c())
}

/// Linux tcp_shutdown(SEND_SHUTDOWN): a FIN after the queued data.
pub fn shutdown(id: i32) -> Result {
    let mut out = Outbox::new();
    {
        let mut st = STATE.lock();
        let t = st.get(id)?;
        match t.state {
            State::Established => t.state = State::FinWait1,
            State::CloseWait => t.state = State::LastAck,
            State::SynSent | State::SynRcvd => return Err(ENOTCONN),
            _ => return Ok(()),
        }
        t.fin_queued = true;
        output::output(t, clock::uptime_ms(), &mut out);
    }
    out.flush();
    Ok(())
}

/// Linux tcp_close(): the socket lets the connection go. Unread data
/// resets it; otherwise it ends with a FIN on its own.
pub fn close(id: i32) {
    let mut out = Outbox::new();
    {
        let mut st = STATE.lock();
        let i = (id & 0xff) as usize;
        let Ok(t) = st.get(id) else {
            return;
        };
        t.owned = false;
        let now = clock::uptime_ms();
        if t.rx.len() != 0 && t.synced() {
            output::reset(t, &mut out);
            t.state = State::Closed;
        } else {
            match t.state {
                State::SynSent | State::SynRcvd => t.state = State::Closed,
                State::Established => {
                    t.state = State::FinWait1;
                    t.fin_queued = true;
                }
                State::CloseWait => {
                    t.state = State::LastAck;
                    t.fin_queued = true;
                }
                State::FinWait2 => t.deadline = Some(now.wrapping_add(FIN_TIMEOUT_MS)),
                _ => {}
            }
            output::output(t, now, &mut out);
        }
        st.reap(i);
    }
    out.flush();
}

/// The timers of every connection; how long until the next one is due.
pub fn tick() -> u32 {
    let now = clock::uptime_ms();
    let mut next = TICK_MAX_MS;
    let mut out = Outbox::new();
    {
        let mut st = STATE.lock();
        for i in 0..st.conns().len() {
            let Some(t) = st.conns()[i].as_mut() else {
                continue;
            };
            if t.deadline.is_some_and(|d| due(now, d)) {
                st.free(i);
                out.wake();
                continue;
            }
            if t.rexmit_at.is_some_and(|at| due(now, at)) {
                output::timeout(t, now, &mut out);
            }
            if t.state == State::Closed && t.listener != 0 {
                st.free(i);
                continue;
            }
            st.reap(i);
            let Some(t) = st.conns()[i].as_ref() else {
                continue;
            };
            for at in [t.rexmit_at, t.deadline].into_iter().flatten() {
                next = next.min(at.wrapping_sub(now).min(TICK_MAX_MS));
            }
        }
    }
    out.flush();
    next.max(1)
}

/// A connection for /proc/net/tcp: (laddr, lport, raddr, rport, Linux
/// TCP_* state) of the id.
pub fn info(id: i32) -> Option<(u32, u16, u32, u16, u8)> {
    let mut st = STATE.lock();
    let t = st.get(id).ok()?;
    // include/net/tcp_states.h
    let s = match t.state {
        State::Established => 1,
        State::SynSent => 2,
        State::SynRcvd => 3,
        State::FinWait1 => 4,
        State::FinWait2 => 5,
        State::TimeWait => 6,
        State::Closed => 7,
        State::CloseWait => 8,
        State::LastAck => 9,
        State::Closing => 11,
    };
    Some((t.laddr, t.lport, t.raddr, t.rport, s))
}
