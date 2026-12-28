// SPDX-License-Identifier: GPL-3.0-only
//! The cgroup v2 hierarchy (Linux kernel/cgroup/cgroup.c, the default
//! hierarchy only): the tree of groups, how many tasks each has, and the
//! text of the interface files. Each task keeps its own group in the process
//! registry (Linux task->cgroups), so their number has no limit here; the
//! caller lists and moves them (cgroup.procs, cgroup.threads). No controller is built, so the files
//! that only exist with one are absent, and so is the freezer.
//!
//! Rust because the state is shared by fork, exit, the filesystem and procfs
//! from any CPU and indexes fixed tables by values that userspace writes:
//! the lock owns the tables, and every index is bounds-checked.

use core::fmt::Write;

use crate::errno::{Result, EACCES, EAGAIN, EBUSY, EEXIST, EINVAL, ENAMETOOLONG, ENOENT, ENOSPC, ENOTDIR, EOPNOTSUPP};
use crate::sync::SpinLock;
use crate::text::Text;

/// Groups, the root included.
const MAX_GROUPS: usize = 256;
/// Longest group name (Linux takes NAME_MAX).
const NAME_LEN: usize = 128;
const ROOT: usize = 0;
/// A max.depth or max.descendants of "max".
const UNLIMITED: u32 = u32::MAX;
/// Inode numbers of a group: its directory, then one for each file.
const INOS: u32 = 16;

const S_IFDIR: u32 = 0o040000;
const S_IFREG: u32 = 0o100000;

/// The interface files of a group (Linux cgroup_base_files).
#[derive(Clone, Copy, PartialEq, Eq)]
enum File {
    Type,
    Procs,
    Threads,
    Controllers,
    SubtreeControl,
    Events,
    MaxDescendants,
    MaxDepth,
    Stat,
}

impl File {
    const ALL: [File; 9] = [
        File::Type,
        File::Procs,
        File::Threads,
        File::Controllers,
        File::SubtreeControl,
        File::Events,
        File::MaxDescendants,
        File::MaxDepth,
        File::Stat,
    ];

    fn name(self) -> &'static [u8] {
        match self {
            File::Type => b"cgroup.type",
            File::Procs => b"cgroup.procs",
            File::Threads => b"cgroup.threads",
            File::Controllers => b"cgroup.controllers",
            File::SubtreeControl => b"cgroup.subtree_control",
            File::Events => b"cgroup.events",
            File::MaxDescendants => b"cgroup.max.descendants",
            File::MaxDepth => b"cgroup.max.depth",
            File::Stat => b"cgroup.stat",
        }
    }

    /// Linux CFTYPE_NOT_ON_ROOT: the root has no type, limits or events.
    fn on_root(self) -> bool {
        !matches!(self, File::Type | File::Events | File::MaxDescendants | File::MaxDepth)
    }

    fn slot(self) -> usize {
        match self {
            File::Type => 0,
            File::Procs => 1,
            File::Threads => 2,
            File::Controllers => 3,
            File::SubtreeControl => 4,
            File::Events => 5,
            File::MaxDescendants => 6,
            File::MaxDepth => 7,
            File::Stat => 8,
        }
    }

    fn of(group: usize, name: &[u8]) -> Option<File> {
        File::ALL
            .into_iter()
            .find(|f| f.name() == name && (group != ROOT || f.on_root()))
    }
}

/// Owner and permission bits of a directory or interface file
/// (Linux kernfs iattrs / kn->mode).
#[derive(Clone, Copy)]
struct NodeAttr {
    uid: u32,
    gid: u32,
    mode: u16,
}

impl NodeAttr {
    const DIR: NodeAttr = NodeAttr { uid: 0, gid: 0, mode: 0o755 };

    const fn file(mode: u16) -> NodeAttr {
        NodeAttr { uid: 0, gid: 0, mode }
    }
}

const fn default_files() -> [NodeAttr; 9] {
    [
        NodeAttr::file(0o644),
        NodeAttr::file(0o644),
        NodeAttr::file(0o644),
        NodeAttr::file(0o444),
        NodeAttr::file(0o644),
        NodeAttr::file(0o444),
        NodeAttr::file(0o644),
        NodeAttr::file(0o644),
        NodeAttr::file(0o444),
    ]
}

#[derive(Clone, Copy)]
struct Group {
    /// The root is always in use; another group while its name is set.
    name_len: u8,
    name: [u8; NAME_LEN],
    parent: u16,
    max_depth: u32,
    max_descendants: u32,
    /// Tasks whose own cgroup is this one; each task keeps its group in the
    /// process registry (Linux task->cgroups), this only counts them.
    tasks: u32,
    /// Which group this is of all there have been: a name or a slot of this
    /// table used again is another group.
    serial: u32,
    /// Times `populated` changed, for poll(2) (Linux kernfs of->event).
    events: u32,
    dir: NodeAttr,
    files: [NodeAttr; 9],
}

