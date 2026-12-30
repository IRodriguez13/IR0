// SPDX-License-Identifier: GPL-3.0-only
//! Files in use: their numbers, which FAT has not, and their attributes.

use crate::arc::Arc;
use crate::clock;
use crate::errno::{Result, EIO, ENOENT, ENOTDIR, EPERM};
use crate::fs::{Attributes, Kind, Stat};
use crate::heap::{HeapArray, KVec};
use crate::sync::Mutex;

use super::dir::{Place, Raw, ATTR_DIR, ATTR_RO, SLOT};
use super::file::Chain;
use super::name::Name;
use super::super_block::Volume;

/// The number of the root directory, which has no entry.
pub const ROOT: u32 = 1;

const WRITE: u32 = 0o222;

pub struct Node {
    pub number: u32,
    pub kind: Kind,
    pub state: Mutex<State>,
}

pub struct State {
    /// The byte of its short entry; None for the root and a deleted file.
    pub pos: Option<u64>,
    /// That entry, always as the disk has it.
    pub raw: Raw,
    /// Directories in this one.
    pub dirs: u32,
    pub chain: Chain,
}

impl Node {
    fn new(volume: &Volume, number: u32, pos: Option<u64>, raw: Raw) -> Result<Arc<Self>> {
        let kind = raw.kind();
        let dirs = match kind {
            Kind::Directory if number == ROOT => volume.count_dirs(volume.root)?,
            Kind::Directory => volume.count_dirs(Place::Chain(raw.start()))?,
            Kind::File => 0,
        };
        Arc::new(Self {
            number,
            kind,
            state: Mutex::new(State { pos, raw, dirs, chain: Chain::new() }),
        })
    }
}

struct Seen {
    number: u32,
    /// Inodes of the VFS that have it.
    users: u32,
    node: Arc<Node>,
}

const BUCKETS: usize = 256;

/// The files somebody uses. A file has the number of the place of its entry,
/// unless a file that was there before and is in use has it. It keeps it when a
/// rename takes it to another place.
pub struct Live {
    by_number: HeapArray<KVec<Seen>>,
    /// (byte of the short entry, number)
    by_pos: HeapArray<KVec<(u64, u32)>>,
    /// The next number for one that cannot have its own.
    spare: u32,
}

fn slot_of(pos: u64) -> usize {
    (pos / u64::from(SLOT)) as usize % BUCKETS
}

impl Live {
    pub fn new() -> Result<Self> {
        Ok(Self {
            by_number: HeapArray::new(BUCKETS, |_| KVec::new())?,
            by_pos: HeapArray::new(BUCKETS, |_| KVec::new())?,
            spare: u32::MAX,
        })
    }

    fn seen(&mut self, number: u32) -> Option<&mut Seen> {
        self.by_number[number as usize % BUCKETS].iter_mut().find(|seen| seen.number == number)
    }

    fn has(&self, number: u32) -> bool {
        self.by_number[number as usize % BUCKETS].iter().any(|seen| seen.number == number)
    }

    fn number_at(&self, pos: u64) -> Option<u32> {
        self.by_pos[slot_of(pos)].iter().find(|at| at.0 == pos).map(|at| at.1)
    }

    /// The number of the entry at `pos`; None when a file elsewhere has it.
    pub fn number_of(&self, pos: u64) -> Option<u32> {
        if let Some(number) = self.number_at(pos) {
            return Some(number);
        }
        let own = (pos / u64::from(SLOT)) as u32;
        (own > ROOT && !self.has(own)).then_some(own)
    }

    pub fn node_at(&mut self, pos: u64) -> Option<Arc<Node>> {
        let number = self.number_at(pos)?;
        self.seen(number).map(|seen| seen.node.clone())
    }

    fn insert(&mut self, pos: Option<u64>, users: u32, node: Arc<Node>) -> Result {
        let number = node.number;
        self.by_number[number as usize % BUCKETS].reserve(1)?;
        if let Some(pos) = pos {
            self.by_pos[slot_of(pos)].push((pos, number))?;
        }
        self.by_number[number as usize % BUCKETS].push(Seen { number, users, node })
    }

    fn forget_pos(&mut self, pos: u64) {
        let bucket = &mut self.by_pos[slot_of(pos)];
        if let Some(at) = bucket.iter().position(|at| at.0 == pos) {
            bucket.remove(at);
        }
    }

