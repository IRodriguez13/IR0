// SPDX-License-Identifier: GPL-3.0-only
//! IPv6 fragment reassembly (Linux net/ipv6/reassembly.c, RFC 8200 4.5).
//!
//! The fragments of a datagram, keyed by source, destination and
//! identification (and the interface, for link-local and multicast
//! destinations), wait until they cover it from 0 to the end the last one
//! gives; then the datagram is rebuilt: the unfragmentable part of the
//! first fragment, its fragment header gone, then the data of each.
//! Overlapping fragments discard the datagram (RFC 5722); an exact
//! duplicate is ignored. What is not whole after 60 s is dropped, with a
//! Time Exceeded to the source when its first fragment came. Like Linux
//! ip6frag_high_thresh, past 4 MiB of fragments new ones are dropped
//! (counted as received drops) until old ones complete or expire.

use crate::clock;
use crate::heap::KVec;
use crate::icmpv6;
use crate::inet::Ip;
use crate::ipv6;
use crate::net::{Dev, Net, PacketBuf};

const FRAG_HDR_LEN: usize = 8;
/// Linux ip6frag_time.
const TIMEOUT_MS: u32 = 60_000;
/// Linux ip6frag_high_thresh.
const MEM_MAX: usize = 4 << 20;
/// The More Fragments flag; the offset is the rest, in 8-byte units.
const IP6_MF: u16 = 1;
const IP6_OFFSET: u16 = 0xfff8;
/// Where the payload length lies in the IPv6 header.
const PAYLOAD_LEN_AT: u32 = 4;

/// One fragment: its whole packet, where its fragment header lies, and
/// which byte names that header.
struct Frag {
    off: usize,
    end: usize,
    raw: PacketBuf,
    hdr_at: usize,
    nh_at: usize,
}

impl Frag {
    fn data(&self) -> &[u8] {
        &self.raw.as_slice()[self.hdr_at + FRAG_HDR_LEN..]
    }
}

struct Queue {
    src: Ip,
    dst: Ip,
    id: u32,
    /// 0 unless the destination is link-local or multicast.
    ifindex: i32,
    frags: KVec<Frag>,
    /// The end of the datagram: the highest end seen, or the last one's.
    len: usize,
    /// The last fragment (no M) came.
    last: bool,
    /// Uptime (ms) when it is dropped.
    expires: u32,
    /// Bytes of its fragments' packets.
    mem: usize,
}

impl Queue {
    /// From 0 to the end with no hole (fragments never overlap).
    fn complete(&self) -> bool {
        self.last && self.frags.iter().map(|f| f.end - f.off).sum::<usize>() == self.len
    }
}

/// What waits in one namespace (Linux struct fqdir).
pub struct Table {
    queues: KVec<Queue>,
    mem: usize,
}

impl Table {
    pub const fn new() -> Self {
        Self { queues: KVec::new(), mem: 0 }
    }
}

/// Where a datagram stands after a fragment.
enum Step {
    /// More fragments are awaited.
    Wait,
    /// It is whole: its fragments.
    Whole(KVec<Frag>),
    /// Its queue was discarded.
    Discard,
}

fn be16(b: &[u8]) -> u16 {
    u16::from_be_bytes([b[0], b[1]])
}