impl Group {
    const FREE: Group = Group {
        name_len: 0,
        name: [0; NAME_LEN],
        parent: 0,
        max_depth: UNLIMITED,
        max_descendants: UNLIMITED,
        tasks: 0,
        serial: 0,
        events: 0,
        dir: NodeAttr::DIR,
        files: default_files(),
    };

    /// A live group with the default modes, owned by root until chown.
    const fn born(serial: u32) -> Group {
        Group { serial, ..Group::FREE }
    }

    fn name(&self) -> &[u8] {
        &self.name[..self.name_len as usize]
    }

    fn file_attr(&self, f: File) -> NodeAttr {
        self.files[f.slot()]
    }

    fn file_attr_mut(&mut self, f: File) -> &mut NodeAttr {
        &mut self.files[f.slot()]
    }
}

struct Hierarchy {
    groups: [Group; MAX_GROUPS],
    /// The serial of the newest group.
    serial: u32,
}

impl Hierarchy {
    const fn new() -> Self {
        let mut groups = [Group::FREE; MAX_GROUPS];
        groups[ROOT] = Group::born(1);
        Self { groups, serial: 1 }
    }

    fn attr(&self, node: Node) -> NodeAttr {
        match node {
            Node::Dir(g) => self.groups[g].dir,
            Node::File(g, f) => self.groups[g].file_attr(f),
        }
    }

    fn attr_mut(&mut self, node: Node) -> &mut NodeAttr {
        match node {
            Node::Dir(g) => &mut self.groups[g].dir,
            Node::File(g, f) => self.groups[g].file_attr_mut(f),
        }
    }
}

/// Taken under the process registry lock (fork and exit), so a spinlock. Who
/// waits for cgroup.events is told with it held; nothing else is locked.
static TREE: SpinLock<Hierarchy> = SpinLock::new(Hierarchy::new());

/// What a path names.
#[derive(Clone, Copy)]
enum Node {
    Dir(usize),
    File(usize, File),
}

impl Hierarchy {
    fn used(&self, g: usize) -> bool {
        g == ROOT || self.groups[g].name_len != 0
    }

    fn parent(&self, g: usize) -> usize {
        self.groups[g].parent as usize
    }

    fn child(&self, dir: usize, name: &[u8]) -> Option<usize> {
        (1..MAX_GROUPS).find(|&g| self.used(g) && self.parent(g) == dir && self.groups[g].name() == name)
    }

    /// Is `g` `top` or below it?
    fn within(&self, mut g: usize, top: usize) -> bool {
        loop {
            if g == top {
                return true;
            }
            if g == ROOT {
                return false;
            }
            g = self.parent(g);
        }
    }

    fn resolve(&self, rel: &[u8]) -> Result<Node> {
        let mut node = Node::Dir(ROOT);
        for comp in rel.split(|&b| b == b'/') {
            let Node::Dir(dir) = node else {
                return Err(ENOTDIR);
            };
            node = match comp {
                b"" | b"." => Node::Dir(dir),
                b".." => Node::Dir(self.parent(dir)),
                _ => match self.child(dir, comp) {
                    Some(g) => Node::Dir(g),
                    None => Node::File(dir, File::of(dir, comp).ok_or(ENOENT)?),
                },
            };
        }
        Ok(node)
    }

    fn resolve_dir(&self, rel: &[u8]) -> Result<usize> {
        match self.resolve(rel)? {
            Node::Dir(g) => Ok(g),
            Node::File(..) => Err(ENOTDIR),
        }
    }

    fn populated(&self, g: usize) -> bool {
        (0..MAX_GROUPS).any(|c| self.used(c) && self.groups[c].tasks != 0 && self.within(c, g))
    }

    fn has_children(&self, g: usize) -> bool {
        (1..MAX_GROUPS).any(|c| self.used(c) && self.parent(c) == g)
    }

    fn descendants(&self, g: usize) -> usize {
        (1..MAX_GROUPS).filter(|&c| c != g && self.used(c) && self.within(c, g)).count()
    }

    fn ino(&self, node: Node) -> u32 {
        let (g, n) = match node {
            Node::Dir(g) => (g, 0),
            Node::File(g, f) => (g, f.slot() as u32 + 1),
        };
        self.groups[g].serial.wrapping_mul(INOS).wrapping_add(n)
    }

