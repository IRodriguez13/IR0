// SPDX-License-Identifier: GPL-3.0-only
//! What a directory holds: 32-byte slots. A file has a short entry, and before
//! it the slots of its long name, the last part first.

use crate::errno::{Result, EEXIST, EIO, ENOENT, ENOSPC};
use crate::fs::Kind;

use super::name::{checksum, numbered, Name, Short, MAX};
use super::super_block::{le16, le32, Volume};
use super::time;

pub const SLOT: u32 = 32;
/// A directory is of 2 MiB at most.
const SLOTS_MAX: u32 = 1 << 16;
/// Units of a name in each long slot, and where they are in it.
const PART: usize = 13;
const PART_AT: [usize; PART] = [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30];
const LONG_MAX: usize = MAX.div_ceil(PART);
const LONG_LAST: u8 = 0x40;

const DELETED: u8 = 0xe5;

pub const ATTR_RO: u8 = 0x01;
const ATTR_LABEL: u8 = 0x08;
pub const ATTR_DIR: u8 = 0x10;
pub const ATTR_ARCHIVE: u8 = 0x20;
const ATTR_LONG: u8 = 0x0f;

/// Where the slots of a directory are.
#[derive(Clone, Copy)]
pub enum Place {
    /// The root of FAT12 and FAT16.
    Fixed { pos: u64, len: u64 },
    Chain(u32),
}

/// A short entry.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct Raw(pub [u8; SLOT as usize]);

impl Raw {
    pub fn new(attr: u8, start: u32, now: i64) -> Self {
        let mut raw = Self([0; SLOT as usize]);
        raw.0[11] = attr;
        raw.set_start(start);
        raw.set_mtime(now);
        raw.set_atime(now);
        let (date, clock) = time::from_unix(now);
        raw.0[13] = (now.rem_euclid(2) * 100) as u8;
        raw.put16(14, clock);
        raw.put16(16, date);
        raw
    }

    fn put16(&mut self, at: usize, value: u16) {
        self.0[at..at + 2].copy_from_slice(&value.to_le_bytes());
    }

    pub fn short(&self) -> Short {
        let mut short = [0; 11];
        short.copy_from_slice(&self.0[..11]);
        short
    }

    fn set_short(&mut self, short: &Short) {
        self.0[..11].copy_from_slice(short);
        self.0[12] = 0;
    }

    /// The name of `other` with the rest of this one.
    pub fn named_as(mut self, other: &Raw) -> Self {
        self.0[..11].copy_from_slice(&other.0[..11]);
        self.0[12] = other.0[12];
        self
    }

    pub fn attr(&self) -> u8 {
        self.0[11]
    }

    pub fn set_attr(&mut self, attr: u8) {
        self.0[11] = attr;
    }

    pub fn kind(&self) -> Kind {
        if self.attr() & ATTR_DIR != 0 { Kind::Directory } else { Kind::File }
    }

    /// The first cluster; 0 for none.
    pub fn start(&self) -> u32 {
        u32::from(le16(&self.0, 20)) << 16 | u32::from(le16(&self.0, 26))
    }

    pub fn set_start(&mut self, start: u32) {
        self.put16(20, (start >> 16) as u16);
        self.put16(26, start as u16);
    }

    pub fn size(&self) -> u32 {
        le32(&self.0, 28)
    }

    pub fn set_size(&mut self, size: u32) {
        self.0[28..].copy_from_slice(&size.to_le_bytes());
    }

    pub fn mtime(&self) -> i64 {
        time::to_unix(le16(&self.0, 24), le16(&self.0, 22))
    }

    pub fn set_mtime(&mut self, unix: i64) {
        let (date, clock) = time::from_unix(unix);
        self.put16(22, clock);
        self.put16(24, date);
    }

    /// The day alone.
    pub fn atime(&self) -> i64 {
        time::to_unix(le16(&self.0, 18), 0)
    }

    pub fn set_atime(&mut self, unix: i64) {
        self.put16(18, time::from_unix(unix).0);
    }
}

/// An entry of a directory: slots first..=slot, the short one at byte `pos`.
pub struct Found {
    first: u32,
    slot: u32,
    pub pos: u64,
    pub raw: Raw,
    pub name: Name,
}

/// Finds slots, going forward best.
struct Cursor<'a> {
    volume: &'a Volume,
    place: Place,
    /// (which one of the chain, its number)
    at: Option<(u32, u32)>,
}

impl<'a> Cursor<'a> {
    fn new(volume: &'a Volume, place: Place) -> Self {
        Self { volume, place, at: None }
    }

