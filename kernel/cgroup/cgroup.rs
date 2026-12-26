// SPDX-License-Identifier: GPL-3.0-only
//! The cgroup v2 hierarchy (Linux kernel/cgroup/cgroup.c, the default
//! hierarchy only): the tree of groups, which group every task is in, and
//! the text of the interface files. No controller is built, so the files
//! that only exist with one are absent, and so is the freezer.
//!
//! Rust because the state is shared by fork, exit, the filesystem and procfs
//! from any CPU and indexes fixed tables by values that userspace writes:
//! the lock owns the tables, and every index is bounds-checked.
//!
//! Gap: Linux wakes inotify and poll waiters of cgroup.events when
//! `populated` changes; nothing is woken here yet.

use core::fmt::Write;

use crate::errno::{Result, EACCES, EAGAIN, EBUSY, EEXIST, EINVAL, ENAMETOOLONG, ENOENT, ENOSPC, ENOTDIR, EOPNOTSUPP, ESRCH};
use crate::sync::SpinLock;
use crate::text::Text;

/// Groups, the root included.
const MAX_GROUPS: usize = 256;
/// Tasks with a membership; one past it stays out of every list.
const MAX_TASKS: usize = 2048;
/// Longest group name (Linux takes NAME_MAX).
const NAME_LEN: usize = 128;
const ROOT: usize = 0;
/// A max.depth or max.descendants of "max".
const UNLIMITED: u32 = u32::MAX;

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

    fn mode(self) -> u32 {
        match self {
            File::Controllers | File::Events | File::Stat => 0o444,
            _ => 0o644,
        }
    }

    fn of(group: usize, name: &[u8]) -> Option<File> {
        File::ALL
            .into_iter()
            .find(|f| f.name() == name && (group != ROOT || f.on_root()))
    }
}

#[derive(Clone, Copy)]
struct Group {
    /// The root is always in use; another group while its name is set.
    name_len: u8,
    name: [u8; NAME_LEN],
    parent: u16,
    max_depth: u32,
    max_descendants: u32,
}

impl Group {
    const FREE: Group = Group {
        name_len: 0,
        name: [0; NAME_LEN],
        parent: 0,
        max_depth: UNLIMITED,
        max_descendants: UNLIMITED,
    };

    fn name(&self) -> &[u8] {
        &self.name[..self.name_len as usize]
    }
}

/// A task and its group; pid 0 is a free slot.
#[derive(Clone, Copy)]
struct Member {
    pid: i32,
    tgid: i32,
    group: u16,
}

impl Member {
    const FREE: Member = Member { pid: 0, tgid: 0, group: 0 };
}

struct Hierarchy {
    groups: [Group; MAX_GROUPS],
    tasks: [Member; MAX_TASKS],
}

