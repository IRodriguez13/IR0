// SPDX-License-Identifier: GPL-3.0-only
//! What a file holds: a chain of clusters without holes.

use crate::errno::{Result, EFBIG, EIO, EISDIR, ENOSPC};
use crate::fs::Kind;
use crate::heap::HeapArray;

use super::dir::ATTR_ARCHIVE;
use super::inode::{now, there, Node, State};
use super::super_block::Volume;

const SIZE_MAX: u64 = u32::MAX as u64;
/// Places of a chain that are kept, so a far one is not looked for from the
/// beginning.
const SPOTS: usize = 8;
/// Zeros written at a time.
const ZEROS: usize = 16 * 1024;

/// What is known of a chain.
pub struct Chain {
    /// (which one, its number); 0 for none.
    spots: [(u32, u32); SPOTS],
    oldest: usize,
    len: Option<u32>,
}

impl Chain {
    pub const fn new() -> Self {
        Self { spots: [(0, 0); SPOTS], oldest: 0, len: None }
    }

    pub fn forget(&mut self) {
        *self = Self::new();
    }

    fn keep(&mut self, index: u32, cluster: u32) {
        self.spots[self.oldest] = (index, cluster);
        self.oldest = (self.oldest + 1) % SPOTS;
    }

    /// Cluster `index` of the chain that begins at `first`; None past its end,
    /// and then the last one is kept.
    fn at(&mut self, volume: &Volume, first: u32, index: u32) -> Result<Option<u32>> {
        if first == 0 {
            return Ok(None);
        }
        if !volume.table.is_data(first) || index > volume.table.clusters() {
            return Err(EIO);
        }
        let near = self.spots.iter().filter(|spot| spot.1 != 0 && spot.0 <= index);
        let mut at = near.copied().max_by_key(|spot| spot.0).unwrap_or((0, first));
        let from = at;
        while at.0 < index {
            match volume.table.next(&volume.medium, at.1)? {
                Some(next) => at = (at.0 + 1, next),
                None => break,
            }
        }
        if at != from {
            self.keep(at.0, at.1);
        }
        Ok((at.0 == index).then_some(at.1))
    }

    /// How many clusters it has. One that turns in circles is an error.
    pub fn len(&mut self, volume: &Volume, first: u32) -> Result<u32> {
        if let Some(len) = self.len {
            return Ok(len);
        }
        let mut len = 0;
        let mut next = (first != 0).then_some(first);
        while let Some(cluster) = next {
            len += 1;
            if len > volume.table.clusters() {
                return Err(EIO);
            }
            next = volume.table.next(&volume.medium, cluster)?;
        }
        self.len = Some(len);
        Ok(len)
    }
}

impl Volume {
    pub fn clusters_for(&self, size: u64) -> u32 {
        size.div_ceil(self.cluster_size.into()) as u32
    }

    /// Where byte `pos` of the file is, and how many of `want` follow it there.
    fn map(&self, state: &mut State, pos: u64, want: usize) -> Result<(u64, usize)> {
        let size = u64::from(self.cluster_size);
        let first = state.raw.start();
        let mut index = (pos / size) as u32;
        let begin = there(state.chain.at(self, first, index)?)?;
        let mut last = begin;
        let mut have = (size - pos % size) as usize;

        while have < want {
            index += 1;
            match state.chain.at(self, first, index)? {
                Some(next) if next == last + 1 => last = next,
                _ => break,
            }
            have += size as usize;
        }
        Ok((self.cluster_pos(begin) + pos % size, have.min(want)))
    }

    pub fn read_file(&self, node: &Node, buf: &mut [u8], pos: u64) -> Result<usize> {
        if node.kind == Kind::Directory {
            return Err(EISDIR);
        }
        let left = u64::from(node.state.lock().raw.size()).saturating_sub(pos);
        let count = (buf.len() as u64).min(left) as usize;
        let mut done = 0;

        while done < count {
            let here = pos + done as u64;
            let run = self.map(&mut node.state.lock(), here, count - done);
            let read = run.and_then(|(from, len)| {
                self.medium.read_data(from, &mut buf[done..done + len])?;
                Ok(len)
            });
            match read {
                Ok(len) => done += len,
                Err(err) if done == 0 => return Err(err),
                Err(_) => break,
            }
        }
        Ok(done)
    }

    pub fn write_file(&self, node: &Node, buf: &[u8], pos: u64) -> Result {
        let mut done = 0;

        while done < buf.len() {
            let here = pos + done as u64;
            let (to, len) = self.map(&mut node.state.lock(), here, buf.len() - done)?;
            self.medium.write_data(to, &buf[done..done + len])?;
            done += len;
        }
        Ok(())
    }

