// SPDX-License-Identifier: GPL-3.0-only
//! TCP (Linux net/ipv4/tcp*.c, net/ipv6/tcp_ipv6.c, RFC 9293), of both
//! families: a connection's ends are [`Ip`] addresses. Each connection has its own
//! control block with a queue of what is not acknowledged and one of what
//! is not read, whose free space is the window. Retransmission is timed (RFC 6298) and congestion
//! control is NewReno (RFC 5681, 6582). A socket (net/tcp_sock.rs)
//! holds a connection by its id.
//!
//! Every segment is built with the table locked and sent after it is
//! released, as the IP and neighbour locks are at the same level.

#[path = "tcp_input.rs"]
mod input;
#[path = "tcp_output.rs"]
mod output;
#[path = "tcp_queue.rs"]
mod queue;

use crate::clock;
use crate::heap::{HeapArray, KVec};
use crate::errno::{
    Errno, Result, EADDRINUSE, EADDRNOTAVAIL, EAGAIN, EINVAL, ENETUNREACH, ENOBUFS, ENOTCONN, EPIPE,
};
use crate::inet::{self, Ip};
use crate::net::{Bytes, Dev, Net, NetId, NetRef};
use crate::socket::{TCP_SYSCTL_KEEPALIVE_INTVL, TCP_SYSCTL_KEEPALIVE_PROBES, TCP_SYSCTL_KEEPALIVE_TIME};
use crate::socket::{Waker, TCP_SYSCTL_ORPHAN_RETRIES, TCP_SYSCTL_RETRIES2, TCP_SYSCTL_SYN_RETRIES};
use crate::sync::SpinLock;
use crate::text::Text;
use core::fmt::Write;
use output::Outbox;
use queue::{Ooo, Queue};

pub use input::rcv;

pub const IPPROTO_TCP: u8 = 6;
/// Connections at once.
const NCONN: usize = 1024;
/// The 4-tuple index: open addressing, twice the table, so probes stay short.
const NHASH: usize = 2 * NCONN;
const HASH_EMPTY: u16 = 0;
const HASH_GONE: u16 = u16::MAX;
const RX_BUF: usize = 128 * 1024;
const TX_BUF: usize = 64 * 1024;
/// Our window scale; 128 KiB needs a shift of 2 at most.
const WSCALE: u8 = 2;
/// RFC 6298: 1 s at first, Linux TCP_RTO_MIN 200 ms, TCP_RTO_MAX 120 s.
const RTO_INIT: u32 = 1000;
const RTO_MIN: u32 = 200;
const RTO_MAX: u32 = 120_000;
/// Linux tcp_orphan_retries(): for a connection that no socket holds, when
/// the sysctl is 0.
const ORPHAN_RETRIES: u8 = 8;
/// Linux TCP_SYNACK_RETRIES: for a connection of a listener.
const SYNACK_RETRIES: u8 = 5;
/// The bounds of tcp_syn_retries (Linux MAX_TCP_SYNCNT).
const SYN_RETRIES: core::ops::RangeInclusive<u8> = 1..=127;
/// The longest time in seconds that is an int of ms (Linux INT_MAX / HZ).
const KEEP_MAX_S: u32 = i32::MAX as u32 / 1000;
/// Linux TCP_TIMEWAIT_LEN and tcp_fin_timeout: 60 s.
const TIME_WAIT_MS: u32 = 60_000;
const FIN_TIMEOUT_MS: u32 = 60_000;
/// The receive thread looks at the timers at least this often.
const TICK_MAX_MS: u32 = 1000;

/// What poll() reports of a connection.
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
    net: NetId,
    /// Its namespace, which it keeps until TIME_WAIT (Linux sk_net_refcnt).
    hold: Option<NetRef>,
    state: State,
    /// The interface it goes by, and the MSS we take there.
    oif: i32,
    adv_mss: u32,
    laddr: Ip,
    lport: u16,
    raddr: Ip,
    rport: u16,
    /// A socket holds the id; when false, the block goes once closed.
    owned: bool,
    /// What wakes that socket (Linux sk->sk_wq): the one that connected,
    /// or that accepted it; none in the accept queue.
    waker: Option<Waker>,
    /// The listener that has it in its accept queue (its slot + 1), or 0.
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
    tx: Queue,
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
    rx: Queue,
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
    /// When the first of the retransmissions in a row went (Linux
    /// tp->retrans_stamp).
    lost_at: u32,
    deadline: Option<u32>,
    /// The peer's last sign of life, and the probes sent since (Linux
    /// tp->rcv_tstamp, icsk_probes_out).
    heard: u32,
    probes: u8,
    /// SO_KEEPALIVE, and when to look at it next.
    keep: Option<Keep>,
    keep_at: Option<u32>,
    /// TCP_USER_TIMEOUT in ms, or 0, and since when a window of zero is
    /// probed (Linux icsk_user_timeout, icsk_probes_tstamp).
    user_timeout: u32,
    zero_since: Option<u32>,
}

