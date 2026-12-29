// SPDX-License-Identifier: GPL-3.0-only
//! TCP segments in (Linux tcp_ipv4.c, tcp_ipv6.c, tcp_input.c; RFC 9293
//! 3.10.7).

use super::output::{self, Outbox, ACK, FIN, RST, SYN};
use super::{seq_le, seq_lt, State, Tcb, Tcp, STATE, WSCALE};
use crate::clock;
use crate::errno::{ECONNREFUSED, ECONNRESET, EPIPE};
use crate::inet::{self, Ip};
use crate::net::{Dev, PacketBuf};

struct Seg<'a> {
    seq: u32,
    ack: u32,
    flags: u8,
    wnd: u32,
    data: &'a [u8],
    /// What `data` is of.
    packet: &'a PacketBuf,
    mss: Option<u16>,
    wscale: Option<u8>,
}

impl Seg<'_> {
    fn has(&self, f: u8) -> bool {
        self.flags & f != 0
    }

    /// Sequence space taken: data, SYN and FIN.
    fn len(&self) -> u32 {
        self.data.len() as u32 + u32::from(self.has(SYN)) + u32::from(self.has(FIN))
    }
}

fn parse<'a>(b: &'a [u8], packet: &'a PacketBuf) -> Option<Seg<'a>> {
    if b.len() < 20 {
        return None;
    }
    let hlen = usize::from(b[12] >> 4) * 4;
    if hlen < 20 || hlen > b.len() {
        return None;
    }
    let mut seg = Seg {
        seq: u32::from_be_bytes([b[4], b[5], b[6], b[7]]),
        ack: u32::from_be_bytes([b[8], b[9], b[10], b[11]]),
        flags: b[13],
        wnd: u32::from(u16::from_be_bytes([b[14], b[15]])),
        // The data is behind the header or, all of it, in the tail.
        data: packet.tail().map_or(&b[hlen..], |t| t),
        packet,
        mss: None,
        wscale: None,
    };
    let mut opt = &b[20..hlen];
    while let [kind, rest @ ..] = opt {
        match *kind {
            0 => break,
            1 => opt = rest,
            _ => {
                let len = usize::from(*rest.first()?);
                if len < 2 || len > opt.len() {
                    break;
                }
                match (*kind, len) {
                    (2, 4) => seg.mss = Some(u16::from_be_bytes([opt[2], opt[3]])),
                    (3, 3) => seg.wscale = Some(opt[2].min(14)),
                    _ => {}
                }
                opt = &opt[len..];
            }
        }
    }
    Some(seg)
}

/// Linux tcp_v4_rcv(), tcp_v6_rcv(): `b` is the segment, from `src` to
/// `dst` (IPv4 ones v4-mapped), in `packet`.
pub fn rcv(dev: Dev<'_>, b: &[u8], src: Ip, dst: Ip, packet: &PacketBuf) {
    let v4 = dst.is_v4mapped();
    let not_unicast = dst.is_multicast() || (v4 && crate::ipv4::is_broadcast(dev.net(), dst.v4_addr()));
    if not_unicast || (packet.partial().is_none() && inet::l4_checksum(super::IPPROTO_TCP, b, src, dst) != 0) {
        dev.count_rx_dropped();
        return;
    }
    let Some(seg) = parse(b, packet) else {
        dev.count_rx_dropped();
        return;
    };
    let sport = u16::from_be_bytes([b[0], b[1]]);
    let dport = u16::from_be_bytes([b[2], b[3]]);
    let now = clock::uptime_ms();
    let mut out = Outbox::new(Some(dev.net()));
    {
        let mut st = STATE.lock();
        let mut found = st.find(dev.net().id(), src, sport, dport);
        // RFC 9293 3.10.7.4: a new SYN may reopen a TIME_WAIT.
        if let Some(i) = found {
            let reopen = st.conns()[i].as_ref().is_some_and(|t| {
                t.state == State::TimeWait && seg.has(SYN) && !seg.has(ACK) && seq_lt(t.rcv_nxt, seg.seq)
            });
            if reopen {
                st.free(i);
                found = None;
            }
        }
        match found {
            Some(i) => {
                if let Some(t) = st.conns()[i].as_mut() {
                    segment(t, &seg, now, &mut out);
                }
                // Its listener's accept() may take it now (Linux
                // sk_data_ready on the listener).
                out.wake(st.listener_waker(i));
                if st.conns()[i].as_ref().is_some_and(|t| t.state == State::Closed && t.listener != 0)
                {
                    st.free(i);
                } else {
                    st.reap(i);
                }
            }
            None => {
                let ends = (src, sport, dst, dport);
                if !passive_open(&mut st, dev, ends, &seg, now, &mut out) {
                    output::reset_reply(dev.ifindex(), src, dst, b, seg.data.len(), &mut out);
                }
            }
        }
        out.kick(st.expect_timer(now));
    }
    out.flush();
}