    /// Before the first task of `g` comes, or after its last one left: tell
    /// who watches cgroup.events of each group that this changes (Linux
    /// cgroup_update_populated()). One with other tasks stops it, and so
    /// would all above it.
    fn populated_changes(&mut self, g: usize) {
        let mut a = g;
        while a != ROOT && !self.populated(a) {
            self.groups[a].events = self.groups[a].events.wrapping_add(1);
            crate::cgroup::events_notify(self.ino(Node::Dir(a)), self.ino(Node::File(a, File::Events)));
            a = self.parent(a);
        }
    }

    fn enter(&mut self, g: usize) {
        if self.groups[g].tasks == 0 {
            self.populated_changes(g);
        }
        self.groups[g].tasks += 1;
    }

    fn leave(&mut self, g: usize) {
        if g >= MAX_GROUPS || self.groups[g].tasks == 0 {
            return;
        }
        self.groups[g].tasks -= 1;
        if self.groups[g].tasks == 0 {
            self.populated_changes(g);
        }
    }

    /// Linux cgroup_check_hierarchy_limits(): a new child of `parent`.
    fn may_add_child(&self, parent: usize) -> Result {
        let mut a = parent;
        let mut depth = 1;
        loop {
            let grp = &self.groups[a];
            if depth > grp.max_depth || self.descendants(a) as u32 >= grp.max_descendants {
                return Err(EAGAIN);
            }
            if a == ROOT {
                return Ok(());
            }
            a = self.parent(a);
            depth += 1;
        }
    }

    /// The path of `g` below the root: "/" for the root.
    fn write_path(&self, g: usize, out: &mut Text) {
        let mut chain = [0u16; MAX_GROUPS];
        let mut n = 0;
        let mut c = g;
        while c != ROOT && n < MAX_GROUPS {
            chain[n] = c as u16;
            n += 1;
            c = self.parent(c);
        }
        if n == 0 {
            let _ = out.write_str("/");
        }
        for &c in chain[..n].iter().rev() {
            let _ = out.write_str("/");
            let _ = out.write_str(core::str::from_utf8(self.groups[c as usize].name()).unwrap_or("?"));
        }
    }

}

fn write_limit(out: &mut Text, v: u32) {
    if v == UNLIMITED {
        let _ = out.write_str("max\n");
    } else {
        let _ = writeln!(out, "{v}");
    }
}

/// The text of a write, without the surrounding white space.
fn trimmed(data: &[u8]) -> &[u8] {
    let start = data.iter().position(|b| !b.is_ascii_whitespace()).unwrap_or(data.len());
    let end = data.iter().rposition(|b| !b.is_ascii_whitespace()).map_or(start, |e| e + 1);
    &data[start..end]
}

/// Linux kstrtoint(): an optional sign and decimal digits, nothing else.
fn parse_int(text: &[u8]) -> Result<i64> {
    let (neg, digits) = match text {
        [b'-', rest @ ..] => (true, rest),
        [b'+', rest @ ..] => (false, rest),
        _ => (false, text),
    };
    if digits.is_empty() || digits.len() > 10 {
        return Err(EINVAL);
    }
    let mut v: i64 = 0;
    for &d in digits {
        if !d.is_ascii_digit() {
            return Err(EINVAL);
        }
        v = v * 10 + (d - b'0') as i64;
    }
    Ok(if neg { -v } else { v })
}

/// "max" or a count (Linux cgroup_max_descendants_write()).
fn parse_limit(data: &[u8]) -> Result<u32> {
    let text = trimmed(data);
    if text == b"max" {
        return Ok(UNLIMITED);
    }
    match parse_int(text)? {
        v if (0..UNLIMITED as i64).contains(&v) => Ok(v as u32),
        _ => Err(EINVAL),
    }
}

/// The controllers Linux has on the default hierarchy. None is available
/// here, so enabling one is what Linux answers for a controller the parent
/// does not offer.
const CONTROLLERS: [&[u8]; 9] = [
    b"cpuset", b"cpu", b"io", b"memory", b"hugetlb", b"pids", b"rdma", b"misc", b"perf_event",
];

/// Linux cgroup_subtree_control_write(): "+name" and "-name" separated by
/// spaces. A name Linux does not know is EINVAL; one it knows but this
/// group does not offer, ENOENT when enabled, nothing when disabled.
fn subtree_control(data: &[u8]) -> Result {
    let mut enable = false;
    for tok in trimmed(data).split(|&b| b == b' ') {
        let (op, name) = match tok {
            [] => continue,
            [op, name @ ..] => (*op, name),
        };
        if !CONTROLLERS.contains(&name) || (op != b'+' && op != b'-') {
            return Err(EINVAL);
        }
        enable |= op == b'+';
    }
    if enable {
        Err(ENOENT)
    } else {
        Ok(())
    }
}