    /// The entry of `number` is at `to` now, or nowhere. Only the first fails.
    pub fn moved(&mut self, number: u32, from: u64, to: Option<u64>) -> Result {
        if let Some(to) = to {
            self.by_pos[slot_of(to)].push((to, number))?;
        }
        self.forget_pos(from);
        Ok(())
    }

    /// Room for moved() to `to`.
    pub fn reserve_pos(&mut self, to: u64) -> Result {
        self.by_pos[slot_of(to)].reserve(1)
    }

    fn close(&mut self, number: u32, pos: Option<u64>) {
        let bucket = &mut self.by_number[number as usize % BUCKETS];
        let Some(at) = bucket.iter().position(|seen| seen.number == number) else {
            return;
        };
        bucket[at].users = bucket[at].users.saturating_sub(1);
        if bucket[at].users > 0 {
            return;
        }
        bucket.remove(at);
        if let Some(pos) = pos {
            self.forget_pos(pos);
        }
    }
}

impl Volume {
    pub fn close_node(&self, node: &Node) {
        // A rename holds the state until the list has the new place.
        let state = node.state.lock();
        self.live.lock().close(node.number, state.pos);
    }

    /// Where the slots of `node` are.
    pub fn place(&self, node: &Node) -> Result<Place> {
        if node.number == ROOT {
            return Ok(self.root);
        }
        if node.kind != Kind::Directory {
            return Err(ENOTDIR);
        }
        Ok(Place::Chain(node.state.lock().raw.start()))
    }

    /// The number of the entry `raw` at `pos`. One that is not that of its
    /// place is kept from here on, for the open() that follows.
    pub fn number(&self, pos: u64, raw: &Raw) -> Result<u32> {
        if let Some(number) = self.live.lock().number_of(pos) {
            return Ok(number);
        }
        let mut node = None;
        loop {
            let spare = {
                let mut live = self.live.lock();
                if let Some(number) = live.number_of(pos) {
                    return Ok(number);
                }
                if let Some(node) = node.take_if(|node: &mut Arc<Node>| !live.has(node.number)) {
                    let number = node.number;
                    live.insert(Some(pos), 0, node)?;
                    return Ok(number);
                }
                live.spare = if live.spare <= u32::MAX / 2 { u32::MAX } else { live.spare - 1 };
                live.spare
            };
            // It may read the disk: without the lock.
            node = Some(Node::new(self, spare, Some(pos), *raw)?);
        }
    }

    pub fn open_node(&self, number: u64, parent: Option<(&Node, &[u8])>) -> Result<Arc<Node>> {
        let number = u32::try_from(number).map_err(|_| ENOENT)?;
        if let Some(seen) = self.live.lock().seen(number) {
            seen.users += 1;
            return Ok(seen.node.clone());
        }
        let (pos, raw) = match parent {
            Some((dir, name)) => {
                let entry = self.find(self.place(dir)?, &Name::parse(name)?)?;
                (Some(entry.pos), entry.raw)
            }
            None => (None, Raw([0; SLOT as usize])),
        };
        let mut raw = raw;
        if pos.is_none() {
            raw.set_attr(ATTR_DIR);
        }
        let node = Node::new(self, number, pos, raw)?;
        let mut live = self.live.lock();
        // Another one may have opened it meanwhile.
        if let Some(seen) = live.seen(number) {
            seen.users += 1;
            return Ok(seen.node.clone());
        }
        if pos.is_some_and(|pos| live.number_of(pos) != Some(number)) {
            return Err(ENOENT);
        }
        live.insert(pos, 1, node.clone())?;
        Ok(node)
    }

    /// Write `raw` as the entry of the file of `state`, if it changed.
    pub fn store(&self, state: &mut State, raw: Raw) -> Result {
        if let (Some(pos), true) = (state.pos, raw != state.raw) {
            self.medium.write(pos, &raw.0)?;
        }
        state.raw = raw;
        Ok(())
    }

    /// The bits of a file that are fixed when the volume is mounted.
    fn mode(&self, raw: &Raw) -> u32 {
        match raw.kind() {
            Kind::Directory => 0o777 & !self.options.dmask,
            Kind::File if raw.attr() & ATTR_RO != 0 => 0o555 & !self.options.fmask,
            Kind::File => 0o777 & !self.options.fmask,
        }
    }

