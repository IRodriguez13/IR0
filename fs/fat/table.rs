// SPDX-License-Identifier: GPL-3.0-only
//! The file allocation table: what follows each cluster, and which are free.

use crate::errno::{Result, EIO, ENOSPC};
use crate::fs::Medium;
use crate::sync::Mutex;

/// The first cluster that data has.
pub const FIRST: u32 = 2;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Width {
    Fat12,
    Fat16,
    Fat32,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Entry {
    Free,
    Next(u32),
    End,
}

/// Where the tables are. Positions are bytes of the medium.
pub struct Layout {
    pub width: Width,
    pub start: u64,
    /// Of one copy.
    pub len: u64,
    pub copies: u32,
    /// The only copy in use, or None: all are the same (FAT32).
    pub active: Option<u32>,
    /// Clusters of data are FIRST..end.
    pub end: u32,
}

struct Space {
    /// Where the last search ended.
    hint: u32,
    /// None: nobody counted them yet.
    free: Option<u32>,
    changed: bool,
}

pub struct Table {
    layout: Layout,
    space: Mutex<Space>,
}

/// Bytes of the table that a search reads at a time.
const CHUNK: usize = 512;

impl Table {
    pub fn new(layout: Layout) -> Self {
        Self { layout, space: Mutex::new(Space { hint: FIRST, free: None, changed: false }) }
    }

    pub fn clusters(&self) -> u32 {
        self.layout.end - FIRST
    }

    pub fn is_data(&self, cluster: u32) -> bool {
        (FIRST..self.layout.end).contains(&cluster)
    }

    /// Byte of its table where the entry of `cluster` begins, and its length.
    fn place(&self, cluster: u32) -> (u64, usize) {
        let cluster = u64::from(cluster);
        match self.layout.width {
            Width::Fat12 => (cluster + cluster / 2, 2),
            Width::Fat16 => (cluster * 2, 2),
            Width::Fat32 => (cluster * 4, 4),
        }
    }

    /// `raw` is the bytes at place().
    fn decode(&self, cluster: u32, raw: &[u8]) -> Result<Entry> {
        let mut word = [0; 4];
        word[..raw.len()].copy_from_slice(raw);
        let word = u32::from_le_bytes(word);
        let (value, reserved) = match self.layout.width {
            Width::Fat12 if cluster & 1 == 1 => (word >> 4, 0xff7),
            Width::Fat12 => (word & 0xfff, 0xff7),
            Width::Fat16 => (word, 0xfff7),
            Width::Fat32 => (word & 0x0fff_ffff, 0x0fff_fff7),
        };
        match value {
            0 => Ok(Entry::Free),
            next if self.is_data(next) => Ok(Entry::Next(next)),
            // A bad cluster is in no chain.
            end if end > reserved => Ok(Entry::End),
            _ => Err(EIO),
        }
    }

    fn get(&self, medium: &Medium, cluster: u32) -> Result<Entry> {
        if !self.is_data(cluster) {
            return Err(EIO);
        }
        let (at, len) = self.place(cluster);
        let mut raw = [0; 4];
        let copy = u64::from(self.layout.active.unwrap_or(0)) * self.layout.len;
        medium.read(self.layout.start + copy + at, &mut raw[..len])?;
        self.decode(cluster, &raw[..len])
    }

    /// With the space locked: FAT12 entries share a byte.
    fn set(&self, medium: &Medium, cluster: u32, entry: Entry) -> Result {
        if !self.is_data(cluster) {
            return Err(EIO);
        }
        let value = match entry {
            Entry::Free => 0,
            Entry::Next(next) => next,
            Entry::End => 0x0fff_ffff,
        };
        let (at, len) = self.place(cluster);
        let copies = match self.layout.active {
            Some(copy) => copy..copy + 1,
            None => 0..self.layout.copies,
        };
        for copy in copies {
            let pos = self.layout.start + u64::from(copy) * self.layout.len + at;
            let mut raw = [0; 4];
            medium.read(pos, &mut raw[..len])?;
            let old = u32::from_le_bytes(raw);
            let new = match self.layout.width {
                Width::Fat12 if cluster & 1 == 1 => old & 0xf | (value & 0xfff) << 4,
                Width::Fat12 => old & 0xf000 | value & 0xfff,
                Width::Fat16 => value & 0xffff,
                // The high 4 bits are not of the entry.
                Width::Fat32 => old & 0xf000_0000 | value,
            };
            medium.write(pos, &new.to_le_bytes()[..len])?;
        }
        Ok(())
    }

    /// What follows `cluster`; None at the end of its chain.
    pub fn next(&self, medium: &Medium, cluster: u32) -> Result<Option<u32>> {
        match self.get(medium, cluster)? {
            Entry::Next(next) => Ok(Some(next)),
            Entry::End => Ok(None),
            Entry::Free => Err(EIO),
        }
    }

    /// Give `each` the clusters of from..to and whether they are free, until it
    /// says false.
    fn scan(
        &self,
        medium: &Medium,
        from: u32,
        to: u32,
        mut each: impl FnMut(u32, bool) -> bool,
    ) -> Result {
        let mut cluster = from;
        let mut chunk = [0; CHUNK];

        while cluster < to {
            if self.layout.width == Width::Fat12 {
                // A bad cluster or a wild number is one in use.
                if !each(cluster, self.get(medium, cluster) == Ok(Entry::Free)) {
                    return Ok(());
                }
                cluster += 1;
                continue;
            }
            let (at, len) = self.place(cluster);
            let skip = at as usize % CHUNK;
            let count = ((CHUNK - skip) / len).min((to - cluster) as usize);
            let copy = u64::from(self.layout.active.unwrap_or(0)) * self.layout.len;
            let raw = &mut chunk[..count * len];
            medium.read(self.layout.start + copy + at, raw)?;
            for raw in raw.chunks_exact(len) {
                if !each(cluster, self.decode(cluster, raw) == Ok(Entry::Free)) {
                    return Ok(());
                }
                cluster += 1;
            }
        }
        Ok(())
    }

    /// A new last cluster of a chain, after `last` if it has one.
    pub fn append(&self, medium: &Medium, last: Option<u32>) -> Result<u32> {
        let mut space = self.space.lock();
        let mut found = None;
        let hint = space.hint.clamp(FIRST, self.layout.end);

        for (from, to) in [(hint, self.layout.end), (FIRST, hint)] {
            if found.is_none() {
                self.scan(medium, from, to, |cluster, free| {
                    found = free.then_some(cluster);
                    !free
                })?;
            }
        }
        let new = found.ok_or(ENOSPC)?;
        self.set(medium, new, Entry::End)?;
        if let Some(last) = last {
            if let Err(err) = self.set(medium, last, Entry::Next(new)) {
                let _ = self.set(medium, new, Entry::Free);
                return Err(err);
            }
        }
        space.hint = new + 1;
        space.free = space.free.map(|free| free.saturating_sub(1));
        space.changed = true;
        Ok(new)
    }

    /// The chain ends at `cluster`: what followed it is free.
    pub fn cut(&self, medium: &Medium, cluster: u32) -> Result {
        let rest = {
            let _space = self.space.lock();
            let rest = self.get(medium, cluster)?;
            self.set(medium, cluster, Entry::End)?;
            rest
        };
        match rest {
            Entry::Next(next) => self.free(medium, next),
            _ => Ok(()),
        }
    }

    /// Free the chain that begins at `cluster`. A damaged one ends at the first
    /// cluster that is free or is none, so one that turns in circles ends too.
    pub fn free(&self, medium: &Medium, cluster: u32) -> Result {
        let mut next = Some(cluster);

        while let Some(cluster) = next {
            // For each one: others may take clusters during a long chain.
            let mut space = self.space.lock();
            next = match self.get(medium, cluster)? {
                Entry::Free => return Err(EIO),
                Entry::Next(next) => Some(next),
                Entry::End => None,
            };
            self.set(medium, cluster, Entry::Free)?;
            space.free = space.free.map(|free| free + 1);
            space.changed = true;
        }
        Ok(())
    }

    /// How many are free: counted once, then kept.
    pub fn count_free(&self, medium: &Medium) -> Result<u32> {
        let mut space = self.space.lock();
        if let Some(free) = space.free {
            return Ok(free);
        }
        let mut count = 0;
        self.scan(medium, FIRST, self.layout.end, |_, free| {
            count += u32::from(free);
            true
        })?;
        space.free = Some(count);
        Ok(count)
    }

    /// (free, where to look next) for FSInfo; None if nothing changed.
    pub fn changes(&self) -> Option<(Option<u32>, u32)> {
        let space = self.space.lock();
        space.changed.then_some((space.free, space.hint))
    }
}