/// Linux tcp_conn_request(): a SYN for a listener with room makes a
/// connection in SYN_RCVD and answers it. False: nobody listens.
fn passive_open(
    st: &mut Tcp,
    dev: Dev<'_>,
    (src, sport, dst, dport): (Ip, u16, Ip, u16),
    seg: &Seg,
    now: u32,
    out: &mut Outbox<'_>,
) -> bool {
    let Some(lid) = st.listener_for(dev.net().id(), dport, dst.is_v4mapped()) else {
        return false;
    };
    let Some(backlog) = st.listener(lid).map(|l| l.backlog) else {
        return false;
    };
    if !seg.has(SYN) || seg.has(ACK) || seg.has(RST) {
        // A stray ACK to a listener is answered with RST.
        return seg.has(RST);
    }
    // A full queue drops the SYN; the peer tries again (Linux).
    if st.queued(lid) > backlog {
        return true;
    }
    let Some(i) = st.slot() else {
        return true;
    };
    let mut t = Tcb::new(dev, dst, src, sport, dport);
    t.state = State::SynRcvd;
    t.listener = lid;
    st.accept_seq = st.accept_seq.wrapping_add(1);
    t.accept_order = st.accept_seq;
    t.rcv_nxt = seg.seq.wrapping_add(1);
    t.wl1 = seg.seq;
    t.wnd = seg.wnd;
    syn_options(&mut t, seg);
    output::output(&mut t, now, out);
    st.install(i, t);
    true
}

/// What the peer's SYN says: its MSS and whether both scale windows.
fn syn_options(t: &mut Tcb, seg: &Seg) {
    t.mss = t.mss.min(u32::from(seg.mss.unwrap_or(536)).max(64));
    t.cwnd = 10 * t.mss;
    match seg.wscale {
        Some(s) => {
            t.snd_wscale = s;
            t.rcv_wscale = WSCALE;
        }
        None => {
            t.snd_wscale = 0;
            t.rcv_wscale = 0;
        }
    }
}

/// RFC 9293 3.10.7.4: is any of the segment within our window?
fn acceptable(t: &Tcb, seg: &Seg) -> bool {
    let wnd = t.rcv_window();
    let end = t.rcv_nxt.wrapping_add(wnd);
    let in_wnd = |s: u32| seq_le(t.rcv_nxt, s) && seq_lt(s, end);
    match (seg.len(), wnd) {
        (0, 0) => seg.seq == t.rcv_nxt,
        (0, _) => in_wnd(seg.seq),
        (_, 0) => false,
        (n, _) => in_wnd(seg.seq) || in_wnd(seg.seq.wrapping_add(n - 1)),
    }
}

fn segment(t: &mut Tcb, seg: &Seg, now: u32, out: &mut Outbox<'_>) {
    match t.state {
        State::SynSent => syn_sent(t, seg, now, out),
        State::Closed => {}
        State::TimeWait => {
            if seg.has(RST) {
                t.state = State::Closed;
                t.deadline = Some(now);
                out.wake(t.waker);
            } else if seg.has(FIN) {
                // The peer did not hear our last ACK.
                t.ack_now = true;
                output::output(t, now, out);
                t.deadline = Some(now.wrapping_add(super::TIME_WAIT_MS));
            }
        }
        _ => synchronized(t, seg, now, out),
    }
}