    pub fn stat_of(&self, number: u32, raw: &Raw, dirs: u32, clusters: u32) -> Stat {
        let used = u64::from(clusters) * u64::from(self.cluster_size);
        let directory = raw.kind() == Kind::Directory;
        // The root has no entry to have times in.
        let (atime, mtime) = if number == ROOT { (0, 0) } else { (raw.atime(), raw.mtime()) };
        Stat {
            number: number.into(),
            kind: raw.kind(),
            mode: self.mode(raw),
            links: if directory { dirs + 2 } else { 1 },
            uid: self.options.uid,
            gid: self.options.gid,
            size: if directory { used } else { raw.size().into() },
            block_size: self.cluster_size,
            sectors: used / 512,
            atime,
            mtime,
            ctime: mtime,
        }
    }

    pub fn stat_node(&self, node: &Node) -> Result<Stat> {
        let mut state = node.state.lock();
        let clusters = match (node.number == ROOT, self.root) {
            (true, Place::Fixed { len, .. }) => len.div_ceil(self.cluster_size.into()) as u32,
            (true, Place::Chain(first)) => state.chain.len(self, first)?,
            // By its size: a damaged one can be looked at, and removed.
            _ if node.kind == Kind::File => self.clusters_for(state.raw.size().into()),
            _ => {
                let first = state.raw.start();
                state.chain.len(self, first)?
            }
        };
        let mut stat = self.stat_of(node.number, &state.raw, state.dirs, clusters);
        if state.pos.is_none() && node.number != ROOT {
            stat.links = 0;
        }
        Ok(stat)
    }

    /// Linux fat_setattr(): FAT keeps one bit of the mode, and no owner.
    pub fn set_attributes(&self, node: &Node, new: &Attributes) -> Result {
        let mut state = node.state.lock();
        let mut raw = state.raw;
        let other_owner = new.uid.is_some_and(|uid| uid != self.options.uid)
            || new.gid.is_some_and(|gid| gid != self.options.gid);

        if other_owner && !self.options.quiet {
            return Err(EPERM);
        }
        if let Some(mode) = new.mode {
            let now = self.mode(&raw);
            let mask = if node.kind == Kind::Directory { self.options.dmask } else { self.options.fmask };
            let mode = mode & 0o777 & !mask;
            let write = mode & WRITE;
            let all = WRITE & !mask;
            let kept = mode & !WRITE == now & !WRITE
                && (write == all || (write == 0 && node.kind == Kind::File));
            if kept && node.kind == Kind::File {
                let ro = if write == 0 && all != 0 { ATTR_RO } else { 0 };
                raw.set_attr(raw.attr() & !ATTR_RO | ro);
            } else if !kept && !self.options.quiet {
                return Err(EPERM);
            }
        }
        if node.number == ROOT {
            return Ok(());
        }
        if let Some(atime) = new.atime {
            raw.set_atime(atime);
        }
        if let Some(mtime) = new.mtime {
            raw.set_mtime(mtime);
        }
        self.store(&mut state, raw)
    }

    /// The names of `dir` changed, and it has `more` directories.
    pub fn touch_dir(&self, dir: &Node, more: i32) -> Result {
        let mut state = dir.state.lock();
        state.dirs = state.dirs.saturating_add_signed(more);
        state.chain.forget();
        if dir.number == ROOT {
            return Ok(());
        }
        let mut raw = state.raw;
        raw.set_mtime(now());
        self.store(&mut state, raw)
    }

    /// The clusters of a file with no name and no users.
    pub fn free_data(&self, node: &Node) {
        let mut state = node.state.lock();
        let start = state.raw.start();
        state.raw.set_start(0);
        state.raw.set_size(0);
        state.chain.forget();
        if start != 0 && self.table.free(&self.medium, start).is_err() {
            crate::klog::error(c"VFAT", format_args!("the clusters of a deleted file are damaged"));
        }
    }
}

pub fn now() -> i64 {
    (clock::real_ns() / 1_000_000_000) as i64
}

/// The cluster of a chain that must have it.
pub fn there(cluster: Option<u32>) -> Result<u32> {
    cluster.ok_or(EIO)
}
