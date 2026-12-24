// SPDX-License-Identifier: GPL-3.0-only
//! rtnetlink (Linux net/core/rtnetlink.c, devinet.c): the requests a
//! NETLINK_ROUTE socket writes, parsed from untrusted bytes, and the
//! answers getifaddrs(3), `ip link` and `ip addr` read:
//! RTM_GETLINK and RTM_GETADDR, dumped or for one interface. Anything else
//! is answered with an NLMSG_ERROR of EOPNOTSUPP. Written in Rust so a
//! malformed length can only end the parse, never read past the request.

use crate::errno::{Errno, Result, EINVAL, ENODEV, EOPNOTSUPP};
use crate::netlink::{self, AddrInfo, LinkInfo, Sink};

const NLMSG_HDRLEN: usize = 16;
const NLMSG_ERROR: u16 = 2;
const NLMSG_DONE: u16 = 3;
const NLM_F_REQUEST: u16 = 0x1;
const NLM_F_MULTI: u16 = 0x2;
const NLM_F_ACK: u16 = 0x4;
const NLM_F_DUMP: u16 = 0x300;
const RTM_NEWLINK: u16 = 16;
const RTM_GETLINK: u16 = 18;
const RTM_NEWADDR: u16 = 20;
const RTM_GETADDR: u16 = 22;
const AF_UNSPEC: u8 = 0;
const AF_INET: u8 = 2;
const IFINFOMSG_LEN: usize = 16;
const RTGENMSG_LEN: usize = 1;
const IFLA_ADDRESS: u16 = 1;
const IFLA_BROADCAST: u16 = 2;
const IFLA_IFNAME: u16 = 3;
const IFLA_MTU: u16 = 4;
const IFLA_STATS: u16 = 7;
const IFLA_TXQLEN: u16 = 13;
const IFLA_OPERSTATE: u16 = 16;
const IFLA_LINKMODE: u16 = 17;
const IFLA_STATS64: u16 = 23;
const IFLA_ALT_IFNAME: u16 = 53;
const IFA_ADDRESS: u16 = 1;
const IFA_LOCAL: u16 = 2;
const IFA_LABEL: u16 = 3;
const IFA_BROADCAST: u16 = 4;
const IFA_FLAGS: u16 = 8;
const IFA_F_PERMANENT: u32 = 0x80;
/// Fields of struct rtnl_link_stats (u32) and rtnl_link_stats64 (u64).
const LINK_STATS_FIELDS: usize = 24;

const fn align4(n: usize) -> usize {
    (n + 3) & !3
}

/// The header of one request.
#[derive(Clone, Copy)]
struct Header {
    len: usize,
    kind: u16,
    flags: u16,
    seq: u32,
}

fn u16_at(b: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_ne_bytes(b.get(at..at + 2)?.try_into().ok()?))
}

fn u32_at(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_ne_bytes(b.get(at..at + 4)?.try_into().ok()?))
}

/// The value of the first route attribute `kind` in `b[at..]`, where the
/// attributes of a request start; a malformed one ends the search.
fn attr_value(b: &[u8], mut at: usize, kind: u16) -> Option<&[u8]> {
    while let (Some(len), Some(k)) = (u16_at(b, at), u16_at(b, at + 2)) {
        let len = usize::from(len);
        if len < 4 {
            return None;
        }
        let value = b.get(at + 4..at + len)?;
        if k & 0x3fff == kind {
            return Some(value);
        }
        at += align4(len);
    }
    None
}

/// A name attribute up to its NUL, as compared with an interface's name.
fn name_of(value: &[u8]) -> &[u8] {
    value.iter().position(|&c| c == 0).map_or(value, |n| &value[..n])
}

fn header(b: &[u8]) -> Option<Header> {
    let len = u32_at(b, 0)? as usize;
    if len < NLMSG_HDRLEN || len > b.len() {
        return None;
    }
    Some(Header { len, kind: u16_at(b, 4)?, flags: u16_at(b, 6)?, seq: u32_at(b, 8)? })
}

/// Messages laid out in the scratch buffer, a datagram at a time.
struct Writer<'a> {
    buf: &'a mut [u8],
    len: usize,
    sink: &'a Sink,
    portid: u32,
}