    /// Give the file `want` clusters if it has fewer. How many it has then: all
    /// that there were, when the volume is full.
    fn grow(&self, state: &mut State, want: u32) -> Result<u32> {
        let mut first = state.raw.start();
        let mut have = state.chain.len(self, first)?;

        while have < want {
            let last = match have {
                0 => None,
                _ => Some(there(state.chain.at(self, first, have - 1)?)?),
            };
            let new = match self.table.append(&self.medium, last) {
                Ok(new) => new,
                Err(ENOSPC) => break,
                Err(err) => return Err(err),
            };
            if last.is_none() {
                first = new;
                let mut raw = state.raw;
                raw.set_start(first);
                state.raw = raw;
            }
            state.chain.keep(have, new);
            have += 1;
            state.chain.len = Some(have);
        }
        Ok(have)
    }

    /// Leave the file with the clusters that `size` bytes need.
    fn shrink(&self, state: &mut State, size: u64) -> Result {
        let first = state.raw.start();
        let keep = self.clusters_for(size);

        if state.chain.len(self, first)? <= keep {
            return Ok(());
        }
        if keep == 0 {
            // The entry lets go of the chain before it is free for others.
            let mut raw = state.raw;
            raw.set_start(0);
            self.store(state, raw)?;
            state.chain.forget();
            return self.table.free(&self.medium, first);
        }
        let last = there(state.chain.at(self, first, keep - 1)?)?;
        state.chain.forget();
        self.table.cut(&self.medium, last)
    }

    fn zero(&self, state: &mut State, mut from: u64, to: u64) -> Result {
        if from >= to {
            return Ok(());
        }
        let zeros = HeapArray::new((to - from).min(ZEROS as u64) as usize, |_| 0u8)?;
        while from < to {
            let want = (to - from).min(zeros.len() as u64) as usize;
            let (at, len) = self.map(state, from, want)?;
            self.medium.write_data(at, &zeros[..len])?;
            from += len as u64;
        }
        Ok(())
    }

    /// The file is of `size` bytes, whose clusters it has. What it gains is
    /// zeros up to `zeros`; after that the caller writes.
    fn resize(&self, state: &mut State, size: u64, zeros: u64) -> Result {
        let old = u64::from(state.raw.size());
        self.zero(state, old, zeros)?;
        let mut raw = state.raw;
        raw.set_size(size as u32);
        self.store_written(state, raw)
    }

    /// store() for a file whose contents change.
    fn store_written(&self, state: &mut State, mut raw: super::dir::Raw) -> Result {
        raw.set_mtime(now());
        raw.set_attr(raw.attr() | ATTR_ARCHIVE);
        // grow() leaves a new beginning in the state alone.
        if let Some(pos) = state.pos {
            self.medium.write(pos, &raw.0)?;
        }
        state.raw = raw;
        Ok(())
    }

    pub fn reserve_file(&self, node: &Node, count: usize, pos: u64) -> Result<usize> {
        if node.kind == Kind::Directory {
            return Err(EISDIR);
        }
        if count == 0 {
            return Ok(0);
        }
        if pos >= SIZE_MAX {
            return Err(EFBIG);
        }
        let mut state = node.state.lock();
        let old = u64::from(state.raw.size());
        let mut end = (pos + count as u64).min(SIZE_MAX);

        if end <= old {
            let raw = state.raw;
            let mut touched = raw;
            touched.set_mtime(now());
            touched.set_attr(raw.attr() | ATTR_ARCHIVE);
            self.store(&mut state, touched)?;
            return Ok((end - pos) as usize);
        }
        let grown = self.grow(&mut state, self.clusters_for(end)).and_then(|have| {
            end = end.min(u64::from(have) * u64::from(self.cluster_size));
            if end <= pos {
                return Err(ENOSPC);
            }
            self.resize(&mut state, end.max(old), pos)
        });
        if let Err(err) = grown {
            let _ = self.shrink(&mut state, old);
            return Err(err);
        }
        Ok((end - pos) as usize)
    }

    pub fn truncate_file(&self, node: &Node, len: u64) -> Result {
        if node.kind == Kind::Directory {
            return Err(EISDIR);
        }
        if len > SIZE_MAX {
            return Err(EFBIG);
        }
        let mut state = node.state.lock();
        let old = u64::from(state.raw.size());

        if len <= old {
            let mut raw = state.raw;
            raw.set_size(len as u32);
            self.store_written(&mut state, raw)?;
            return self.shrink(&mut state, len);
        }
        let want = self.clusters_for(len);
        let grown = self.grow(&mut state, want).and_then(|have| {
            if have < want { Err(ENOSPC) } else { self.resize(&mut state, len, len) }
        });
        if grown.is_err() {
            let _ = self.shrink(&mut state, old);
        }
        grown
    }
}
