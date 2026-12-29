// SPDX-License-Identifier: GPL-3.0-only
//! The buffers of packets (what Linux keeps in struct sk_buff and its page
//! fragments): a counted block of the heap, written by its only owner and
//! read by all who hold a slice of it. The data of a TCP connection goes by
//! lo from the queue that sends to the one that receives without a copy.

use core::ops::{Deref, Range};
use core::ptr::NonNull;
use core::sync::atomic::{fence, AtomicU32, Ordering};

use crate::bindings;
use crate::errno::{Result, ENOMEM};

/// Room in front of what a protocol sends, for the headers that follow: an
/// IPv6 and an Ethernet one, and then some.
pub const HEADROOM: usize = 64;

/// What a block starts with; `cap` bytes, all initialized, follow.
#[repr(C)]
struct Head {
    refs: AtomicU32,
    cap: u32,
}

/// One reference to a block.
struct Block(NonNull<Head>);

// SAFETY: the count is atomic; the bytes change only through a &mut Block
// that is the only reference.
unsafe impl Send for Block {}
// SAFETY: as for Send.
unsafe impl Sync for Block {}

impl Block {
    /// `cap` zeroed bytes. kmalloc() also serves interrupt context.
    fn new(cap: usize) -> Result<Self> {
        let size = u32::try_from(cap).map_err(|_| ENOMEM)?;
        // SAFETY: kmalloc() returns NULL or that many zeroed bytes, aligned
        // for any type.
        let raw = unsafe { bindings::kmalloc(size_of::<Head>() + cap) }.cast::<Head>();
        let raw = NonNull::new(raw).ok_or(ENOMEM)?;
        // SAFETY: the new block, which nobody else sees.
        unsafe { raw.write(Head { refs: AtomicU32::new(1), cap: size }) };
        Ok(Self(raw))
    }

    fn head(&self) -> &Head {
        // SAFETY: alive while a reference is.
        unsafe { self.0.as_ref() }
    }

    fn data(&self) -> *mut u8 {
        // SAFETY: the bytes follow the head in one allocation.
        unsafe { self.0.as_ptr().add(1).cast() }
    }

    fn bytes(&self) -> &[u8] {
        // SAFETY: cap initialized bytes, which nobody writes while shared.
        unsafe { core::slice::from_raw_parts(self.data(), self.head().cap as usize) }
    }

    /// The bytes, to write them: None while anyone else holds the block.
    fn bytes_mut(&mut self) -> Option<&mut [u8]> {
        if self.head().refs.load(Ordering::Acquire) != 1 {
            return None;
        }
        // SAFETY: the only reference, borrowed mutably: nobody can take
        // another one meanwhile.
        Some(unsafe { core::slice::from_raw_parts_mut(self.data(), self.head().cap as usize) })
    }
}

impl Clone for Block {
    fn clone(&self) -> Self {
        self.head().refs.fetch_add(1, Ordering::Relaxed);
        Self(self.0)
    }
}

impl Drop for Block {
    fn drop(&mut self) {
        if self.head().refs.fetch_sub(1, Ordering::Release) == 1 {
            fence(Ordering::Acquire);
            // SAFETY: the last reference; the block came from kmalloc().
            unsafe { bindings::ir0_rust_kfree(self.0.as_ptr().cast()) }
        }
    }
}

/// A slice of a block, which it keeps.
#[derive(Clone)]
pub struct Bytes {
    block: Block,
    at: u32,
    len: u32,
}

impl Bytes {
    /// None yet, with room for `cap` that append() adds.
    pub fn with_capacity(cap: usize) -> Result<Self> {
        Ok(Self { block: Block::new(cap)?, at: 0, len: 0 })
    }

    pub fn copy_from(data: &[u8]) -> Result<Self> {
        Ok(PacketBuf::copy_from(data)?.into_bytes())
    }

    /// The bytes `r` of it, which are there.
    pub fn slice(&self, r: Range<usize>) -> Self {
        assert!(r.start <= r.end && r.end <= self.len());
        Self { block: self.block.clone(), at: self.at + r.start as u32, len: (r.end - r.start) as u32 }
    }

    /// Without the first `n`.
    pub fn advance(&mut self, n: usize) {
        let n = n.min(self.len()) as u32;
        self.at += n;
        self.len -= n;
    }

    /// Put `data` after it, if there is room and nobody else has the block.
    pub fn append(&mut self, data: &[u8]) -> bool {
        let end = self.at as usize + self.len();
        let Some(to) = self.block.bytes_mut().and_then(|b| b.get_mut(end..end + data.len())) else {
            return false;
        };
        to.copy_from_slice(data);
        self.len += data.len() as u32;
        true
    }
}

impl Deref for Bytes {
    type Target = [u8];

    fn deref(&self) -> &[u8] {
        &self.block.bytes()[self.at as usize..][..self.len as usize]
    }
}

