// SPDX-License-Identifier: GPL-3.0-only
//! TCP segments out (Linux tcp_output.c, tcp_timer.c): what the windows
//! allow, the SYN and FIN, the retransmission timeout and resets.

use super::{seq_le, seq_lt, State, Tcb, IPPROTO_TCP, ORPHAN_RETRIES, RTO_MAX, RTO_MIN, SYNACK_RETRIES};
use crate::errno::ETIMEDOUT;
use crate::inet::{self, Ip};
use crate::net::{Bytes, Dev, Net, NetRef, PacketBuf, HEADROOM};
use crate::socket::Waker;

pub const FIN: u8 = 0x01;
pub const SYN: u8 = 0x02;
pub const RST: u8 = 0x04;
pub const PSH: u8 = 0x08;
pub const ACK: u8 = 0x10;
const HDR_LEN: usize = 20;
/// Where the checksum is in the header.
const SUM_AT: usize = 16;
const OUT_MAX: usize = 48;
/// Sockets an Outbox wakes after sending; a segment touches two at most.
const WAKE_MAX: usize = 8;

/// Bytes before a queued segment: its source and destination address, and
/// the interface it leaves by.
const ADDRS: usize = 36;

/// The header of a segment, its data the tail, and, in front of it, the
/// addresses it goes between. Kept in
/// the buffer, not beside it: the Outbox lives on the kernel stack of
/// every TCP path, and 48 address pairs there would add 1.5 KiB to it.
struct Seg(PacketBuf);

impl Seg {
    fn new(oif: i32, src: Ip, dst: Ip, hlen: usize) -> Option<Self> {
        let mut buf = PacketBuf::with_room(HEADROOM, ADDRS + hlen).ok()?;
        let b = buf.as_mut_slice();
        b[..16].copy_from_slice(&src.0);
        b[16..32].copy_from_slice(&dst.0);
        b[32..ADDRS].copy_from_slice(&oif.to_ne_bytes());
        Some(Self(buf))
    }

    fn send(mut self, dev: Dev<'_>) {
        let (src, dst) = self.ends();
        self.0.pull(ADDRS);
        let _ = inet::send_segment(dev, src, dst, IPPROTO_TCP, self.0, SUM_AT, crate::ipv4::TxOpt::KERNEL);
    }

    /// The TCP header.
    fn tcp(&mut self) -> &mut [u8] {
        &mut self.0.as_mut_slice()[ADDRS..]
    }

    fn oif(&self) -> i32 {
        let b = self.0.as_slice();
        i32::from_ne_bytes([b[32], b[33], b[34], b[35]])
    }

    fn ends(&self) -> (Ip, Ip) {
        let b = self.0.as_slice();
        let ip = |at: usize| {
            let mut a = [0u8; 16];
            a.copy_from_slice(&b[at..at + 16]);
            Ip(a)
        };
        (ip(0), ip(16))
    }
}

/// Segments built under the table lock, sent once it is released, and
/// the sockets that see a change, woken after that.
pub struct Outbox<'n> {
    /// The namespace of all of them; None: each segment brings its own.
    net: Option<&'n Net>,
    segs: [Option<(Option<NetRef>, Seg)>; OUT_MAX],
    n: usize,
    wakers: [Option<Waker>; WAKE_MAX],
    /// The receive thread has to look at the timers.
    kick: bool,
}

impl<'n> Outbox<'n> {
    pub fn new(net: Option<&'n Net>) -> Self {
        Self { net, segs: [const { None }; OUT_MAX], n: 0, wakers: [None; WAKE_MAX], kick: false }
    }

    pub fn full(&self) -> bool {
        self.n == OUT_MAX
    }

    /// The socket of `w` (none: no socket holds the connection) may see a
    /// change: wake its waiters after sending. Past WAKE_MAX sockets, at
    /// once: a wake takes no lock the table lock orders before.
    pub fn wake(&mut self, w: Option<Waker>) {
        let Some(w) = w else {
            return;
        };
        match self.wakers.iter_mut().find(|s| s.is_none() || **s == Some(w)) {
            Some(slot) => *slot = Some(w),
            None => w.wake(),
        }
    }

    /// Wake the receive thread after sending, when `late` (what
    /// Tcp::expect_timer() says).
    pub fn kick(&mut self, late: bool) {
        self.kick |= late;
    }

    /// `net`: the namespace of the segment's connection, while it has one.
    fn push(&mut self, net: Option<&NetRef>, seg: Seg) {
        if self.n < OUT_MAX {
            let own = if self.net.is_none() { net.cloned() } else { None };
            self.segs[self.n] = Some((own, seg));
            self.n += 1;
        }
    }