/// TCP_KEEPIDLE and TCP_KEEPINTVL, in seconds, and TCP_KEEPCNT; 0 in a
/// socket is what its namespace has.
#[derive(Clone, Copy)]
pub struct Keep {
    pub idle: u32,
    pub interval: u32,
    pub count: u8,
}

impl Keep {
    /// Linux keepalive_time_when(), keepalive_intvl_when(), keepalive_probes().
    pub fn or(self, net: Keep) -> Keep {
        let pick = |own: u32, net: u32| if own != 0 { own } else { net };
        Keep {
            idle: pick(self.idle, net.idle),
            interval: pick(self.interval, net.interval),
            count: if self.count != 0 { self.count } else { net.count },
        }
    }

    fn idle_ms(&self) -> u32 {
        (self.idle * 1000).max(1)
    }

    fn interval_ms(&self) -> u32 {
        (self.interval * 1000).max(1)
    }
}

/// What /proc/sys/net/ipv4/tcp_* sets for a namespace.
#[derive(Clone, Copy)]
pub struct Sysctl {
    pub keep: Keep,
    pub retries2: u8,
    pub syn_retries: u8,
    pub orphan_retries: u8,
}

impl Sysctl {
    pub const fn new() -> Self {
        Self { keep: Keep { idle: 7200, interval: 75, count: 9 }, retries2: 15, syn_retries: 6, orphan_retries: 0 }
    }
}

/// /proc/sys/net/ipv4/tcp_*: `which` is a TCP_SYSCTL_* of <ir0/net.h>.
pub fn sysctl_show(net: &Net, which: u32, out: &mut Text<'_>) -> Result {
    let s = *net.tcp.lock();
    let v = match which {
        TCP_SYSCTL_KEEPALIVE_TIME => s.keep.idle,
        TCP_SYSCTL_KEEPALIVE_INTVL => s.keep.interval,
        TCP_SYSCTL_KEEPALIVE_PROBES => s.keep.count.into(),
        TCP_SYSCTL_RETRIES2 => s.retries2.into(),
        TCP_SYSCTL_SYN_RETRIES => s.syn_retries.into(),
        TCP_SYSCTL_ORPHAN_RETRIES => s.orphan_retries.into(),
        _ => return Err(EINVAL),
    };
    writeln!(out, "{v}").map_err(|_| EINVAL)
}

/// Linux proc_dointvec_jiffies() for the times, proc_dou8vec_minmax() for
/// the counts. The connections see it at their next timer.
pub fn sysctl_store(net: &Net, which: u32, text: &[u8]) -> Result {
    let v: u32 = core::str::from_utf8(text).ok().and_then(|t| t.trim().parse().ok()).ok_or(EINVAL)?;
    let time = if v <= KEEP_MAX_S { Ok(v) } else { Err(EINVAL) };
    let count = u8::try_from(v).map_err(|_| EINVAL);
    let mut s = net.tcp.lock();
    match which {
        TCP_SYSCTL_KEEPALIVE_TIME => s.keep.idle = time?,
        TCP_SYSCTL_KEEPALIVE_INTVL => s.keep.interval = time?,
        TCP_SYSCTL_KEEPALIVE_PROBES => s.keep.count = count?,
        TCP_SYSCTL_RETRIES2 => s.retries2 = count?,
        TCP_SYSCTL_SYN_RETRIES if !SYN_RETRIES.contains(&count?) => return Err(EINVAL),
        TCP_SYSCTL_SYN_RETRIES => s.syn_retries = count?,
        TCP_SYSCTL_ORPHAN_RETRIES => s.orphan_retries = count?,
        _ => return Err(EINVAL),
    }
    Ok(())
}

