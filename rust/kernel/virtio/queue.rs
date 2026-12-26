// SPDX-License-Identifier: GPL-3.0-only
//! The split virtqueue (virtio 1.x, 2.7): the descriptor table, the ring
//! the driver fills and the ring the device returns, in one DMA buffer.

use crate::dma::{rmb, wmb, DmaBuf};
use crate::errno::{Result, EINVAL, ENOSPC};

const DESC_SIZE: usize = 16;
const DESC_F_NEXT: u16 = 1;
const DESC_F_WRITE: u16 = 2;
/// The used ring starts aligned to 4 (2.7.2).
const USED_ALIGN: usize = 4;
/// What IR0 asks for at most: enough for its requests, few pages.
pub const MAX_SIZE: u16 = 256;

/// A buffer of one request: the device reads it, or writes it.
#[derive(Clone, Copy)]
pub struct Buf {
    pub phys: u64,
    pub len: u32,
    pub device_writes: bool,
}

pub struct Queue {
    index: u16,
    size: u16,
    mem: DmaBuf,
    avail: usize,
    used: usize,
    free_head: u16,
    free: u16,
    avail_idx: u16,
    last_used: u16,
}

impl Queue {
    /// Queue `index` with `size` entries, a power of two.
    pub fn new(index: u16, size: u16) -> Result<Self> {
        if size == 0 || !size.is_power_of_two() {
            return Err(EINVAL);
        }
        let n = size as usize;
        let avail = n * DESC_SIZE;
        let used = (avail + 6 + 2 * n).next_multiple_of(USED_ALIGN);
        let mut mem = DmaBuf::zeroed(used + 6 + 8 * n)?;
        for i in 0..size {
            mem.write16(i as usize * DESC_SIZE + 14, i.wrapping_add(1));
        }
        Ok(Self {
            index,
            size,
            mem,
            avail,
            used,
            free_head: 0,
            free: size,
            avail_idx: 0,
            last_used: 0,
        })
    }

    pub fn index(&self) -> u16 {
        self.index
    }

    pub fn size(&self) -> u16 {
        self.size
    }

    /// Device addresses of the descriptor table, driver and device rings.
    pub fn addresses(&self) -> (u64, u64, u64) {
        (self.mem.phys(0), self.mem.phys(self.avail), self.mem.phys(self.used))
    }

    /// Chain `bufs` into one request and offer it to the device. Returns
    /// its head, which pop_used() gives back. The transport notifies.
    pub fn add(&mut self, bufs: &[Buf]) -> Result<u16> {
        if bufs.is_empty() {
            return Err(EINVAL);
        }
        if bufs.len() > self.free as usize {
            return Err(ENOSPC);
        }
        let head = self.free_head;
        let mut at = head;
        for (i, buf) in bufs.iter().enumerate() {
            let d = at as usize * DESC_SIZE;
            let next = self.mem.read16(d + 14);
            let mut flags = if buf.device_writes { DESC_F_WRITE } else { 0 };
            if i + 1 < bufs.len() {
                flags |= DESC_F_NEXT;
            }
            self.mem.write64(d, buf.phys);
            self.mem.write32(d + 8, buf.len);
            self.mem.write16(d + 12, flags);
            if i + 1 < bufs.len() {
                at = next;
            } else {
                self.free_head = next;
            }
        }
        self.free -= bufs.len() as u16;
        let slot = (self.avail_idx % self.size) as usize;
        self.mem.write16(self.avail + 4 + 2 * slot, head);
        // The device sees the descriptors and the entry before the index.
        wmb();
        self.avail_idx = self.avail_idx.wrapping_add(1);
        self.mem.write16(self.avail + 2, self.avail_idx);
        wmb();
        Ok(head)
    }

    /// Whether pop_used() has one to give.
    pub fn has_used(&self) -> bool {
        self.mem.read16(self.used + 2) != self.last_used
    }

    /// The next request the device finished: its head and how many bytes
    /// it wrote. Its descriptors are free again.
    pub fn pop_used(&mut self) -> Option<(u16, u32)> {
        let device_idx = self.mem.read16(self.used + 2);
        if device_idx == self.last_used {
            return None;
        }
        // The entry is read after the index that published it.
        rmb();
        let slot = (self.last_used % self.size) as usize;
        let head = self.mem.read32(self.used + 4 + 8 * slot) as u16;
        let len = self.mem.read32(self.used + 8 + 8 * slot);
        self.last_used = self.last_used.wrapping_add(1);
        if head >= self.size {
            return None;
        }
        let mut at = head;
        let mut n = 1;
        loop {
            let d = at as usize * DESC_SIZE;
            if self.mem.read16(d + 12) & DESC_F_NEXT == 0 || n >= self.size {
                break;
            }
            at = self.mem.read16(d + 14);
            n += 1;
        }
        self.mem.write16(at as usize * DESC_SIZE + 14, self.free_head);
        self.free_head = head;
        self.free += n;
        Some((head, len))
    }
}