    pub fn flush(mut self) {
        let shared = self.net;
        // They mostly leave by one device.
        let mut last = None;
        for (own, seg) in self.segs[..self.n].iter_mut().filter_map(Option::take) {
            let Some(net) = shared else {
                if let Some(dev) = own.as_ref().and_then(|n| n.dev_by_index(seg.oif())) {
                    seg.send(dev.get());
                }
                continue;
            };
            if last.as_ref().is_none_or(|(oif, _)| *oif != seg.oif()) {
                last = net.dev_by_index(seg.oif()).map(|d| (seg.oif(), d));
            }
            if let Some((_, dev)) = &last {
                seg.send(dev.get());
            }
        }
        for w in self.wakers.iter().flatten() {
            w.wake();
        }
        if self.kick {
            crate::net_core::kick();
        }
    }
}

/// One segment of `t` from `seq`, with `data` of the send queue. False when
/// it could not be built.
fn segment(t: &mut Tcb, seq: u32, flags: u8, data: Option<Bytes>, out: &mut Outbox<'_>) -> bool {
    if out.full() {
        return false;
    }
    let syn = flags & SYN != 0;
    let opt = if syn { 8 } else { 0 };
    let hlen = HDR_LEN + opt;
    let Some(mut seg) = Seg::new(t.oif, t.laddr, t.raddr, hlen) else {
        return false;
    };
    let wnd = t.rcv_window();
    let field = if syn { wnd.min(65535) } else { (wnd >> t.rcv_wscale).min(65535) };
    let shift = if syn { 0 } else { t.rcv_wscale };
    t.rcv_adv = t.rcv_nxt.wrapping_add(field << shift);
    let b = seg.tcp();
    b[0..2].copy_from_slice(&t.lport.to_be_bytes());
    b[2..4].copy_from_slice(&t.rport.to_be_bytes());
    b[4..8].copy_from_slice(&seq.to_be_bytes());
    let ack = if flags & ACK != 0 { t.rcv_nxt } else { 0 };
    b[8..12].copy_from_slice(&ack.to_be_bytes());
    b[12] = ((hlen / 4) as u8) << 4;
    b[13] = flags;
    b[14..16].copy_from_slice(&(field as u16).to_be_bytes());
    if syn {
        // MSS, then a NOP and the window scale (RFC 7323), when ours is.
        b[20] = 2;
        b[21] = 4;
        b[22..24].copy_from_slice(&(t.adv_mss as u16).to_be_bytes());
        b[24] = 1;
        if t.rcv_wscale != 0 || t.state == State::SynSent {
            b[25] = 3;
            b[26] = 3;
            b[27] = t.rcv_wscale;
        } else {
            b[25..28].copy_from_slice(&[1, 1, 1]);
        }
    }
    if let Some(data) = data {
        seg.0.set_tail(data);
    }
    out.push(t.hold.as_ref(), seg);
    if flags & ACK != 0 {
        t.ack_now = false;
    }
    true
}

fn arm(t: &mut Tcb, now: u32) {
    if t.rexmit_at.is_none() {
        t.rexmit_at = Some(now.wrapping_add(t.rto));
    }
}

fn sent(t: &mut Tcb, upto: u32, now: u32) {
    if seq_lt(t.max_sent, upto) {
        // Karn: time only a segment sent for the first time.
        if t.rtt_sample.is_none() {
            t.rtt_sample = Some((upto, now));
        }
        t.max_sent = upto;
    }
    t.nxt = upto;
    arm(t, now);
}

/// Linux tcp_write_xmit(): what the state and the windows allow, then a
/// bare ACK if one is owed and nothing carried it.
pub fn output(t: &mut Tcb, now: u32, out: &mut Outbox<'_>) {
    match t.state {
        State::SynSent | State::SynRcvd if t.nxt == t.iss => {
            let flags = if t.state == State::SynSent { SYN } else { SYN | ACK };
            if segment(t, t.iss, flags, None, out) {
                sent(t, t.iss.wrapping_add(1), now);
            }
        }
        State::Established
        | State::CloseWait
        | State::FinWait1
        | State::Closing
        | State::LastAck => send_data(t, now, out),
        _ => {}
    }
    if t.ack_now && t.synced() {
        segment(t, t.nxt, ACK, None, out);
    }
}

