// SPDX-License-Identifier: GPL-3.0-only
//! The bytes of a TCP connection, as slices of the buffers they came in.
//! The send queue holds what the peer has not acknowledged; the receive
//! queue what the socket has not read, and beside it is what came out of
//! order (Linux ofo_queue). A buffer goes with the last slice of it: by lo
//! the sender's is let go at the acknowledgement, the receiver's when it is
//! read, so a queue keeps no more than its bytes and what is left of the
//! buffers at its ends.

use crate::heap::KVec;
use crate::net::Bytes;

/// Up to this, bytes are copied after the last ones: slices this short would
/// take more memory than they hold.
const SMALL: usize = 1024;
/// The buffer that collects them.
const COLLECT: usize = 4096;
/// A slice this long goes in a segment by itself; shorter ones are copied
/// together.
const ALONE: usize = 2048;
/// Slices out of order at once.
const OOO_MAX: usize = 256;

pub struct Queue {
    parts: KVec<Bytes>,
    len: usize,
    /// What it is to hold; 0 once released.
    cap: usize,
}

impl Queue {
    pub const fn new(cap: usize) -> Self {
        Self { parts: KVec::new(), len: 0, cap }
    }

    /// Nothing goes through this queue any more.
    pub fn release(&mut self) {
        *self = Self::new(0);
    }

    pub fn cap(&self) -> usize {
        self.cap
    }

    pub fn len(&self) -> usize {
        self.len
    }

    /// 0 when it holds `cap` or more: the last write may go past it, as in
    /// Linux sk_stream_memory_free().
    pub fn free(&self) -> usize {
        self.cap.saturating_sub(self.len)
    }

    /// Append `data`; false without memory.
    pub fn push(&mut self, data: Bytes) -> bool {
        let n = data.len();
        if !self.collect(&data) && self.parts.push(data).is_err() {
            return false;
        }
        self.len += n;
        true
    }

    /// Copy `data` behind the last bytes when it is short.
    fn collect(&mut self, data: &[u8]) -> bool {
        if data.len() > SMALL {
            return false;
        }
        let Some(last) = self.parts.last_mut() else {
            return false;
        };
        if last.append(data) {
            return true;
        }
        let Ok(mut b) = Bytes::with_capacity(COLLECT) else {
            return false;
        };
        b.append(data) && self.parts.push(b).is_ok()
    }

    /// The slice that has the byte `off` from the front, and where in it.
    fn find(&self, mut off: usize) -> Option<(usize, usize)> {
        for (i, p) in self.parts.iter().enumerate() {
            if off < p.len() {
                return Some((i, off));
            }
            off -= p.len();
        }
        None
    }

    /// Up to `max` bytes for a segment, `off` from the front: of one buffer
    /// if it has enough, else a copy of what the next ones hold.
    pub fn cut(&self, off: usize, max: usize) -> Option<Bytes> {
        let (i, at) = self.find(off)?;
        let first = &self.parts[i];
        let have = first.len() - at;
        if have >= max.min(ALONE) || i + 1 == self.parts.len() {
            return Some(first.slice(at..at + have.min(max)));
        }
        let want = max.min(self.len - off).min(COLLECT.max(ALONE));
        let mut b = Bytes::with_capacity(want).ok()?;
        let mut skip = at;
        for p in &self.parts[i..] {
            let part = &p[skip..];
            b.append(&part[..part.len().min(want - b.len())]);
            skip = 0;
        }
        Some(b)
    }

    /// The first slices, into `out`, up to `max` bytes; how many.
    pub fn front(&self, max: usize, out: &mut [Option<Bytes>]) -> usize {
        let mut n = 0;
        for (slot, p) in out.iter_mut().zip(self.parts.iter()) {
            if n == max {
                break;
            }
            let take = p.len().min(max - n);
            *slot = Some(p.slice(0..take));
            n += take;
        }
        n
    }

    pub fn consume(&mut self, n: usize) {
        let mut n = n.min(self.len);
        self.len -= n;
        while n != 0 {
            let first = self.parts[0].len();
            if n < first {
                self.parts[0].advance(n);
                return;
            }
            self.parts.remove(0);
            n -= first;
        }
    }
}

/// What came past rcv_nxt: slices and their sequence numbers, in order,
/// none over another.
pub struct Ooo(KVec<(u32, Bytes)>);

impl Ooo {
    pub const fn new() -> Self {
        Self(KVec::new())
    }

    /// Keep `data`, which starts at `seq`, past `nxt` (rcv_nxt). What cannot
    /// be kept comes again.
    pub fn add(&mut self, nxt: u32, mut seq: u32, mut data: Bytes) {
        let off = |s: u32| s.wrapping_sub(nxt) as usize;
        let mut i = 0;
        while i < self.0.len() {
            let (s, d) = &self.0[i];
            let (start, end) = (off(*s), off(*s) + d.len());
            let (from, to) = (off(seq), off(seq) + data.len());
            if end <= from {
                i += 1;
            } else if start <= from {
                // It has the first bytes, or all.
                if end >= to {
                    return;
                }
                data.advance(end - from);
                seq = nxt.wrapping_add(end as u32);
                i += 1;
            } else if end <= to {
                self.0.remove(i);
            } else {
                if start < to {
                    data = data.slice(0..start - from);
                }
                break;
            }
        }
        if self.0.len() < OOO_MAX && self.0.push((seq, data)).is_ok() {
            self.0[i..].rotate_right(1);
        }
    }

    /// The bytes that follow `nxt` by now, if they are here.
    pub fn next(&mut self, nxt: u32) -> Option<Bytes> {
        loop {
            let (seq, _) = self.0.first()?;
            if super::seq_lt(nxt, *seq) {
                return None;
            }
            let (seq, mut data) = self.0.remove(0)?;
            data.advance(nxt.wrapping_sub(seq) as usize);
            if !data.is_empty() {
                return Some(data);
            }
        }
    }
}
