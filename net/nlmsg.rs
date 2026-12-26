// SPDX-License-Identifier: GPL-3.0-only
//! Netlink messages (Linux include/net/netlink.h): the headers and route
//! attributes of requests, parsed from untrusted bytes, and the answers
//! built into a datagram at a time. Every netlink protocol of the kernel
//! (rtnetlink, genetlink) reads and writes through here.

use crate::errno::{Errno, Result, EINVAL};
use crate::netlink::Sink;

pub(crate) const NLMSG_HDRLEN: usize = 16;
pub(crate) const NLMSG_ERROR: u16 = 2;
pub(crate) const NLMSG_DONE: u16 = 3;
pub(crate) const NLM_F_REQUEST: u16 = 0x1;
pub(crate) const NLM_F_MULTI: u16 = 0x2;
pub(crate) const NLM_F_ACK: u16 = 0x4;
pub(crate) const NLM_F_DUMP: u16 = 0x300;

pub(crate) const fn align4(n: usize) -> usize {
    (n + 3) & !3
}

/// The header of one request.
#[derive(Clone, Copy)]
pub(crate) struct Header {
    pub(crate) len: usize,
    pub(crate) kind: u16,
    pub(crate) flags: u16,
    pub(crate) seq: u32,
}

pub(crate) fn u16_at(b: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_ne_bytes(b.get(at..at + 2)?.try_into().ok()?))
}

pub(crate) fn u32_at(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_ne_bytes(b.get(at..at + 4)?.try_into().ok()?))
}

/// The value of the first route attribute `kind` in `b[at..]`, where the
/// attributes of a request start; a malformed one ends the search.
pub(crate) fn attr_value(b: &[u8], mut at: usize, kind: u16) -> Option<&[u8]> {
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
pub(crate) fn name_of(value: &[u8]) -> &[u8] {
    value.iter().position(|&c| c == 0).map_or(value, |n| &value[..n])
}

pub(crate) fn header(b: &[u8]) -> Option<Header> {
    let len = u32_at(b, 0)? as usize;
    if len < NLMSG_HDRLEN || len > b.len() {
        return None;
    }
    Some(Header { len, kind: u16_at(b, 4)?, flags: u16_at(b, 6)?, seq: u32_at(b, 8)? })
}

/// Messages laid out in the scratch buffer, a datagram at a time.
pub(crate) struct Writer<'a> {
    buf: &'a mut [u8],
    len: usize,
    sink: &'a Sink,
    portid: u32,
}