    /// The byte of `slot`; None past the end.
    fn pos(&mut self, slot: u32) -> Result<Option<u64>> {
        if slot >= SLOTS_MAX {
            return Ok(None);
        }
        let byte = slot * SLOT;
        let first = match self.place {
            Place::Fixed { pos, len } => {
                return Ok((u64::from(byte) < len).then_some(pos + u64::from(byte)));
            }
            Place::Chain(first) => first,
        };
        if !self.volume.table.is_data(first) {
            return Err(EIO);
        }
        let index = byte / self.volume.cluster_size;
        let mut at = self.at.filter(|at| at.0 <= index).unwrap_or((0, first));
        while at.0 < index {
            match self.volume.table.next(&self.volume.medium, at.1)? {
                Some(next) => at = (at.0 + 1, next),
                None => {
                    self.at = Some(at);
                    return Ok(None);
                }
            }
        }
        self.at = Some(at);
        Ok(Some(self.volume.cluster_pos(at.1) + u64::from(byte % self.volume.cluster_size)))
    }
}

/// The parts of a long name on the way to its short entry.
struct Long {
    units: [u16; LONG_MAX * PART],
    first: u32,
    /// The part that comes next; 0 when all came.
    left: u8,
    sum: u8,
    valid: bool,
}

impl Long {
    fn take(&mut self, slot: u32, raw: &[u8]) {
        let order = raw[0] & !LONG_LAST;
        if raw[0] & LONG_LAST != 0 {
            self.valid = (1..=LONG_MAX as u8).contains(&order);
            self.units = [0; LONG_MAX * PART];
            self.first = slot;
            self.left = order;
            self.sum = raw[13];
        }
        self.valid &= order != 0 && order == self.left && raw[13] == self.sum;
        if !self.valid {
            return;
        }
        self.left -= 1;
        let part = &mut self.units[usize::from(self.left) * PART..][..PART];
        for (unit, at) in part.iter_mut().zip(PART_AT) {
            *unit = le16(raw, at);
        }
    }
}

impl Volume {
    /// Give `each` the entries at `place`, "." and ".." too, until it says
    /// false.
    pub fn scan(&self, place: Place, mut each: impl FnMut(&Found) -> Result<bool>) -> Result {
        let mut cursor = Cursor::new(self, place);
        let mut sector = [0; 512];
        let mut long =
            Long { units: [0; LONG_MAX * PART], first: 0, left: 0, sum: 0, valid: false };

        for slot in 0..SLOTS_MAX {
            let Some(pos) = cursor.pos(slot)? else {
                break;
            };
            let at = pos as usize % sector.len();
            if at == 0 {
                self.medium.read(pos, &mut sector)?;
            }
            let mut raw = Raw([0; SLOT as usize]);
            raw.0.copy_from_slice(&sector[at..at + SLOT as usize]);
            match raw.0[0] {
                0 => break,
                DELETED => {
                    long.valid = false;
                    continue;
                }
                _ if raw.attr() & 0x3f == ATTR_LONG => {
                    long.take(slot, &raw.0);
                    continue;
                }
                _ => {}
            }
            let whole = long.valid && long.left == 0 && long.sum == checksum(&raw.short());
            long.valid = false;
            if raw.attr() & ATTR_LABEL != 0 {
                continue;
            }
            let name = if whole {
                Name::from_long(&long.units)
            } else {
                Name::from_short(&raw.short(), raw.0[12])
            };
            let first = if whole { long.first } else { slot };
            if !each(&Found { first, slot, pos, raw, name })? {
                break;
            }
        }
        Ok(())
    }

    /// The entry `name`. The short name of a file that has a long one finds
    /// nothing: the VFS would have two names for one entry.
    pub fn find(&self, place: Place, name: &Name) -> Result<Found> {
        let mut found = None;

        self.scan(place, |entry| {
            if !is_dots(&entry.raw) && entry.name.same(name) {
                found = Some(Found { name: Name::empty(), ..*entry });
            }
            Ok(found.is_none())
        })?;
        found.ok_or(ENOENT)
    }

    pub fn is_empty(&self, place: Place) -> Result<bool> {
        let mut empty = true;

        self.scan(place, |entry| {
            empty = is_dots(&entry.raw);
            Ok(empty)
        })?;
        Ok(empty)
    }

    /// Directories in the one at `place`.
    pub fn count_dirs(&self, place: Place) -> Result<u32> {
        let mut dirs = 0;

        self.scan(place, |entry| {
            dirs += u32::from(entry.raw.kind() == Kind::Directory && !is_dots(&entry.raw));
            Ok(true)
        })?;
        Ok(dirs)
    }