/// A group name for mkdir.
fn valid_name(name: &[u8]) -> Result {
    if name.len() > NAME_LEN {
        return Err(ENAMETOOLONG);
    }
    if name.is_empty() || name.contains(&b'\n') {
        return Err(EINVAL);
    }
    Ok(())
}

/// The last component of `rel` and the path of its directory.
fn split_last(rel: &[u8]) -> (&[u8], &[u8]) {
    let mut end = rel.len();
    while end > 0 && rel[end - 1] == b'/' {
        end -= 1;
    }
    let rel = &rel[..end];
    match rel.iter().rposition(|&b| b == b'/') {
        Some(i) => (&rel[..i], &rel[i + 1..]),
        None => (&[], rel),
    }
}

/// A task joins group `g`, or the root when `g` is gone; the group it joined.
pub fn charge(g: usize) -> usize {
    let mut t = TREE.lock();
    let g = if g < MAX_GROUPS && t.used(g) { g } else { ROOT };
    t.enter(g);
    g
}

/// A task of group `g` leaves it.
pub fn uncharge(g: usize) {
    TREE.lock().leave(g);
}

/// A task moves from group `from` to group `to`.
pub fn migrate(from: usize, to: usize) -> Result {
    let mut t = TREE.lock();
    if to >= MAX_GROUPS || !t.used(to) {
        return Err(ENOENT);
    }
    // In this order a group that holds both stays populated.
    t.enter(to);
    t.leave(from);
    Ok(())
}

/// The group whose cgroup.procs (threads false) or cgroup.threads (true)
/// `rel` names, None for its other files: those lists come from the tasks.
pub fn tasks_file(rel: &[u8]) -> Result<Option<(usize, bool)>> {
    match TREE.lock().resolve(rel)? {
        Node::File(g, File::Procs) => Ok(Some((g, false))),
        Node::File(g, File::Threads) => Ok(Some((g, true))),
        Node::File(..) => Ok(None),
        Node::Dir(_) => Err(crate::errno::EISDIR),
    }
}

/// Linux proc_cgroup_show() on the default hierarchy alone, for a task of
/// group `g`.
pub fn proc_show(g: usize, buf: &mut [u8]) -> Result<usize> {
    let mut out = Text::new(buf);
    let t = TREE.lock();
    let g = if g < MAX_GROUPS && t.used(g) { g } else { ROOT };
    let _ = out.write_str("0::");
    t.write_path(g, &mut out);
    let _ = out.write_str("\n");
    Ok(out.len())
}

pub fn stat(rel: &[u8]) -> Result<u32> {
    let t = TREE.lock();
    let node = t.resolve(rel)?;
    let perm = t.attr(node).mode as u32;
    match node {
        Node::Dir(_) => Ok(S_IFDIR | perm),
        Node::File(_, _) => Ok(S_IFREG | perm),
    }
}

pub fn ino(rel: &[u8]) -> Result<u32> {
    let t = TREE.lock();
    Ok(t.ino(t.resolve(rel)?))
}

/// Times `populated` changed in the cgroup.events `rel` names, None for
/// another node.
pub fn events(rel: &[u8]) -> Option<u32> {
    let t = TREE.lock();
    match t.resolve(rel) {
        Ok(Node::File(g, File::Events)) => Some(t.groups[g].events),
        _ => None,
    }
}

/// Owner of the node `rel` names. `stat()` is the mode of the same node.
pub fn ids(rel: &[u8]) -> Result<(u32, u32)> {
    let t = TREE.lock();
    let a = t.attr(t.resolve(rel)?);
    Ok((a.uid, a.gid))
}

/// Linux kernfs_setattr() ATTR_MODE: permission bits only.
pub fn chmod(rel: &[u8], mode: u32) -> Result {
    let mut t = TREE.lock();
    let node = t.resolve(rel)?;
    t.attr_mut(node).mode = (mode & 0o7777) as u16;
    Ok(())
}

/// Linux kernfs_setattr() ATTR_UID / ATTR_GID. `u32::MAX` leaves that id.
pub fn chown(rel: &[u8], uid: u32, gid: u32) -> Result {
    let mut t = TREE.lock();
    let node = t.resolve(rel)?;
    let a = t.attr_mut(node);
    if uid != u32::MAX {
        a.uid = uid;
    }
    if gid != u32::MAX {
        a.gid = gid;
    }
    Ok(())
}