/// RFC 9293 3.10.7.3.
fn syn_sent(t: &mut Tcb, seg: &Seg, now: u32, out: &mut Outbox<'_>) {
    let ack_ok = seg.has(ACK) && output::ack_new(t, seg.ack);
    if seg.has(ACK) && !ack_ok {
        if !seg.has(RST) {
            output::rst_at(t, seg.ack, out);
        }
        return;
    }
    if seg.has(RST) {
        if ack_ok {
            t.abort(ECONNREFUSED);
            out.wake(t.waker);
        }
        return;
    }
    if !seg.has(SYN) || !ack_ok {
        // A simultaneous open is not supported: wait for SYN-ACK.
        return;
    }
    t.rcv_nxt = seg.seq.wrapping_add(1);
    syn_options(t, seg);
    t.una = seg.ack;
    t.nxt = seg.ack;
    t.wnd = seg.wnd;
    t.wl1 = seg.seq;
    t.wl2 = seg.ack;
    rtt_ack(t, seg.ack, now);
    t.state = State::Established;
    t.heard = now;
    t.retries = 0;
    t.rexmit_at = None;
    t.ack_now = true;
    output::output(t, now, out);
    out.wake(t.waker);
}

fn rtt_ack(t: &mut Tcb, ack: u32, now: u32) {
    if let Some((upto, sent)) = t.rtt_sample {
        if seq_le(upto, ack) {
            t.rtt_update(now.wrapping_sub(sent).max(1));
            t.rtt_sample = None;
        }
    }
}

fn synchronized(t: &mut Tcb, seg: &Seg, now: u32, out: &mut Outbox<'_>) {
    if !acceptable(t, seg) {
        if !seg.has(RST) {
            t.ack_now = true;
            output::output(t, now, out);
        }
        return;
    }
    if seg.has(RST) {
        // RFC 5961 3.2: only an exact RST resets; others get an ACK.
        if seg.seq != t.rcv_nxt {
            t.ack_now = true;
            output::output(t, now, out);
            return;
        }
        let err = if t.state == State::CloseWait { EPIPE } else { ECONNRESET };
        t.abort(err);
        out.wake(t.waker);
        return;
    }
    if seg.has(SYN) {
        if t.state == State::SynRcvd && seg.seq.wrapping_add(1) == t.rcv_nxt {
            // The SYN again: our SYN-ACK was lost.
            t.nxt = t.iss;
        } else {
            // RFC 5961 4.2: a challenge ACK.
            t.ack_now = true;
        }
        output::output(t, now, out);
        return;
    }
    if !seg.has(ACK) {
        return;
    }
    if t.state == State::SynRcvd {
        if !output::ack_new(t, seg.ack) {
            output::rst_at(t, seg.ack, out);
            return;
        }
        t.state = State::Established;
        t.wnd = seg.wnd << t.snd_wscale;
        t.wl1 = seg.seq;
        t.wl2 = seg.ack;
        out.wake(t.waker);
    }
    if seq_lt(t.max_sent, seg.ack) {
        // It acknowledges what we never sent.
        t.ack_now = true;
        output::output(t, now, out);
        return;
    }
    if seq_le(t.una, seg.ack) || !seg.data.is_empty() {
        t.heard = now;
        t.probes = 0;
    }
    let wnd = seg.wnd << t.snd_wscale;
    if output::ack_new(t, seg.ack) {
        acked(t, seg.ack, now, out);
    } else if seg.ack == t.una
        && seg.data.is_empty()
        && !seg.has(FIN)
        && wnd == t.wnd
        && t.una != t.max_sent
    {
        dupack(t, now, out);
    }
    if seq_lt(t.wl1, seg.seq) || (t.wl1 == seg.seq && seq_le(t.wl2, seg.ack)) {
        if wnd > t.wnd {
            out.wake(t.waker);
        }
        if wnd != 0 {
            t.zero_since = None;
        }
        t.wnd = wnd;
        t.wl1 = seg.seq;
        t.wl2 = seg.ack;
    }
    if t.fin_acked() {
        match t.state {
            State::FinWait1 => {
                t.state = State::FinWait2;
                if !t.owned {
                    t.deadline = Some(now.wrapping_add(super::FIN_TIMEOUT_MS));
                }
            }
            State::Closing => t.time_wait(now),
            State::LastAck => {
                t.state = State::Closed;
                t.rexmit_at = None;
                out.wake(t.waker);
                return;
            }
            _ => {}
        }
    }
    data(t, seg, now, out);
    output::output(t, now, out);
}