impl Writer<'_> {
    /// Hand what is built to the socket.
    pub(crate) fn flush(&mut self) -> Result {
        if self.len > 0 {
            let r = self.sink.deliver(&self.buf[..self.len]);
            self.len = 0;
            r?;
        }
        Ok(())
    }

    /// Append one message built by `fill` (which writes the payload after
    /// the header and returns its length); a full datagram is sent first.
    pub(crate) fn message(
        &mut self,
        kind: u16,
        flags: u16,
        seq: u32,
        fill: &dyn Fn(&mut Msg<'_>) -> Option<()>,
    ) -> Result {
        for _ in 0..2 {
            let start = self.len;
            if let Some(len) = build(&mut self.buf[start..], kind, flags, seq, self.portid, fill) {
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

    pub(crate) fn error(&mut self, req: &[u8], h: Header, err: Option<Errno>) -> Result {
        let code = err.map_or(0, |e| e.to_c());
        self.message(NLMSG_ERROR, 0, h.seq, &|m| {
            m.put(&code.to_ne_bytes())?;
            // The request's header, as Linux echoes it without NETLINK_CAP_ACK.
            m.put(req.get(..NLMSG_HDRLEN)?)
        })
    }

    pub(crate) fn done(&mut self, seq: u32) -> Result {
        self.message(NLMSG_DONE, NLM_F_MULTI, seq, &|m| m.put(&0i32.to_ne_bytes()))
    }
}

/// One message in `buf`, its payload written by `fill`: its length, or
/// None when it does not fit.
pub(crate) fn build(
    buf: &mut [u8],
    kind: u16,
    flags: u16,
    seq: u32,
    portid: u32,
    fill: &dyn Fn(&mut Msg<'_>) -> Option<()>,
) -> Option<usize> {
    let mut m = Msg { buf, len: NLMSG_HDRLEN };
    fill(&mut m)?;
    let len = m.len;
    let b = m.buf.get_mut(..NLMSG_HDRLEN)?;
    b[0..4].copy_from_slice(&(len as u32).to_ne_bytes());
    b[4..6].copy_from_slice(&kind.to_ne_bytes());
    b[6..8].copy_from_slice(&flags.to_ne_bytes());
    b[8..12].copy_from_slice(&seq.to_ne_bytes());
    b[12..16].copy_from_slice(&portid.to_ne_bytes());
    Some(len)
}

/// One message being built: header space first, then the payload.
pub(crate) struct Msg<'a> {
    buf: &'a mut [u8],
    len: usize,
}

impl Msg<'_> {
    pub(crate) fn put(&mut self, bytes: &[u8]) -> Option<()> {
        let end = self.len.checked_add(bytes.len())?;
        self.buf.get_mut(self.len..end)?.copy_from_slice(bytes);
        self.len = end;
        Some(())
    }

    pub(crate) fn pad(&mut self) -> Option<()> {
        let end = align4(self.len);
        self.buf.get_mut(self.len..end)?.fill(0);
        self.len = end;
        Some(())
    }

    /// A nested attribute (NLA_F_NESTED clear, as Linux nla_nest_start()):
    /// its length covers what `fill` adds.
    pub(crate) fn nest(&mut self, kind: u16, fill: impl FnOnce(&mut Self) -> Option<()>) -> Option<()> {
        let start = self.len;
        self.put(&[0, 0])?;
        self.put(&kind.to_ne_bytes())?;
        fill(self)?;
        let len = u16::try_from(self.len - start).ok()?;
        self.buf.get_mut(start..start + 2)?.copy_from_slice(&len.to_ne_bytes());
        Some(())
    }

    /// A route attribute: length, type, value, padding.
    pub(crate) fn attr(&mut self, kind: u16, value: &[u8]) -> Option<()> {
        let len = u16::try_from(4 + value.len()).ok()?;
        self.put(&len.to_ne_bytes())?;
        self.put(&kind.to_ne_bytes())?;
        self.put(value)?;
        self.pad()
    }
}

/// Answer every request in `req` from port `portid` into `sink` with
/// `handle`: an error becomes an NLMSG_ERROR, NLM_F_ACK an empty one,
/// each a datagram of its own after the answer's. A dump (`is_dump`: the
/// family's reading of the flags) ends in NLMSG_DONE instead of an ack.
pub(crate) fn rcv(
    req: &[u8],
    portid: u32,
    scratch: &mut [u8],
    sink: &Sink,
    handle: &dyn Fn(&mut Writer<'_>, &[u8], Header) -> Result,
    is_dump: fn(&Header) -> bool,
) {
    let mut w = Writer { buf: scratch, len: 0, sink, portid };
    let mut at = 0;
    while let Some(h) = req.get(at..).and_then(header) {
        let msg = &req[at..at + h.len];
        at += align4(h.len);
        if h.flags & NLM_F_REQUEST == 0 {
            continue;
        }
        let dump = is_dump(&h);
        // Linux answers a request in its own skb and acks it in another
        // (netlink_ack()): a reader takes the answer, then the ack.
        let ack = match handle(&mut w, msg, h) {
            Err(e) => Some(Some(e)),
            Ok(()) if h.flags & NLM_F_ACK != 0 && !dump => Some(None),
            Ok(()) => None,
        };
        let _ = w.flush();
        if let Some(err) = ack {
            let _ = w.error(msg, h, err);
            let _ = w.flush();
        }
    }
}