impl Writer<'_> {
    /// Hand what is built to the socket.
    fn flush(&mut self) -> Result {
        if self.len > 0 {
            let r = self.sink.deliver(&self.buf[..self.len]);
            self.len = 0;
            r?;
        }
        Ok(())
    }

    /// Append one message built by `fill` (which writes the payload after
    /// the header and returns its length); a full datagram is sent first.
    fn message(
        &mut self,
        kind: u16,
        flags: u16,
        seq: u32,
        fill: &dyn Fn(&mut Msg<'_>) -> Option<()>,
    ) -> Result {
        for _ in 0..2 {
            let start = self.len;
            let mut m = Msg { buf: &mut self.buf[start..], len: NLMSG_HDRLEN };
            if fill(&mut m).is_some() && m.len <= m.buf.len() {
                let len = m.len;
                m.buf[0..4].copy_from_slice(&(len as u32).to_ne_bytes());
                m.buf[4..6].copy_from_slice(&kind.to_ne_bytes());
                m.buf[6..8].copy_from_slice(&flags.to_ne_bytes());
                m.buf[8..12].copy_from_slice(&seq.to_ne_bytes());
                m.buf[12..16].copy_from_slice(&self.portid.to_ne_bytes());
                self.len = start + align4(len);
                return Ok(());
            }
            if start == 0 {
                break;
            }
            self.flush()?;
        }
        Err(EINVAL)
    }

    fn error(&mut self, req: &[u8], h: Header, err: Option<Errno>) -> Result {
        let code = err.map_or(0, |e| e.to_c());
        self.message(NLMSG_ERROR, 0, h.seq, &|m| {
            m.put(&code.to_ne_bytes())?;
            // The request's header, as Linux echoes it without NETLINK_CAP_ACK.
            m.put(req.get(..NLMSG_HDRLEN)?)
        })
    }

    fn done(&mut self, seq: u32) -> Result {
        self.message(NLMSG_DONE, NLM_F_MULTI, seq, &|m| m.put(&0i32.to_ne_bytes()))
    }
}

/// One message being built: header space first, then the payload.
struct Msg<'a> {
    buf: &'a mut [u8],
    len: usize,
}

impl Msg<'_> {
    fn put(&mut self, bytes: &[u8]) -> Option<()> {
        let end = self.len.checked_add(bytes.len())?;
        self.buf.get_mut(self.len..end)?.copy_from_slice(bytes);
        self.len = end;
        Some(())
    }

    fn pad(&mut self) -> Option<()> {
        let end = align4(self.len);
        self.buf.get_mut(self.len..end)?.fill(0);
        self.len = end;
        Some(())
    }

    /// A route attribute: length, type, value, padding.
    fn attr(&mut self, kind: u16, value: &[u8]) -> Option<()> {
        let len = u16::try_from(4 + value.len()).ok()?;
        self.put(&len.to_ne_bytes())?;
        self.put(&kind.to_ne_bytes())?;
        self.put(value)?;
        self.pad()
    }
}

/// A C name buffer up to its NUL, with the NUL, as IFLA_IFNAME carries it.
fn c_name(name: &[core::ffi::c_char]) -> ([u8; 17], usize) {
    let mut out = [0u8; 17];
    let mut n = 0;
    while n < name.len() && n < 16 && name[n] != 0 {
        out[n] = name[n] as u8;
        n += 1;
    }
    (out, n + 1)
}

fn link_msg(m: &mut Msg<'_>, l: &LinkInfo) -> Option<()> {
    // struct ifinfomsg
    m.put(&[AF_UNSPEC, 0])?;
    m.put(&l.type_.to_ne_bytes())?;
    m.put(&l.ifindex.to_ne_bytes())?;
    m.put(&l.flags.to_ne_bytes())?;
    m.put(&0u32.to_ne_bytes())?;
    let (name, n) = c_name(&l.name);
    m.attr(IFLA_IFNAME, &name[..n])?;
    m.attr(IFLA_TXQLEN, &l.txqlen.to_ne_bytes())?;
    m.attr(IFLA_OPERSTATE, &[l.operstate])?;
    m.attr(IFLA_LINKMODE, &[0])?;
    m.attr(IFLA_MTU, &l.mtu.to_ne_bytes())?;
    let alen = usize::from(l.addr_len).min(l.addr.len());
    m.attr(IFLA_ADDRESS, &l.addr[..alen])?;
    m.attr(IFLA_BROADCAST, &l.broadcast[..alen])?;
    let counters = [
        l.rx_packets, l.tx_packets, l.rx_bytes, l.tx_bytes, l.rx_errors, l.tx_errors,
        l.rx_dropped, 0,
    ];
    let mut s32 = [0u8; LINK_STATS_FIELDS * 4];
    let mut s64 = [0u8; LINK_STATS_FIELDS * 8];
    for (i, c) in counters.iter().enumerate() {
        s32[i * 4..i * 4 + 4].copy_from_slice(&(*c as u32).to_ne_bytes());
        s64[i * 8..i * 8 + 8].copy_from_slice(&c.to_ne_bytes());
    }
    m.attr(IFLA_STATS, &s32)?;
    m.attr(IFLA_STATS64, &s64)
}