/// A frame or packet, owned by whoever holds it: bytes in a row, with room
/// in front for more headers, and maybe more data after them in a block that
/// others hold too (Linux skb_shinfo()->frags).
pub struct PacketBuf {
    block: Block,
    at: u32,
    len: u32,
    tail: Option<Bytes>,
    /// Its transport checksum is not computed (Linux CHECKSUM_PARTIAL):
    /// where in the block the segment starts, and where in the segment the
    /// field is, which holds the sum of the pseudo-header. Who sends it by a
    /// card fills it in; lo hands it over as it is, and nobody checks it.
    partial: Option<(u32, u16)>,
}

impl PacketBuf {
    /// `len` zeroed bytes with `room` in front.
    pub fn with_room(room: usize, len: usize) -> Result<Self> {
        let block = Block::new(room + len)?;
        Ok(Self { block, at: room as u32, len: len as u32, tail: None, partial: None })
    }

    pub fn zeroed(len: usize) -> Result<Self> {
        Self::with_room(0, len)
    }

    pub fn copy_from(data: &[u8]) -> Result<Self> {
        let mut buf = Self::zeroed(data.len())?;
        buf.as_mut_slice().copy_from_slice(data);
        Ok(buf)
    }

    /// The bytes in a row: all but the tail.
    pub fn as_slice(&self) -> &[u8] {
        &self.block.bytes()[self.at as usize..][..self.len as usize]
    }

    /// Of a packet that is being made: one that was received may be in the
    /// queue of a socket (share()).
    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        let all = self.block.bytes_mut().expect("a packet being made has one owner");
        &mut all[self.at as usize..][..self.len as usize]
    }

    pub fn tail(&self) -> Option<&Bytes> {
        self.tail.as_ref()
    }

    pub fn set_tail(&mut self, tail: Bytes) {
        self.tail = Some(tail);
    }

    /// Its length with the tail.
    pub fn total(&self) -> usize {
        self.len as usize + self.tail.as_ref().map_or(0, |t| t.len())
    }

    /// `n` bytes more in front (Linux skb_push()), to fill in.
    pub fn push(&mut self, n: usize) -> Result<&mut [u8]> {
        if (self.at as usize) < n {
            *self = self.copied(HEADROOM.max(n), false)?;
        }
        self.at -= n as u32;
        self.len += n as u32;
        Ok(&mut self.as_mut_slice()[..n])
    }

    /// Without its first `n` bytes (Linux skb_pull()).
    pub fn pull(&mut self, n: usize) {
        let n = n.min(self.len as usize) as u32;
        self.at += n;
        self.len -= n;
    }

    /// All of it in a row (Linux skb_linearize()).
    pub fn linear(self) -> Result<Self> {
        if self.tail.is_none() { Ok(self) } else { self.flat() }
    }

    /// A copy of it in a row.
    pub fn flat(&self) -> Result<Self> {
        self.copied(self.at as usize, true)
    }

    /// A copy with `room` in front, the tail in the row if `flat`.
    fn copied(&self, room: usize, flat: bool) -> Result<Self> {
        let here = self.len as usize;
        let mut to = Self::with_room(room, if flat { self.total() } else { here })?;
        let b = to.as_mut_slice();
        b[..here].copy_from_slice(self.as_slice());
        match &self.tail {
            Some(t) if flat => b[here..].copy_from_slice(t),
            t => to.tail = t.clone(),
        }
        to.partial = self.partial.map(|(start, at)| (start - self.at + room as u32, at));
        Ok(to)
    }

    /// See the field: where the segment starts in as_slice(), and where the
    /// checksum is in the segment.
    pub fn partial(&self) -> Option<(usize, usize)> {
        self.partial.map(|(start, at)| ((start - self.at) as usize, usize::from(at)))
    }

    /// The packet is a segment by now, and its checksum, at `at`, is left
    /// to do.
    pub fn set_partial(&mut self, at: usize) {
        self.partial = Some((self.at, at as u16));
    }

    /// The checksum is done.
    pub fn clear_partial(&mut self) {
        self.partial = None;
    }

    /// `part`, which is a slice of it, to keep: no copy.
    pub fn share(&self, part: &[u8]) -> Bytes {
        if let Some(b) = self.tail.as_ref().and_then(|t| within(t, part).map(|r| t.slice(r))) {
            return b;
        }
        let r = within(self.as_slice(), part).expect("a slice of the packet");
        Bytes { block: self.block.clone(), at: self.at + r.start as u32, len: part.len() as u32 }
    }

    /// It has no tail.
    pub fn into_bytes(self) -> Bytes {
        Bytes { block: self.block, at: self.at, len: self.len }
    }
}

/// Where in `all` its slice `part` is.
fn within(all: &[u8], part: &[u8]) -> Option<Range<usize>> {
    let start = (part.as_ptr() as usize).checked_sub(all.as_ptr() as usize)?;
    (start + part.len() <= all.len()).then(|| start..start + part.len())
}