fn send_data(t: &mut Tcb, now: u32, out: &mut Outbox<'_>) {
    let win = t.wnd.min(t.cwnd);
    loop {
        let off = t.nxt.wrapping_sub(t.tx_seq) as usize;
        if off >= t.tx.len() {
            break;
        }
        let unsent = t.tx.len() - off;
        let in_flight = t.nxt.wrapping_sub(t.una);
        if in_flight >= win {
            // A zero window: the timer probes it (Linux tcp_probe_timer).
            if t.wnd == 0 {
                arm(t, now);
            }
            return;
        }
        let room = (win - in_flight) as usize;
        if room < unsent.min(t.mss as usize) && in_flight != 0 {
            // Not in crumbs as the window opens (RFC 9293 3.8.6.2.1, Linux
            // tcp_snd_wnd_test()): the ACK of what is in flight opens more.
            return;
        }
        // Up to the end of the buffer, unless little of it is left.
        let Some(data) = t.tx.cut(off, room.min(t.mss as usize)) else {
            return;
        };
        let n = data.len();
        let flags = if n == unsent { ACK | PSH } else { ACK };
        if !segment(t, t.nxt, flags, Some(data), out) {
            return;
        }
        sent(t, t.nxt.wrapping_add(n as u32), now);
    }
    if t.fin_queued && t.nxt == t.fin_seq() && segment(t, t.nxt, FIN | ACK, None, out) {
        sent(t, t.fin_seq().wrapping_add(1), now);
    }
}

/// Send again the first segment not acknowledged (fast retransmit).
pub fn retransmit_head(t: &mut Tcb, out: &mut Outbox<'_>) {
    t.rtt_sample = None;
    let off = t.una.wrapping_sub(t.tx_seq) as usize;
    if off < t.tx.len() {
        // Only what was sent: the ACK of a byte past max_sent is refused.
        let flight = t.max_sent.wrapping_sub(t.una);
        if let Some(data) = t.tx.cut(off, t.mss.min(flight) as usize) {
            segment(t, t.una, ACK, Some(data), out);
        }
    } else if t.fin_queued && t.una == t.fin_seq() {
        segment(t, t.una, FIN | ACK, None, out);
    }
}

/// Linux tcp_model_timeout(): how long `retries` retransmissions take from
/// the first one on, starting at RTO_MIN.
const fn model_timeout(retries: u8) -> u32 {
    let doubled = (RTO_MAX / RTO_MIN).ilog2();
    let n = retries as u32;
    if n <= doubled {
        ((2 << n) - 1) * RTO_MIN
    } else {
        ((2 << doubled) - 1) * RTO_MIN + (n - doubled) * RTO_MAX
    }
}

/// A segment that the peer has to answer, and that takes no sequence number
/// (Linux tcp_xmit_probe_skb()).
fn probe(t: &mut Tcb, out: &mut Outbox<'_>) -> bool {
    t.probes = t.probes.saturating_add(1);
    segment(t, t.una.wrapping_sub(1), ACK, None, out)
}

fn give_up(t: &mut Tcb, out: &mut Outbox<'_>) {
    t.abort(ETIMEDOUT);
    out.wake(t.waker);
}

/// TCP_USER_TIMEOUT has passed since `since`.
fn user_timed_out(t: &Tcb, since: u32, now: u32) -> bool {
    t.user_timeout != 0 && now.wrapping_sub(since) >= t.user_timeout
}

/// The next timer, which TCP_USER_TIMEOUT counted from `since` may cut short
/// (Linux tcp_clamp_rto_to_user_timeout()).
fn arm_backoff(t: &mut Tcb, since: u32, now: u32) {
    t.rto = (t.rto * 2).min(RTO_MAX);
    let wait = match t.user_timeout {
        0 => t.rto,
        limit => t.rto.min(limit.saturating_sub(now.wrapping_sub(since)).max(1)),
    };
    t.rexmit_at = Some(now.wrapping_add(wait));
}