fn addr_msg(m: &mut Msg<'_>, a: &AddrInfo) -> Option<()> {
    // struct ifaddrmsg
    m.put(&[AF_INET, a.prefixlen, IFA_F_PERMANENT as u8, a.scope])?;
    m.put(&(a.ifindex as u32).to_ne_bytes())?;
    // Network byte order already: the bytes go as they are in memory.
    m.attr(IFA_ADDRESS, &a.local.to_ne_bytes())?;
    m.attr(IFA_LOCAL, &a.local.to_ne_bytes())?;
    if a.broadcast != 0 {
        m.attr(IFA_BROADCAST, &a.broadcast.to_ne_bytes())?;
    }
    let (label, n) = c_name(&a.label);
    m.attr(IFA_LABEL, &label[..n])?;
    m.attr(IFA_FLAGS, &IFA_F_PERMANENT.to_ne_bytes())
}

fn get_link(w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    if h.flags & NLM_F_DUMP == NLM_F_DUMP {
        let mut i = 0;
        while let Some(l) = netlink::link_at(i) {
            w.message(RTM_NEWLINK, NLM_F_MULTI, h.seq, &|m| link_msg(m, &l))?;
            i += 1;
        }
        return w.done(h.seq);
    }
    // One interface, by ifi_index, else by IFLA_IFNAME or IFLA_ALT_IFNAME
    // (Linux rtnl_getlink()); with neither the request names nothing.
    let index = u32_at(msg, NLMSG_HDRLEN + 4).ok_or(EINVAL)? as i32;
    let attrs = NLMSG_HDRLEN + IFINFOMSG_LEN;
    let name = attr_value(msg, attrs, IFLA_IFNAME)
        .or_else(|| attr_value(msg, attrs, IFLA_ALT_IFNAME))
        .map(name_of);
    if index <= 0 && name.is_none() {
        return Err(EINVAL);
    }
    let mut i = 0;
    while let Some(l) = netlink::link_at(i) {
        let (own, n) = c_name(&l.name);
        let hit = if index > 0 { l.ifindex == index } else { name == Some(&own[..n - 1]) };
        if hit {
            return w.message(RTM_NEWLINK, 0, h.seq, &|m| link_msg(m, &l));
        }
        i += 1;
    }
    Err(ENODEV)
}

fn get_addr(w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    if h.flags & NLM_F_DUMP != NLM_F_DUMP {
        return Err(EOPNOTSUPP);
    }
    // ifa_family filters the dump; IR0 has only IPv4 addresses.
    let family = msg.get(NLMSG_HDRLEN).copied().unwrap_or(AF_UNSPEC);
    if family == AF_UNSPEC || family == AF_INET {
        let mut i = 0;
        while let Some(a) = netlink::addr_at(i) {
            w.message(RTM_NEWADDR, NLM_F_MULTI, h.seq, &|m| addr_msg(m, &a))?;
            i += 1;
        }
    }
    w.done(h.seq)
}

fn handle(w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    // A dump may come with a bare struct rtgenmsg, one byte of family: Linux
    // takes it for RTM_GETLINK and RTM_GETADDR dumps.
    let dump = h.flags & NLM_F_DUMP == NLM_F_DUMP;
    let need = match h.kind {
        RTM_GETLINK if !dump => IFINFOMSG_LEN,
        RTM_GETLINK | RTM_GETADDR => RTGENMSG_LEN,
        _ => return Err(EOPNOTSUPP),
    };
    if h.len < NLMSG_HDRLEN + need {
        return Err(EINVAL);
    }
    match h.kind {
        RTM_GETLINK => get_link(w, msg, h),
        _ => get_addr(w, msg, h),
    }
}

/// Answer every request in `req` from port `portid` into `sink`.
pub(crate) fn rcv(req: &[u8], portid: u32, scratch: &mut [u8], sink: &Sink) {
    let mut w = Writer { buf: scratch, len: 0, sink, portid };
    let mut at = 0;
    while let Some(h) = req.get(at..).and_then(header) {
        let msg = &req[at..at + h.len];
        at += align4(h.len);
        if h.flags & NLM_F_REQUEST == 0 {
            continue;
        }
        let dump = h.flags & NLM_F_DUMP == NLM_F_DUMP;
        match handle(&mut w, msg, h) {
            Err(e) => {
                let _ = w.error(msg, h, Some(e));
            }
            Ok(()) if h.flags & NLM_F_ACK != 0 && !dump => {
                let _ = w.error(msg, h, None);
            }
            Ok(()) => {}
        }
    }
    let _ = w.flush();
}