/// Linux tcp_clean_rtx_queue() and tcp_cong_avoid(): `ack` is new.
fn acked(t: &mut Tcb, ack: u32, now: u32, out: &mut Outbox<'_>) {
    let n = ack.wrapping_sub(t.una);
    if seq_lt(t.tx_seq, ack) {
        let data = (ack.wrapping_sub(t.tx_seq) as usize).min(t.tx.len());
        t.tx.consume(data);
        t.tx_seq = t.tx_seq.wrapping_add(data as u32);
    }
    rtt_ack(t, ack, now);
    t.una = ack;
    if seq_lt(t.nxt, ack) {
        t.nxt = ack;
    }
    t.retries = 0;
    t.dupacks = 0;
    if t.in_recovery {
        if seq_le(t.recover, ack) {
            t.in_recovery = false;
            t.cwnd = t.ssthresh;
        } else {
            // RFC 6582: a partial ACK, the next hole goes now.
            output::retransmit_head(t, out);
            t.cwnd = t.cwnd.saturating_sub(n) + t.mss;
        }
    } else if t.cwnd < t.ssthresh {
        t.cwnd += n.min(t.mss);
    } else {
        t.cwnd += (t.mss * t.mss / t.cwnd).max(1);
    }
    t.rexmit_at = if t.una == t.max_sent { None } else { Some(now.wrapping_add(t.rto)) };
    out.wake(t.waker);
}

/// RFC 5681 3.2: the third duplicate ACK retransmits.
fn dupack(t: &mut Tcb, _now: u32, out: &mut Outbox<'_>) {
    t.dupacks = t.dupacks.saturating_add(1);
    if t.in_recovery {
        t.cwnd += t.mss;
    } else if t.dupacks == 3 {
        let flight = t.max_sent.wrapping_sub(t.una);
        t.ssthresh = (flight / 2).max(2 * t.mss);
        t.recover = t.max_sent;
        t.in_recovery = true;
        output::retransmit_head(t, out);
        t.cwnd = t.ssthresh + 3 * t.mss;
    }
}

/// RFC 9293 3.10.7.4 seventh and eighth: the text, then the FIN.
fn data(t: &mut Tcb, seg: &Seg, now: u32, out: &mut Outbox<'_>) {
    let fin_at = seg.seq.wrapping_add(seg.data.len() as u32);
    if !seg.data.is_empty()
        && matches!(t.state, State::Established | State::FinWait1 | State::FinWait2)
    {
        if !t.owned && t.listener == 0 {
            // Data for a socket that is gone (Linux tcp_rcv_state_process);
            // one still waiting in the accept queue keeps it for accept().
            output::rst_at(t, t.nxt, out);
            t.abort(ECONNRESET);
            return;
        }
        let mut d = seg.data;
        let mut seq = seg.seq;
        if seq_lt(seq, t.rcv_nxt) {
            let skip = (t.rcv_nxt.wrapping_sub(seq) as usize).min(d.len());
            d = &d[skip..];
            seq = t.rcv_nxt;
        }
        let off = seq.wrapping_sub(t.rcv_nxt) as usize;
        let room = t.rx.free();
        if off < room && !d.is_empty() {
            let d = seg.packet.share(&d[..d.len().min(room - off)]);
            if off == 0 {
                let mut next = Some(d);
                while let Some(d) = next {
                    let n = d.len() as u32;
                    if !t.rx.push(d) {
                        break;
                    }
                    t.rcv_nxt = t.rcv_nxt.wrapping_add(n);
                    next = t.ooo.next(t.rcv_nxt);
                }
                out.wake(t.waker);
            } else {
                t.ooo.add(t.rcv_nxt, seq, d);
            }
        }
        t.ack_now = true;
    }
    if seg.has(FIN) && fin_at == t.rcv_nxt && !t.peer_fin {
        t.rcv_nxt = t.rcv_nxt.wrapping_add(1);
        t.peer_fin = true;
        t.ack_now = true;
        out.wake(t.waker);
        match t.state {
            State::SynRcvd | State::Established => t.state = State::CloseWait,
            State::FinWait1 if t.fin_acked() => t.time_wait(now),
            State::FinWait1 => t.state = State::Closing,
            State::FinWait2 => t.time_wait(now),
            _ => {}
        }
    }
}