/// Linux tcp_retransmit_timer() and tcp_probe_timer().
pub fn timeout(t: &mut Tcb, now: u32, out: &mut Outbox<'_>) {
    t.rexmit_at = None;
    let orphan = !t.owned && t.listener == 0;
    let sysctl = t.sysctl();
    let limit = match (orphan, sysctl.orphan_retries) {
        (false, _) => sysctl.retries2,
        (true, 0) if t.rto < RTO_MAX => ORPHAN_RETRIES,
        (true, n) => n,
    };
    let waiting = (t.una.wrapping_sub(t.tx_seq) as usize) < t.tx.len();
    if t.una == t.max_sent && !(t.wnd == 0 && waiting) {
        t.zero_since = None;
        return;
    }
    if t.wnd == 0 && t.synced() {
        // Alive for as long as it answers, however long the window is zero.
        // TCP_USER_TIMEOUT counts all the same.
        let since = *t.zero_since.get_or_insert(now);
        if t.probes >= limit || user_timed_out(t, since, now) {
            return give_up(t, out);
        }
        arm_backoff(t, since, now);
        t.nxt = t.una;
        t.rtt_sample = None;
        if waiting {
            // What was in flight goes again once it opens.
            probe(t, out);
        } else {
            t.probes += 1;
            output(t, now, out);
        }
        return;
    }
    let lost = if !t.synced() {
        let limit = if t.listener == 0 { sysctl.syn_retries } else { SYNACK_RETRIES };
        t.retries >= limit || (t.retries != 0 && user_timed_out(t, t.lost_at, now))
    } else if t.user_timeout != 0 {
        t.retries != 0 && user_timed_out(t, t.lost_at, now)
    } else {
        t.retries != 0 && now.wrapping_sub(t.lost_at) >= model_timeout(limit)
    };
    if lost {
        return give_up(t, out);
    }
    if t.retries == 0 {
        t.lost_at = now;
    }
    t.retries = t.retries.saturating_add(1);
    // RFC 5681 (4): one segment, and go back to the first lost.
    let flight = t.max_sent.wrapping_sub(t.una);
    t.ssthresh = (flight / 2).max(2 * t.mss);
    t.cwnd = t.mss;
    t.in_recovery = false;
    t.dupacks = 0;
    t.nxt = t.una;
    t.rtt_sample = None;
    let since = t.lost_at;
    arm_backoff(t, since, now);
    output(t, now, out);
}

/// Linux tcp_keepalive_timer(): an idle peer is probed, and the connection
/// reset once `count` probes in a row had no answer.
pub fn keepalive(t: &mut Tcb, now: u32, out: &mut Outbox<'_>) {
    let Some(k) = t.keep else {
        t.keep_at = None;
        return;
    };
    let k = k.or(t.sysctl().keep);
    let idle = k.idle_ms();
    let quiet = now.wrapping_sub(t.heard);
    // What is not acknowledged has a timer of its own.
    let busy = t.una != t.max_sent || t.tx.len() != 0 || !t.synced();
    let next = if busy {
        idle
    } else if quiet < idle {
        idle - quiet
    } else if match t.user_timeout {
        0 => t.probes >= k.count,
        _ => t.probes != 0 && user_timed_out(t, t.heard, now),
    } {
        reset(t, out);
        return give_up(t, out);
    } else {
        probe(t, out);
        k.interval_ms()
    };
    t.keep_at = Some(now.wrapping_add(next));
}

/// RST of a connection we drop (Linux tcp_send_active_reset()).
pub fn reset(t: &mut Tcb, out: &mut Outbox<'_>) {
    if t.synced() || t.state == State::SynRcvd {
        segment(t, t.nxt, RST | ACK, None, out);
    }
    out.wake(t.waker);
}

/// A bare RST at `seq` (Linux tcp_v4_send_reset() for a connection).
pub fn rst_at(t: &mut Tcb, seq: u32, out: &mut Outbox<'_>) {
    segment(t, seq, RST, None, out);
}

/// Linux tcp_v4_send_reset(), tcp_v6_send_reset(): the answer to a
/// segment no connection takes. `seg` starts with its TCP header; it has
/// `len` bytes of data.
pub fn reset_reply(oif: i32, src: Ip, dst: Ip, seg: &[u8], len: usize, out: &mut Outbox<'_>) {
    let flags = seg[13];
    if flags & RST != 0 || out.full() {
        return;
    }
    let Some(mut reply) = Seg::new(oif, dst, src, HDR_LEN) else {
        return;
    };
    let b = reply.tcp();
    b[0..2].copy_from_slice(&seg[2..4]);
    b[2..4].copy_from_slice(&seg[0..2]);
    if flags & ACK != 0 {
        b[4..8].copy_from_slice(&seg[8..12]);
        b[13] = RST;
    } else {
        let seq = u32::from_be_bytes([seg[4], seg[5], seg[6], seg[7]]);
        let len = len as u32
            + u32::from(flags & SYN != 0)
            + u32::from(flags & FIN != 0);
        b[8..12].copy_from_slice(&seq.wrapping_add(len).to_be_bytes());
        b[13] = RST | ACK;
    }
    b[12] = 5 << 4;
    out.push(None, reply);
}

/// True when `ack` is within what we sent and not yet acknowledged.
pub fn ack_new(t: &Tcb, ack: u32) -> bool {
    seq_lt(t.una, ack) && seq_le(ack, t.max_sent)
}