/// Linux ipv6_frag_rcv(): the fragment of `pkt` (a whole packet for us
/// that came in on `dev`) whose fragment header is at `hdr_at`, named by
/// the byte at `nh_at`. The datagram once whole, its fragment header gone.
pub fn add(dev: Dev<'_>, pkt: &[u8], hdr_at: usize, nh_at: usize) -> Option<PacketBuf> {
    let Some(fh) = pkt.get(hdr_at..hdr_at + FRAG_HDR_LEN) else {
        dev.count_rx_dropped();
        return None;
    };
    let word = be16(&fh[2..4]);
    let off = usize::from(word & IP6_OFFSET);
    let more = word & IP6_MF != 0;
    let id = u32::from_be_bytes([fh[4], fh[5], fh[6], fh[7]]);
    let len = pkt.len() - hdr_at - FRAG_HDR_LEN;
    let end = off + len;
    if end > ipv6::MAX_PAYLOAD {
        icmpv6::send_error(dev.net(), pkt, icmpv6::PARAM_PROB, icmpv6::CODE_HDR_FIELD, (hdr_at + 2) as u32);
        return None;
    }
    if more && (len == 0 || len % 8 != 0) {
        // RFC 8200 4.5: a fragment that is not the last is a multiple of 8.
        icmpv6::send_error(dev.net(), pkt, icmpv6::PARAM_PROB, icmpv6::CODE_HDR_FIELD, PAYLOAD_LEN_AT);
        return None;
    }
    let Ok(raw) = PacketBuf::copy_from(pkt) else {
        dev.count_rx_dropped();
        return None;
    };
    let frag = Frag { off, end, raw, hdr_at, nh_at };
    if off == 0 && !more {
        // An atomic fragment (RFC 6946): a datagram of its own.
        let mut one = KVec::new();
        one.push(frag).ok()?;
        return assemble(&one, len);
    }
    let mut src = Ip::ANY;
    let mut dst = Ip::ANY;
    src.0.copy_from_slice(&pkt[8..24]);
    dst.0.copy_from_slice(&pkt[24..40]);
    let ifindex = if dst.is_link_local() || dst.is_multicast() { dev.ifindex() } else { 0 };
    let (step, total) = {
        let mut t = dev.net().frags.lock();
        if t.mem + pkt.len() > MEM_MAX {
            drop(t);
            dev.count_rx_dropped();
            return None;
        }
        let at = match t.queues.iter().position(|q| q.src == src && q.dst == dst && q.id == id && q.ifindex == ifindex) {
            Some(i) => i,
            None => {
                let q = Queue {
                    src,
                    dst,
                    id,
                    ifindex,
                    frags: KVec::new(),
                    len: 0,
                    last: false,
                    expires: clock::uptime_ms().wrapping_add(TIMEOUT_MS),
                    mem: 0,
                };
                if t.queues.push(q).is_err() {
                    drop(t);
                    dev.count_rx_dropped();
                    return None;
                }
                t.queues.len() - 1
            }
        };
        let before = t.queues[at].mem;
        let keep = queue(&mut t.queues[at], frag, more);
        t.mem += t.queues[at].mem - before;
        let total = t.queues[at].len;
        let step = match () {
            _ if keep && !t.queues[at].complete() => Step::Wait,
            _ => {
                let q = t.queues.remove(at).expect("found above");
                t.mem -= q.mem.min(t.mem);
                if keep { Step::Whole(q.frags) } else { Step::Discard }
            }
        };
        (step, total)
    };
    match step {
        Step::Whole(frags) => assemble(&frags, total),
        Step::Discard => {
            dev.count_rx_dropped();
            None
        }
        Step::Wait => None,
    }
}

/// Linux ip6_frag_queue(): `f` into `q` (an exact duplicate is ignored);
/// false when the queue is to be discarded.
fn queue(q: &mut Queue, f: Frag, more: bool) -> bool {
    if !more {
        if f.end < q.len || (q.last && f.end != q.len) {
            return false;
        }
        q.last = true;
        q.len = f.end;
    } else if f.end > q.len {
        if q.last {
            return false;
        }
        q.len = f.end;
    }
    for o in q.frags.iter() {
        if o.off == f.off && o.end == f.end {
            return true;
        }
        if f.off < o.end && o.off < f.end {
            return false;
        }
    }
    let size = f.raw.as_slice().len();
    if q.frags.push(f).is_err() {
        return false;
    }
    q.mem += size;
    true
}

/// Linux ip6_frag_reasm(): the unfragmentable part of the first fragment,
/// the next header its fragment header named, then `total` bytes of data.
fn assemble(frags: &KVec<Frag>, total: usize) -> Option<PacketBuf> {
    let first = frags.iter().find(|f| f.off == 0)?;
    let head = first.hdr_at;
    if head - ipv6::HDR_LEN + total > ipv6::MAX_PAYLOAD {
        return None;
    }
    let mut out = PacketBuf::zeroed(head + total).ok()?;
    let b = out.as_mut_slice();
    b[..head].copy_from_slice(&first.raw.as_slice()[..head]);
    b[first.nh_at] = first.raw.as_slice()[head];
    b[4..6].copy_from_slice(&((head - ipv6::HDR_LEN + total) as u16).to_be_bytes());
    for f in frags.iter() {
        b[head + f.off..head + f.end].copy_from_slice(f.data());
    }
    Some(out)
}

/// The receive thread's round: the queues whose time ended, dropped
/// (Linux ip6_frag_expire()), with an ICMPv6 Time Exceeded (fragment
/// reassembly) quoting the first fragment, when it came.
pub fn tick(net: &Net, now: u32) {
    loop {
        let q = {
            let mut t = net.frags.lock();
            let i = t.queues.iter().position(|q| (now.wrapping_sub(q.expires) as i32) >= 0);
            let q = i.and_then(|i| t.queues.remove(i));
            if let Some(q) = &q {
                t.mem -= q.mem.min(t.mem);
            }
            q
        };
        let Some(q) = q else { return };
        if let Some(first) = q.frags.iter().find(|f| f.off == 0) {
            icmpv6::send_error(net, first.raw.as_slice(), icmpv6::TIME_EXCEED, icmpv6::CODE_FRAG_REASM, 0);
        }
    }
}