    /// A short name for `name` that nobody has at `place`, and whether it needs
    /// the long one too.
    fn pick_short(&self, place: Place, name: &Name) -> Result<(Short, bool)> {
        if let Some(short) = name.exact_short() {
            return if self.has_short(place, &short)? { Err(EEXIST) } else { Ok((short, false)) };
        }
        let (short, exact) = name.shorten();
        let mut taken = 0u32;

        self.scan(place, |entry| {
            let other = entry.raw.short();
            taken |= u32::from(exact && other == short);
            for n in 1..=9 {
                taken |= u32::from(other == numbered(&short, n)) << n;
            }
            Ok(true)
        })?;
        if exact && taken & 1 == 0 {
            return Ok((short, true));
        }
        if let Some(n) = (1..=9).find(|n| taken & 1 << n == 0) {
            return Ok((numbered(&short, n), true));
        }
        // Many alike: the name itself says where to begin, as in Windows NT.
        let mut n = name.units().iter().fold(0u32, |sum, &unit| {
            sum.wrapping_mul(31).wrapping_add(unit.into())
        });
        for _ in 0..SLOTS_MAX {
            let short = numbered(&short, 10 + n % 999_990);
            if !self.has_short(place, &short)? {
                return Ok((short, true));
            }
            n = n.wrapping_add(1);
        }
        Err(ENOSPC)
    }

    fn has_short(&self, place: Place, short: &Short) -> Result<bool> {
        let mut has = false;

        self.scan(place, |entry| {
            has = entry.raw.short() == *short;
            Ok(!has)
        })?;
        Ok(has)
    }

    /// The first of `count` free slots that follow each other. The directory
    /// grows when it has none.
    fn room(&self, place: Place, count: u32) -> Result<u32> {
        let mut cursor = Cursor::new(self, place);
        let mut run = 0;
        let mut ended = false;

        for slot in 0..SLOTS_MAX {
            let pos = match cursor.pos(slot)? {
                Some(pos) => pos,
                None => {
                    let (Place::Chain(_), Some((_, last))) = (place, cursor.at) else {
                        return Err(ENOSPC);
                    };
                    let new = self.new_dir_cluster(Some(last))?;
                    self.cluster_pos(new)
                }
            };
            let mut mark = [0];
            self.medium.read(pos, &mut mark)?;
            ended |= mark[0] == 0;
            run = if ended || mark[0] == DELETED { run + 1 } else { 0 };
            if run < count {
                continue;
            }
            // What is after the end was never cleared by some: it stays so.
            if ended {
                if let Some(next) = cursor.pos(slot + 1)? {
                    self.medium.write(next, &[0])?;
                }
            }
            return Ok(slot + 1 - count);
        }
        Err(ENOSPC)
    }

    /// A cluster of free slots, at the end of a chain or by itself.
    pub fn new_dir_cluster(&self, last: Option<u32>) -> Result<u32> {
        let new = self.table.append(&self.medium, last)?;
        let cleared = self.medium.clear(self.cluster_pos(new), self.cluster_size.into());
        if let Err(err) = cleared {
            let _ = match last {
                Some(last) => self.table.cut(&self.medium, last),
                None => self.table.free(&self.medium, new),
            };
            return Err(err);
        }
        Ok(new)
    }

    /// Put `raw` at `place` as `name`. The short entry goes last: until then
    /// there is no file. Its byte, and what is there.
    pub fn add(&self, place: Place, name: &Name, mut raw: Raw) -> Result<(u64, Raw)> {
        let (short, long) = self.pick_short(place, name)?;
        let units = name.units();
        let parts = if long { units.len().div_ceil(PART) as u32 } else { 0 };
        let first = self.room(place, parts + 1)?;
        let mut cursor = Cursor::new(self, place);
        let sum = checksum(&short);

        for part in (0..parts).rev() {
            let mut slot = [0; SLOT as usize];
            let from = part as usize * PART;
            slot[0] = part as u8 + 1 | if part + 1 == parts { LONG_LAST } else { 0 };
            slot[11] = ATTR_LONG;
            slot[13] = sum;
            for (i, at) in PART_AT.into_iter().enumerate() {
                // One zero ends the name, and the rest is of ones.
                let unit = match units.get(from + i) {
                    Some(&unit) => unit,
                    None if from + i == units.len() => 0,
                    None => 0xffff,
                };
                slot[at..at + 2].copy_from_slice(&unit.to_le_bytes());
            }
            let pos = cursor.pos(first + parts - 1 - part)?.ok_or(EIO)?;
            self.medium.write(pos, &slot)?;
        }
        raw.set_short(&short);
        let pos = cursor.pos(first + parts)?.ok_or(EIO)?;
        self.medium.write(pos, &raw.0)?;
        Ok((pos, raw))
    }

    /// Mark the slots of `entry` free, the short one first.
    pub fn delete(&self, place: Place, entry: &Found) -> Result {
        let mut cursor = Cursor::new(self, place);

        self.medium.write(entry.pos, &[DELETED])?;
        for slot in entry.first..entry.slot {
            let pos = cursor.pos(slot)?.ok_or(EIO)?;
            self.medium.write(pos, &[DELETED])?;
        }
        Ok(())
    }

    /// Take back the entry that add() just put at `pos`.
    pub fn unadd(&self, pos: u64) -> Result {
        self.medium.write(pos, &[DELETED])
    }
}

pub fn is_dots(raw: &Raw) -> bool {
    matches!(&raw.short(), b".          " | b"..         ")
}