struct Listener {
    net: NetId,
    port: u16,
    /// What it takes: (IPv4, IPv6).
    cover: (bool, bool),
    backlog: u32,
    /// The listening socket's: a connection became acceptable.
    waker: Waker,
}

struct Tcp {
    /// On the heap, made with the first connection.
    conns: Option<HeapArray<Option<Tcb>>>,
    gens: [u16; NCONN],
    /// Slot + 1 of each connection by its 4-tuple (Linux inet_ehash).
    hash: [u16; NHASH],
    hash_gone: usize,
    listeners: KVec<Option<Listener>>,
    accept_seq: u32,
    /// When the receive thread looks at the timers next, in uptime ms, and
    /// whether a segment moved since it did.
    timer_at: u32,
    moved: bool,
}

static STATE: SpinLock<Tcp> = SpinLock::new_inner(Tcp {
    conns: None,
    gens: [1; NCONN],
    hash: [HASH_EMPTY; NHASH],
    hash_gone: 0,
    listeners: KVec::new(),
    accept_seq: 0,
    timer_at: 0,
    moved: false,
});

/// The table slot an id names: its low 16 bits (the high ones count reuse).
fn slot_of(id: i32) -> usize {
    (id & 0xffff) as usize
}

/// Where the probe for a 4-tuple starts (Linux inet_ehashfn(), unkeyed).
fn tuple_hash(raddr: Ip, rport: u16, lport: u16) -> usize {
    let w = |i: usize| u32::from_ne_bytes([raddr.0[i], raddr.0[i + 1], raddr.0[i + 2], raddr.0[i + 3]]);
    let mut h = (w(0) ^ w(4) ^ w(8) ^ w(12)) ^ (u32::from(rport) << 16 | u32::from(lport));
    h ^= h >> 16;
    h = h.wrapping_mul(0x45d9_f3b);
    h ^= h >> 16;
    h as usize % NHASH
}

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
    /// `laddr` is known before the table is locked: the IP lock is at the
    /// same level.
    fn new(dev: Dev<'_>, laddr: Ip, raddr: Ip, rport: u16, lport: u16) -> Self {
        let iss = crate::random::get_u32();
        let mss = mss_of(dev, !raddr.is_v4mapped());
        Self {
            net: dev.net().id(),
            hold: Some(dev.net().hold()),
            state: State::Closed,
            oif: dev.ifindex(),
            adv_mss: mss,
            laddr,
            lport,
            raddr,
            rport,
            owned: false,
            waker: None,
            listener: 0,
            accept_order: 0,
            error: None,
            iss,
            una: iss,
            nxt: iss,
            max_sent: iss,
            tx_seq: iss.wrapping_add(1),
            tx: Queue::new(TX_BUF),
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
            rx: Queue::new(RX_BUF),
            ooo: Ooo::new(),
            peer_fin: false,
            ack_now: false,
            srtt: 0,
            rttvar: 0,
            rto: RTO_INIT,
            rtt_sample: None,
            rexmit_at: None,
            retries: 0,
            lost_at: 0,
            deadline: None,
            heard: clock::uptime_ms(),
            probes: 0,
            keep: None,
            keep_at: None,
            user_timeout: 0,
            zero_since: None,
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

    /// The window we can offer from rcv_nxt. TIME_WAIT, which takes no more
    /// data, repeats the last one (Linux tw_rcv_wnd).
    fn rcv_window(&self) -> u32 {
        if self.state == State::TimeWait {
            return if seq_lt(self.rcv_nxt, self.rcv_adv) { self.rcv_adv.wrapping_sub(self.rcv_nxt) } else { 0 };
        }
        self.rx.free() as u32
    }

    fn abort(&mut self, err: Errno) {
        self.error = Some(err);
        self.state = State::Closed;
        self.rexmit_at = None;
        self.deadline = None;
        self.keep_at = None;
    }

    /// Its namespace's, which it holds while it has timers that ask.
    fn sysctl(&self) -> Sysctl {
        self.hold.as_ref().map_or(Sysctl::new(), |net| *net.tcp.lock())
    }

    /// Only the 4-tuple and the sequence numbers are needed from here on
    /// (Linux tcp_time_wait() keeps a tcp_timewait_sock, without buffers):
    /// all we sent is acknowledged, and no data comes after the FIN. What
    /// the socket has not read yet stays until it closes.
    fn time_wait(&mut self, now: u32) {
        self.state = State::TimeWait;
        self.tx.release();
        if self.rx.len() == 0 {
            self.rx.release();
        }
        self.hold = None;
        self.rexmit_at = None;
        self.keep_at = None;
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

/// Our MSS: the device MTU less the IP and TCP headers (IPv4 20 bytes,
/// IPv6 40), and never a segment longer than an IP length can say (lo's
/// MTU is 65536: Linux's MSS there is 65495 over IPv4, 65476 over IPv6).
fn mss_of(dev: Dev<'_>, v6: bool) -> u32 {
    let hdrs = if v6 { 60 } else { 40 };
    let max = if v6 { crate::ipv4::MAX_LEN + 40 } else { crate::ipv4::MAX_LEN };
    let mtu = if v6 { crate::ipv6::mtu(dev) } else { dev.mtu() };
    (mtu.min(max) as u32).saturating_sub(hdrs).max(536)
}

impl Tcp {
    fn conns(&mut self) -> &mut [Option<Tcb>] {
        HeapArray::lazy(&mut self.conns, NCONN, |_| None).unwrap_or(&mut [])
    }

    fn conns_ref(&self) -> &[Option<Tcb>] {
        self.conns.as_deref().unwrap_or(&[])
    }

    fn id(&self, i: usize) -> i32 {
        (i32::from(self.gens[i]) << 16) | i as i32
    }

    fn get(&mut self, id: i32) -> Result<&mut Tcb> {
        let i = slot_of(id);
        if id < 0 || i >= NCONN || i32::from(self.gens[i]) != id >> 16 {
            return Err(EINVAL);
        }
        self.conns().get_mut(i).and_then(Option::as_mut).ok_or(EINVAL)
    }

    /// Put `t` in slot `i`, found by its 4-tuple from now on.
    fn install(&mut self, i: usize, t: Tcb) {
        let mut h = tuple_hash(t.raddr, t.rport, t.lport);
        if let Some(c) = self.conns().get_mut(i) {
            *c = Some(t);
        }
        // The table holds NCONN entries at most in NHASH slots: one is free.
        while !matches!(self.hash[h], HASH_EMPTY | HASH_GONE) {
            h = (h + 1) % NHASH;
        }
        if self.hash[h] == HASH_GONE {
            self.hash_gone -= 1;
        }
        self.hash[h] = i as u16 + 1;
    }

    /// The index entry of slot `i`, if it has one.
    fn hash_slot(&self, i: usize) -> Option<usize> {
        let t = self.conns_ref().get(i)?.as_ref()?;
        let mut h = tuple_hash(t.raddr, t.rport, t.lport);
        for _ in 0..NHASH {
            match self.hash[h] {
                HASH_EMPTY => return None,
                v if usize::from(v) == i + 1 => return Some(h),
                _ => h = (h + 1) % NHASH,
            }
        }
        None
    }

    /// Mark the index entries of gone connections free again once they
    /// slow the probes down: rebuild from the live connections.
    fn hash_rebuild(&mut self) {
        self.hash = [HASH_EMPTY; NHASH];
        self.hash_gone = 0;
        for i in 0..self.conns_ref().len() {
            let Some(Some(t)) = self.conns_ref().get(i) else {
                continue;
            };
            let mut h = tuple_hash(t.raddr, t.rport, t.lport);
            while self.hash[h] != HASH_EMPTY {
                h = (h + 1) % NHASH;
            }
            self.hash[h] = i as u16 + 1;
        }
    }

    fn free(&mut self, i: usize) {
        if let Some(h) = self.hash_slot(i) {
            self.hash[h] = HASH_GONE;
            self.hash_gone += 1;
        }
        if let Some(c) = self.conns().get_mut(i) {
            *c = None;
        }
        self.gens[i] = if self.gens[i] >= 0x7fff { 1 } else { self.gens[i] + 1 };
        if self.hash_gone > NHASH / 4 {
            self.hash_rebuild();
        }
    }

    fn find(&self, net: NetId, raddr: Ip, rport: u16, lport: u16) -> Option<usize> {
        let mut h = tuple_hash(raddr, rport, lport);
        for _ in 0..NHASH {
            match self.hash[h] {
                HASH_EMPTY => return None,
                HASH_GONE => {}
                v => {
                    let i = usize::from(v) - 1;
                    let hit = self.conns_ref().get(i).and_then(Option::as_ref).is_some_and(|t| {
                        t.net == net && t.raddr == raddr && t.rport == rport && t.lport == lport
                    });
                    if hit {
                        return Some(i);
                    }
                }
            }
            h = (h + 1) % NHASH;
        }
        None
    }

    /// A segment came or went, so a timer may be armed: none is due before
    /// RTO_MIN. Whether the receive thread has to be woken to look by then;
    /// while segments move it comes that often by itself.
    fn expect_timer(&mut self, now: u32) -> bool {
        self.moved = true;
        let by = now.wrapping_add(RTO_MIN);
        let late = seq_lt(by, self.timer_at);
        if late {
            self.timer_at = by;
        }
        late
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

    /// The listener of id `lid` (its slot + 1).
    fn listener(&self, lid: u16) -> Option<&Listener> {
        self.listeners.get(usize::from(lid).checked_sub(1)?)?.as_ref()
    }

    /// The id of who listens on `port` for a segment of IPv4 (`v4`) or
    /// IPv6.
    fn listener_for(&self, net: NetId, port: u16, v4: bool) -> Option<u16> {
        let i = self.listeners.iter().position(|l| {
            l.as_ref().is_some_and(|l| l.net == net && l.port == port && if v4 { l.cover.0 } else { l.cover.1 })
        })?;
        Some(i as u16 + 1)
    }

    /// The listener of connection `i`, if it is in an accept queue.
    fn listener_waker(&self, i: usize) -> Option<Waker> {
        let lid = self.conns_ref().get(i)?.as_ref()?.listener;
        self.listener(lid).map(|l| l.waker)
    }

    fn queued(&self, lid: u16) -> u32 {
        self.conns_ref().iter().flatten().filter(|t| t.listener == lid).count() as u32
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

/// Linux tcp_v4_connect(), tcp_v6_connect(): send a SYN from `lport` and
/// return the id; poll() says when it is connected, and `waker` is woken
/// then.
pub fn connect(net: &Net, raddr: Ip, rport: u16, lport: u16, waker: Waker) -> Result<i32> {
    let dev = inet::route(net, raddr).ok_or(ENETUNREACH)?;
    let dev = dev.get();
    if raddr.is_any() || rport == 0 || lport == 0 {
        return Err(EINVAL);
    }
    let laddr = inet::source(dev, raddr);
    let mut out = Outbox::new(Some(net));
    let id = {
        let mut st = STATE.lock();
        if st.find(net.id(), raddr, rport, lport).is_some() {
            return Err(EADDRINUSE);
        }
        let i = st.slot().ok_or(EADDRNOTAVAIL)?;
        let mut t = Tcb::new(dev, laddr, raddr, rport, lport);
        t.state = State::SynSent;
        t.owned = true;
        t.waker = Some(waker);
        t.rcv_wscale = WSCALE;
        let now = clock::uptime_ms();
        output::output(&mut t, now, &mut out);
        st.install(i, t);
        out.kick(st.expect_timer(now));
        st.id(i)
    };
    out.flush();
    Ok(id)
}

/// Take connections for `port` of the families `cover` (IPv4, IPv6) says,
/// waking `waker` when one can be accepted; the listener's id. Again from
/// the same socket (`waker`), a new backlog (Linux listen(2)).
pub fn listen(net: NetId, port: u16, cover: (bool, bool), backlog: u32, waker: Waker) -> Result<u16> {
    let mut st = STATE.lock();
    if let Some(i) = st.listeners.iter().position(|l| l.as_ref().is_some_and(|l| l.waker == waker)) {
        if let Some(l) = st.listeners[i].as_mut() {
            l.backlog = backlog;
        }
        return Ok(i as u16 + 1);
    }
    let i = inet::slot_insert(&mut st.listeners, Listener { net, port, cover, backlog, waker })?;
    Ok(i as u16 + 1)
}

/// The listener goes; the connections it did not hand out are reset.
pub fn unlisten(lid: u16) {
    let mut out = Outbox::new(None);
    {
        let mut st = STATE.lock();
        if let Some(l) = usize::from(lid).checked_sub(1).and_then(|i| st.listeners.get_mut(i)) {
            *l = None;
        }
        for i in 0..st.conns().len() {
            if let Some(t) = st.conns()[i].as_mut() {
                if t.listener == lid {
                    output::reset(t, &mut out);
                    st.free(i);
                }
            }
        }
    }
    out.flush();
}

pub fn accept_pending(lid: u16) -> bool {
    let st = STATE.lock();
    st.conns_ref().iter().flatten().any(|t| t.listener == lid && t.synced())
}

/// The oldest connection established for listener `lid`, for the socket
/// `waker` wakes: (id, raddr, rport, laddr).
pub fn accept(lid: u16, waker: Waker) -> Result<(i32, Ip, u16, Ip)> {
    let mut st = STATE.lock();
    let i = st
        .conns_ref()
        .iter()
        .enumerate()
        .filter_map(|(i, c)| c.as_ref().map(|t| (i, t)))
        .filter(|(_, t)| t.listener == lid && t.synced())
        .min_by_key(|(_, t)| t.accept_order)
        .map(|(i, _)| i)
        .ok_or(EAGAIN)?;
    let id = st.id(i);
    let t = st.conns()[i].as_mut().ok_or(EAGAIN)?;
    t.listener = 0;
    t.owned = true;
    t.waker = Some(waker);
    Ok((id, t.raddr, t.rport, t.laddr))
}

/// Whether send() takes data now: Err(EAGAIN) when the queue is full.
fn sendable(t: &mut Tcb) -> Result {
    if let Some(e) = t.error.take() {
        return Err(e);
    }
    match t.state {
        State::SynSent | State::SynRcvd => Err(EAGAIN),
        State::Established | State::CloseWait if !t.fin_queued => if t.tx.free() == 0 { Err(EAGAIN) } else { Ok(()) },
        _ => Err(EPIPE),
    }
}

/// As send() would answer, before the data is copied for it.
pub fn may_send(id: i32) -> Result {
    sendable(STATE.lock().get(id)?)
}

/// Queue `data`, all of it when there is any room (Linux
/// sk_stream_memory_free()), and send what the windows allow.
pub fn send(net: &Net, id: i32, data: Bytes) -> Result {
    let mut out = Outbox::new(Some(net));
    {
        let mut st = STATE.lock();
        let t = st.get(id)?;
        sendable(t)?;
        if !t.tx.push(data) {
            return Err(ENOBUFS);
        }
        let now = clock::uptime_ms();
        output::output(t, now, &mut out);
        out.kick(st.expect_timer(now));
    }
    out.flush();
    Ok(())
}

/// The next bytes to read, up to `max`, as slices in `out`, which stay in
/// the queue until consume(); how many bytes. Ok(0): the peer has sent all
/// it will.
pub fn peek(id: i32, max: usize, out: &mut [Option<Bytes>]) -> Result<usize> {
    let mut st = STATE.lock();
    let t = st.get(id)?;
    if t.rx.len() != 0 {
        return Ok(t.rx.front(max, out));
    }
    if let Some(e) = t.error.take() {
        return Err(e);
    }
    if t.peer_fin || t.state == State::Closed { Ok(0) } else { Err(EAGAIN) }
}

/// The socket has read `n` bytes.
pub fn consume(net: &Net, id: i32, n: usize) {
    let mut out = Outbox::new(Some(net));
    {
        let mut st = STATE.lock();
        let Ok(t) = st.get(id) else {
            return;
        };
        let before = t.rcv_adv.wrapping_sub(t.rcv_nxt);
        t.rx.consume(n);
        // RFC 9293 3.8.6.2.2: tell the peer once the window has grown
        // by half the buffer or two segments.
        let grown = t.rcv_window().saturating_sub(before);
        if t.synced() && grown >= (t.rx.cap() as u32 / 2).min(2 * t.mss) {
            t.ack_now = true;
            let now = clock::uptime_ms();
            output::output(t, now, &mut out);
            out.kick(st.expect_timer(now));
        }
    }
    out.flush();
}

/// The connection's send MSS (Linux tp->mss_cache).
pub fn mss(id: i32) -> Option<u32> {
    STATE.lock().get(id).ok().map(|t| t.mss)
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

/// The pending error, cleared.
pub fn take_error(id: i32) -> Option<Errno> {
    STATE.lock().get(id).ok().and_then(|t| t.error.take())
}

/// SO_KEEPALIVE and its times (Linux tcp_set_keepalive(),
/// tcp_sock_set_keepidle()): the receive thread looks at them once a second
/// at least, which is their unit.
pub fn set_keepalive(id: i32, keep: Option<Keep>) {
    let mut st = STATE.lock();
    let Ok(t) = st.get(id) else {
        return;
    };
    let now = clock::uptime_ms();
    let net = t.sysctl().keep;
    let idle = |k: Keep| k.or(net).idle_ms();
    match (t.keep, keep) {
        (_, None) => t.keep_at = None,
        (_, _) if matches!(t.state, State::Closed | State::TimeWait) => {}
        (None, Some(k)) => t.keep_at = Some(now.wrapping_add(idle(k))),
        (Some(old), Some(k)) if idle(old) != idle(k) => {
            t.keep_at = Some(now.wrapping_add(idle(k).saturating_sub(now.wrapping_sub(t.heard))));
        }
        _ => {}
    }
    t.keep = keep;
}

/// TCP_USER_TIMEOUT: its timers see it the next time.
pub fn set_user_timeout(id: i32, ms: u32) {
    if let Ok(t) = STATE.lock().get(id) {
        t.user_timeout = ms;
    }
}

/// Linux tcp_shutdown(SEND_SHUTDOWN): a FIN after the queued data.
pub fn shutdown(net: &Net, id: i32) -> Result {
    let mut out = Outbox::new(Some(net));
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
        let now = clock::uptime_ms();
        output::output(t, now, &mut out);
        out.kick(st.expect_timer(now));
    }
    out.flush();
    Ok(())
}

/// Linux tcp_close(): the socket lets the connection go. Unread data
/// resets it; otherwise it ends with a FIN on its own.
pub fn close(id: i32) {
    let mut out = Outbox::new(None);
    {
        let mut st = STATE.lock();
        let i = slot_of(id);
        let Ok(t) = st.get(id) else {
            return;
        };
        t.owned = false;
        t.waker = None;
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
                State::TimeWait => t.rx.release(),
                _ => {}
            }
            output::output(t, now, &mut out);
        }
        st.reap(i);
        out.kick(st.expect_timer(now));
    }
    out.flush();
}

/// The namespace `net` ends: what is left of its connections goes (Linux
/// inet_twsk_purge()).
pub fn purge(net: NetId) {
    let mut st = STATE.lock();
    for i in 0..st.conns_ref().len() {
        if st.conns_ref()[i].as_ref().is_some_and(|t| t.net == net) {
            st.free(i);
        }
    }
}

/// The timers of every connection; how long until the next look at them.
/// For the receive thread, which sleeps until then.
pub fn tick() -> u32 {
    let now = clock::uptime_ms();
    let mut next = TICK_MAX_MS;
    let mut out = Outbox::new(None);
    {
        let mut st = STATE.lock();
        for i in 0..st.conns().len() {
            let Some(t) = st.conns()[i].as_mut() else {
                continue;
            };
            if t.deadline.is_some_and(|d| due(now, d)) {
                out.wake(t.waker);
                st.free(i);
                continue;
            }
            if t.rexmit_at.is_some_and(|at| due(now, at)) {
                output::timeout(t, now, &mut out);
            }
            if t.keep_at.is_some_and(|at| due(now, at)) {
                output::keepalive(t, now, &mut out);
            }
            if t.state == State::Closed && t.listener != 0 {
                st.free(i);
                continue;
            }
            st.reap(i);
            let Some(t) = st.conns()[i].as_ref() else {
                continue;
            };
            for at in [t.rexmit_at, t.deadline, t.keep_at].into_iter().flatten() {
                next = next.min(at.wrapping_sub(now).min(TICK_MAX_MS));
            }
        }
        if core::mem::take(&mut st.moved) {
            next = next.min(RTO_MIN);
        }
        next = next.max(1);
        st.timer_at = now.wrapping_add(next);
    }
    out.flush();
    next
}

/// A connection for /proc/net/tcp: (laddr, lport, raddr, rport, Linux
/// TCP_* state) of the id.
pub fn info(id: i32) -> Option<(Ip, u16, Ip, u16, u8)> {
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
