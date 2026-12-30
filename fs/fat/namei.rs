// SPDX-License-Identifier: GPL-3.0-only
//! The names of a directory. Its i_data_sem is held, for writing where they
//! change.

use crate::errno::{Result, EISDIR, ENOENT, ENOTDIR, ENOTEMPTY};
use crate::fs::{Entries, Kind, Stat, NAME_MAX};

use super::dir::{is_dots, Found, Place, Raw, ATTR_ARCHIVE, ATTR_DIR};
use super::inode::{now, Node, ROOT};
use super::name::Name;
use super::super_block::Volume;

impl Volume {
    pub fn lookup_name(&self, dir: &Node, name: &[u8]) -> Result<Stat> {
        let entry = self.find(self.place(dir)?, &Name::parse(name)?)?;
        let number = self.number(entry.pos, &entry.raw)?;
        Ok(self.stat_of(number, &entry.raw, 0, 0))
    }

    pub fn list(&self, dir: &Node, out: &mut Entries<'_>) -> Result {
        let mut text = [0; NAME_MAX as usize];

        self.scan(self.place(dir)?, |entry| {
            if is_dots(&entry.raw) {
                return Ok(true);
            }
            let Some(name) = entry.name.text(&mut text) else {
                return Ok(true);
            };
            // 0: not one of its place; the VFS asks for it when it needs it.
            let number = self.live.lock().number_of(entry.pos).unwrap_or(0);
            Ok(out.push(name, entry.raw.kind(), number.into()))
        })
    }

    pub fn make_file(&self, dir: &Node, name: &[u8]) -> Result {
        let name = Name::parse_new(name)?;
        self.add(self.place(dir)?, &name, Raw::new(ATTR_ARCHIVE, 0, now()))?;
        self.touch_dir(dir, 0)
    }

    /// What ".." of a directory in `dir` says: 0 for the root.
    fn parent_start(&self, dir: &Node) -> u32 {
        if dir.number == ROOT { 0 } else { dir.state.lock().raw.start() }
    }

    pub fn make_dir(&self, dir: &Node, name: &[u8]) -> Result {
        let name = Name::parse_new(name)?;
        let place = self.place(dir)?;
        let start = self.new_dir_cluster(None)?;
        let pos = self.cluster_pos(start);
        let made = || {
            for (at, dots, to) in
                [(0, b".          ", start), (32, b"..         ", self.parent_start(dir))]
            {
                let mut raw = Raw::new(ATTR_DIR, to, now());
                raw.0[..11].copy_from_slice(dots);
                self.medium.write(pos + at, &raw.0)?;
            }
            self.add(place, &name, Raw::new(ATTR_DIR, start, now()))
        };
        if let Err(err) = made() {
            let _ = self.table.free(&self.medium, start);
            return Err(err);
        }
        self.touch_dir(dir, 1)
    }

    pub fn remove(&self, dir: &Node, name: &[u8], kind: Kind) -> Result {
        let place = self.place(dir)?;
        let entry = self.find(place, &Name::parse(name)?)?;

        match (entry.raw.kind(), kind) {
            (Kind::Directory, Kind::File) => return Err(EISDIR),
            (Kind::File, Kind::Directory) => return Err(ENOTDIR),
            (Kind::Directory, _) if !self.is_empty(Place::Chain(entry.raw.start()))? => {
                return Err(ENOTEMPTY);
            }
            _ => {}
        }
        self.delete(place, &entry)?;
        self.lost_name(&entry)?;
        self.touch_dir(dir, if kind == Kind::Directory { -1 } else { 0 })
    }

    /// Nothing leads to the file of `entry` any more. Its clusters go with its
    /// last user.
    fn lost_name(&self, entry: &Found) -> Result {
        let node = self.live.lock().node_at(entry.pos);
        let Some(node) = node else {
            return match entry.raw.start() {
                0 => Ok(()),
                start => self.table.free(&self.medium, start),
            };
        };
        node.state.lock().pos = None;
        self.live.lock().moved(node.number, entry.pos, None)?;
        if !self.inodes.orphan(node.number.into()) {
            self.free_data(&node);
        }
        Ok(())
    }

    /// add(), with room in the list of live files for its place.
    fn add_reserved(&self, place: Place, name: &Name, raw: Raw) -> Result<(u64, Raw)> {
        let added = self.add(place, name, raw)?;
        let room = self.live.lock().reserve_pos(added.0);
        if let Err(err) = room {
            self.unadd(added.0)?;
            return Err(err);
        }
        Ok(added)
    }

    /// Linux vfat_rename(). A file that is replaced leaves its entry to the
    /// other one: a single write changes whose name it is.
    pub fn rename_entry(&self, from: (&Node, &[u8]), to: (&Node, &[u8])) -> Result {
        let (old_dir, new_dir) = (from.0, to.0);
        let (old_place, new_place) = (self.place(old_dir)?, self.place(new_dir)?);
        let old = self.find(old_place, &Name::parse(from.1)?)?;
        let name = Name::parse_new(to.1)?;
        let gone = match self.find(new_place, &name) {
            Ok(entry) => Some(entry),
            Err(ENOENT) => None,
            Err(err) => return Err(err),
        };
        let is_dir = old.raw.kind() == Kind::Directory;
        if let Some(gone) = &gone {
            if gone.pos == old.pos {
                return Ok(());
            }
            match (is_dir, gone.raw.kind()) {
                (false, Kind::Directory) => return Err(EISDIR),
                (true, Kind::File) => return Err(ENOTDIR),
                (true, _) if !self.is_empty(Place::Chain(gone.raw.start()))? => {
                    return Err(ENOTEMPTY);
                }
                _ => {}
            }
        }

        let node = self.live.lock().node_at(old.pos);
        // Nobody writes the entry while it moves.
        let mut state = node.as_ref().map(|node| node.state.lock());
        let raw = state.as_ref().map_or(old.raw, |state| state.raw);
        let (pos, raw) = match &gone {
            Some(gone) => {
                let raw = raw.named_as(&gone.raw);
                self.live.lock().reserve_pos(gone.pos)?;
                self.medium.write(gone.pos, &raw.0)?;
                (gone.pos, raw)
            }
            None => self.add_reserved(new_place, &name, raw)?,
        };
        if let Some(gone) = &gone {
            self.lost_name(gone)?;
        }
        if let (Some(node), Some(state)) = (&node, &mut state) {
            self.live.lock().moved(node.number, old.pos, Some(pos))?;
            state.pos = Some(pos);
            state.raw = raw;
        }
        drop(state);
        self.delete(old_place, &old)?;
        if is_dir && old_dir.number != new_dir.number {
            let mut dots = Raw([0; 32]);
            let at = self.cluster_pos(raw.start()) + 32;
            self.medium.read(at, &mut dots.0)?;
            dots.set_start(self.parent_start(new_dir));
            self.medium.write(at, &dots.0)?;
        }
        let dirs = i32::from(is_dir);
        self.touch_dir(old_dir, -dirs)?;
        self.touch_dir(new_dir, dirs - i32::from(is_dir && gone.is_some()))
    }
}
