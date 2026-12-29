// SPDX-License-Identifier: GPL-3.0-only
//! The byte rings of a TCP connection. The send ring holds what the peer
//! has not acknowledged; the receive ring holds what the socket has not
//! read, and past it the segments that came out of order (Linux keeps
//! those in ofo_queue), so the window is what is free in it.

use crate::errno::Result;
use crate::net::PacketBuf;

pub struct Ring {
    /// None once released: a ring of no bytes.
    buf: Option<PacketBuf>,
    head: usize,
    len: usize,
}

impl Ring {
    pub fn new(cap: usize) -> Result<Self> {
        Ok(Self { buf: Some(PacketBuf::zeroed(cap)?), head: 0, len: 0 })
    }

    /// Give the memory back: nothing goes through this ring any more.
    pub fn release(&mut self) {
        self.buf = None;
        self.head = 0;
        self.len = 0;
    }

    pub fn cap(&self) -> usize {
        self.buf.as_ref().map_or(0, |b| b.as_slice().len())
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn free(&self) -> usize {
        self.cap() - self.len
    }

    /// Copy `data` to `off` bytes past the head; past `len` it is not
    /// counted until `extend()`. The caller keeps `off + data.len()`
    /// within `cap()`.
    pub fn write_at(&mut self, off: usize, data: &[u8]) {
        let Some(buf) = self.buf.as_mut() else {
            return;
        };
        let b = buf.as_mut_slice();
        let cap = b.len();
        let start = (self.head + off) % cap;
        let first = data.len().min(cap - start);
        b[start..start + first].copy_from_slice(&data[..first]);
        b[..data.len() - first].copy_from_slice(&data[first..]);
    }

    /// Append what fits of `data`; how much did.
    pub fn push(&mut self, data: &[u8]) -> usize {
        let n = data.len().min(self.free());
        self.write_at(self.len, &data[..n]);
        self.len += n;
        n
    }

    pub fn extend(&mut self, n: usize) {
        self.len = (self.len + n).min(self.cap());
    }

    /// Copy out the bytes `off` past the head; how many there were.
    pub fn read(&self, off: usize, out: &mut [u8]) -> usize {
        let Some(buf) = self.buf.as_ref() else {
            return 0;
        };
        if off >= self.len {
            return 0;
        }
        let b = buf.as_slice();
        let n = out.len().min(self.len - off);
        let cap = b.len();
        let start = (self.head + off) % cap;
        let first = n.min(cap - start);
        out[..first].copy_from_slice(&b[start..start + first]);
        out[first..n].copy_from_slice(&b[..n - first]);
        n
    }

    pub fn consume(&mut self, n: usize) {
        let n = n.min(self.len);
        if n == 0 {
            return;
        }
        self.len -= n;
        // Also when it empties: what came out of order is past the head.
        self.head = (self.head + n) % self.cap();
    }
}

/// Out-of-order ranges past rcv_nxt, as offsets [start, end) from it.
pub const OOO_MAX: usize = 8;

#[derive(Clone, Copy, Default)]
pub struct Ooo {
    ranges: [(u32, u32); OOO_MAX],
    n: usize,
}

impl Ooo {
    /// Note [start, end); false when there is no room for another range.
    pub fn add(&mut self, mut start: u32, mut end: u32) -> bool {
        let mut i = 0;
        while i < self.n {
            let (s, e) = self.ranges[i];
            if e < start || s > end {
                i += 1;
                continue;
            }
            start = start.min(s);
            end = end.max(e);
            self.n -= 1;
            self.ranges[i] = self.ranges[self.n];
        }
        if self.n == OOO_MAX {
            return false;
        }
        self.ranges[self.n] = (start, end);
        self.n += 1;
        true
    }

    /// rcv_nxt moved by `n`: rebase, and how far the ranges that now
    /// touch it reach past the new rcv_nxt.
    pub fn advance(&mut self, n: u32) -> u32 {
        let mut more = 0;
        loop {
            let mut grew = false;
            let mut i = 0;
            while i < self.n {
                let (s, e) = self.ranges[i];
                if s <= n + more {
                    more = more.max(e.saturating_sub(n));
                    self.n -= 1;
                    self.ranges[i] = self.ranges[self.n];
                    grew = true;
                } else {
                    i += 1;
                }
            }
            if !grew {
                break;
            }
        }
        let shift = n + more;
        for r in &mut self.ranges[..self.n] {
            r.0 -= shift;
            r.1 -= shift;
        }
        more
    }
}