/// The group `rel` names as a directory (Linux css_tryget_online_from_dir()).
pub fn dir_id(rel: &[u8]) -> Result<usize> {
    TREE.lock().resolve_dir(rel)
}

/// Entry `index` of a directory: its files, then its groups.
pub fn readdir(rel: &[u8], index: usize, name: &mut [u8]) -> Result<Option<(usize, bool)>> {
    let t = TREE.lock();
    let dir = t.resolve_dir(rel)?;
    let files = File::ALL.into_iter().filter(|f| dir != ROOT || f.on_root());
    let groups = (1..MAX_GROUPS).filter(|&g| t.used(g) && t.parent(g) == dir);
    let entry = files
        .map(|f| (f.name(), false))
        .chain(groups.map(|g| (t.groups[g].name(), true)))
        .nth(index);
    let Some((text, is_dir)) = entry else {
        return Ok(None);
    };
    if text.len() >= name.len() {
        return Err(ENAMETOOLONG);
    }
    name[..text.len()].copy_from_slice(text);
    name[text.len()] = 0;
    Ok(Some((text.len(), is_dir)))
}

pub fn show(rel: &[u8], buf: &mut [u8]) -> Result<usize> {
    let mut out = Text::new(buf);
    let t = TREE.lock();
    let Node::File(g, file) = t.resolve(rel)? else {
        return Err(crate::errno::EISDIR);
    };
    let grp = &t.groups[g];
    match file {
        File::Type => {
            let _ = out.write_str("domain\n");
        }
        // Listed by the caller from the tasks (tasks_file()).
        File::Procs | File::Threads => {}
        File::Controllers | File::SubtreeControl => {
            let _ = out.write_str("\n");
        }
        File::Events => {
            let _ = writeln!(out, "populated {}\nfrozen 0", t.populated(g) as u8);
        }
        File::MaxDescendants => write_limit(&mut out, grp.max_descendants),
        File::MaxDepth => write_limit(&mut out, grp.max_depth),
        File::Stat => {
            let _ = writeln!(out, "nr_descendants {}\nnr_dying_descendants 0", t.descendants(g));
        }
    }
    Ok(out.len())
}

pub fn store(rel: &[u8], data: &[u8]) -> Result {
    let (g, file) = match TREE.lock().resolve(rel)? {
        Node::File(g, f) => (g, f),
        Node::Dir(_) => return Err(crate::errno::EISDIR),
    };
    match file {
        // Moved by the caller, which holds the tasks (tasks_file()).
        File::Procs | File::Threads => Err(EINVAL),
        File::SubtreeControl => subtree_control(data),
        // Linux cgroup_type_write(): only "threaded", which needs a
        // threaded subtree this hierarchy does not have.
        File::Type => {
            if trimmed(data) == b"threaded" {
                Err(EOPNOTSUPP)
            } else {
                Err(EINVAL)
            }
        }
        File::MaxDescendants | File::MaxDepth => {
            let v = parse_limit(data)?;
            let mut t = TREE.lock();
            if !t.used(g) {
                return Err(ENOENT);
            }
            let grp = &mut t.groups[g];
            if file == File::MaxDepth {
                grp.max_depth = v;
            } else {
                grp.max_descendants = v;
            }
            Ok(())
        }
        File::Controllers | File::Events | File::Stat => Err(EACCES),
    }
}

pub fn mkdir(rel: &[u8]) -> Result {
    let (dir, name) = split_last(rel);
    valid_name(name)?;
    let mut t = TREE.lock();
    let parent = t.resolve_dir(dir)?;
    if name == b"." || name == b".." || t.child(parent, name).is_some() || File::of(parent, name).is_some() {
        return Err(EEXIST);
    }
    t.may_add_child(parent)?;
    let g = (1..MAX_GROUPS).find(|&g| !t.used(g)).ok_or(ENOSPC)?;
    t.serial = t.serial.wrapping_add(1);
    let serial = t.serial;
    let grp = &mut t.groups[g];
    *grp = Group::born(serial);
    grp.name[..name.len()].copy_from_slice(name);
    grp.name_len = name.len() as u8;
    grp.parent = parent as u16;
    Ok(())
}

/// Linux cgroup_destroy_locked(): EBUSY while it has tasks or children.
pub fn rmdir(rel: &[u8]) -> Result {
    let mut t = TREE.lock();
    let g = t.resolve_dir(rel)?;
    if g == ROOT || t.populated(g) || t.has_children(g) {
        return Err(EBUSY);
    }
    t.groups[g] = Group::FREE;
    Ok(())
}