/// Taken under the process registry lock (fork and exit), so a spinlock;
/// nothing else is locked while it is held.
static TREE: SpinLock<Hierarchy> = SpinLock::new(Hierarchy {
    groups: [Group::FREE; MAX_GROUPS],
    tasks: [Member::FREE; MAX_TASKS],
});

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

    fn member(&self, pid: i32) -> Option<usize> {
        if pid <= 0 {
            return None;
        }
        self.tasks.iter().position(|m| m.pid == pid)
    }

    fn populated(&self, g: usize) -> bool {
        self.tasks.iter().any(|m| m.pid != 0 && self.within(m.group as usize, g))
    }

    fn has_children(&self, g: usize) -> bool {
        (1..MAX_GROUPS).any(|c| self.used(c) && self.parent(c) == g)
    }

    fn descendants(&self, g: usize) -> usize {
        (1..MAX_GROUPS).filter(|&c| c != g && self.used(c) && self.within(c, g)).count()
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

    /// cgroup.procs: every process once, by its thread group id.
    fn write_procs(&self, g: usize, out: &mut Text) {
        for (i, m) in self.tasks.iter().enumerate() {
            if m.pid == 0 || m.group as usize != g {
                continue;
            }
            let listed = if m.pid == m.tgid {
                true
            } else {
                // A thread stands for its process when no leader or earlier
                // thread of it is listed.
                !self.tasks.iter().enumerate().any(|(j, o)| {
                    o.pid != 0 && o.tgid == m.tgid && o.group as usize == g && (o.pid == o.tgid || j < i)
                })
            };
            if listed {
                let _ = writeln!(out, "{}", m.tgid);
            }
        }
    }

    fn write_threads(&self, g: usize, out: &mut Text) {
        for m in self.tasks.iter().filter(|m| m.pid != 0 && m.group as usize == g) {
            let _ = writeln!(out, "{}", m.pid);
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

pub fn fork(pid: i32, tgid: i32, parent: i32) {
    if pid <= 0 {
        return;
    }
    let mut t = TREE.lock();
    let group = t.member(parent).map_or(0, |i| t.tasks[i].group);
    let slot = t.member(pid).or_else(|| t.tasks.iter().position(|m| m.pid == 0));
    if let Some(i) = slot {
        t.tasks[i] = Member { pid, tgid, group };
    }
}

pub fn exit(pid: i32) {
    let mut t = TREE.lock();
    if let Some(i) = t.member(pid) {
        t.tasks[i] = Member::FREE;
    }
}

pub fn pid_swap(a: i32, b: i32) {
    let mut t = TREE.lock();
    for m in t.tasks.iter_mut().filter(|m| m.pid != 0) {
        if m.pid == a {
            m.pid = b;
        } else if m.pid == b {
            m.pid = a;
        }
    }
}

/// Linux proc_cgroup_show() on the default hierarchy alone.
pub fn proc_show(pid: i32, buf: &mut [u8]) -> Result<usize> {
    let mut out = Text::new(buf);
    let t = TREE.lock();
    let g = t.member(pid).map_or(ROOT, |i| t.tasks[i].group as usize);
    let _ = out.write_str("0::");
    t.write_path(g, &mut out);
    let _ = out.write_str("\n");
    Ok(out.len())
}

pub fn stat(rel: &[u8]) -> Result<u32> {
    match TREE.lock().resolve(rel)? {
        Node::Dir(_) => Ok(S_IFDIR | 0o755),
        Node::File(_, f) => Ok(S_IFREG | f.mode()),
    }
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
        File::Procs => t.write_procs(g, &mut out),
        File::Threads => t.write_threads(g, &mut out),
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

/// Linux __cgroup_procs_write(): one pid per write, 0 for the writer. The
/// permission is kept simple: root, or the same effective user. A process
/// moves whole; a thread can only "move" to the domain it is in already
/// (Linux EOPNOTSUPP between domain groups).
fn attach(t_rel: &[u8], data: &[u8], self_pid: i32, euid: u32, whole: bool) -> Result {
    let pid = match parse_int(trimmed(data))? {
        0 => self_pid,
        p if p > 0 && p <= i32::MAX as i64 => p as i32,
        _ => return Err(ESRCH),
    };
    // The registry lock comes before the tree's.
    let (tgid, owner) = crate::cgroup::task_lookup(pid)?;
    if euid != 0 && euid != owner {
        return Err(EACCES);
    }
    let mut t = TREE.lock();
    let Node::File(dst, _) = t.resolve(t_rel)? else {
        return Err(crate::errno::EISDIR);
    };
    let Some(i) = t.member(pid) else {
        return Err(ESRCH);
    };
    if !whole {
        return if t.tasks[i].group as usize == dst { Ok(()) } else { Err(EOPNOTSUPP) };
    }
    for m in t.tasks.iter_mut().filter(|m| m.pid != 0 && m.tgid == tgid) {
        m.group = dst as u16;
    }
    Ok(())
}

pub fn store(rel: &[u8], data: &[u8], self_pid: i32, euid: u32) -> Result {
    let (g, file) = match TREE.lock().resolve(rel)? {
        Node::File(g, f) => (g, f),
        Node::Dir(_) => return Err(crate::errno::EISDIR),
    };
    match file {
        File::Procs => attach(rel, data, self_pid, euid, true),
        File::Threads => attach(rel, data, self_pid, euid, false),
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
    let grp = &mut t.groups[g];
    *grp = Group::FREE;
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
