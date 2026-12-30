// SPDX-License-Identifier: GPL-3.0-only
//! Filesystems for the VFS (`<ir0/vfs_backend.h>`): one trait, whose methods
//! become the three tables of a struct file_system_type.
//!
//! The VFS holds the i_data_sem of a directory around the calls on its names,
//! shared for lookup() and readdir(), exclusive for the others; and that of a
//! file around those on its data, shared for read(). What the files of a
//! volume share has a lock of its own, taken inside.

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int, c_void, CStr};
use core::marker::PhantomData;
use core::ptr::NonNull;

use crate::arc::Arc;
use crate::bindings;
use crate::errno::{from_c, to_c, Result, EFBIG, EINVAL};

pub use bindings::VFS_NAME_MAX as NAME_MAX;

const S_IFDIR: u32 = 0o040000;
const S_IFREG: u32 = 0o100000;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    File,
    Directory,
}

/// What stat(2) tells of a file.
#[derive(Clone, Copy)]
pub struct Stat {
    pub number: u64,
    pub kind: Kind,
    pub mode: u32,
    pub links: u32,
    pub uid: u32,
    pub gid: u32,
    pub size: u64,
    pub block_size: u32,
    pub sectors: u64,
    pub atime: i64,
    pub mtime: i64,
    pub ctime: i64,
}

/// What statfs(2) tells of a volume.
pub struct Statfs {
    pub magic: u32,
    pub block_size: u32,
    pub blocks: u64,
    pub free: u64,
    pub name_max: u32,
}

/// What a setattr changes; None stays as it is.
pub struct Attributes {
    pub mode: Option<u32>,
    pub uid: Option<u32>,
    pub gid: Option<u32>,
    pub atime: Option<i64>,
    pub mtime: Option<i64>,
}

/// The disk a volume is on, through the caches of `<ir0/buffer.h>`.
pub struct Medium {
    dev: bindings::dev_t,
}

impl Medium {
    /// Names, tables: what the buffer cache keeps.
    pub fn read(&self, pos: u64, buf: &mut [u8]) -> Result {
        // SAFETY: C writes buf.len() bytes at most.
        from_c(unsafe { bindings::bdev_read(self.dev, pos, buf.as_mut_ptr().cast(), buf.len()) })
    }

    pub fn write(&self, pos: u64, buf: &[u8]) -> Result {
        // SAFETY: C reads buf.len() bytes at most.
        from_c(unsafe { bindings::bdev_write(self.dev, pos, buf.as_ptr().cast(), buf.len()) })
    }

    /// The data of files, which the page cache keeps.
    pub fn read_data(&self, pos: u64, buf: &mut [u8]) -> Result {
        // SAFETY: as in read().
        from_c(unsafe {
            bindings::bdev_read_direct(self.dev, pos, buf.as_mut_ptr().cast(), buf.len())
        })
    }

    pub fn write_data(&self, pos: u64, buf: &[u8]) -> Result {
        // SAFETY: as in write().
        from_c(unsafe {
            bindings::bdev_write_direct(self.dev, pos, buf.as_ptr().cast(), buf.len())
        })
    }

    /// Everything written is on the disk.
    pub fn sync(&self) -> Result {
        // SAFETY: C takes any device.
        from_c(unsafe { bindings::sync_blockdev(self.dev) })
    }

    /// `len` zeros.
    pub fn clear(&self, mut pos: u64, len: u64) -> Result {
        const ZERO: [u8; 512] = [0; 512];
        let end = pos + len;

        while pos < end {
            let n = (end - pos).min(ZERO.len() as u64);
            self.write(pos, &ZERO[..n as usize])?;
            pos += n;
        }
        Ok(())
    }
}

/// The inodes the VFS has of a volume, by number.
pub struct Inodes {
    sb: NonNull<bindings::super_block>,
}

// SAFETY: the C functions take their own locks, and the super_block outlives
// its volume.
unsafe impl Send for Inodes {}
// SAFETY: as above.
unsafe impl Sync for Inodes {}

impl Inodes {
    /// File `number` lost its last name. Whether somebody has it: then it lives
    /// until evict().
    pub fn orphan(&self, number: u64) -> bool {
        // SAFETY: a super_block with a volume; the result is not looked into.
        !unsafe { bindings::inode_orphan(self.sb.as_ptr(), number as _) }.is_null()
    }
}

/// The entries of a directory on their way to getdents(2).
pub struct Entries<'a> {
    out: &'a mut [bindings::vfs_dirent],
    used: usize,
}

impl Entries<'_> {
    /// False: there is no room for it. A name too long for the VFS is left out.
    pub fn push(&mut self, name: &[u8], kind: Kind, number: u64) -> bool {
        let Some(entry) = self.out.get_mut(self.used) else {
            return false;
        };
        if name.len() >= entry.name.len() {
            return true;
        }
        for (to, from) in entry.name.iter_mut().zip(name.iter().chain(&[0])) {
            *to = *from as c_char;
        }
        entry.type_ = match kind {
            Kind::File => bindings::DT_REG,
            Kind::Directory => bindings::DT_DIR,
        } as u8;
        entry.ino = number;
        self.used += 1;
        true
    }
}

/// A mounted volume of a filesystem on a disk; Node is what it keeps of each
/// file that somebody uses.
pub trait FileSystem: Send + Sync + Sized + 'static {
    type Node: Send + Sync + 'static;
    /// As mount(2) and /proc/filesystems call it.
    const NAME: &'static CStr;

    /// Which names are one: hash() is the same for those that same() joins.
    /// Neither sleeps nor takes a lock.
    fn hash(name: &[u8]) -> u32;
    fn same(a: &[u8], b: &[u8]) -> bool;

    /// The volume on `medium`. `options`: "a=1,b" of mount(2).
    fn mount(medium: Medium, inodes: Inodes, options: &[u8]) -> Result<Self>;
    /// Nobody uses it any more.
    fn unmount(&self);
    /// The number of the root directory.
    fn root(&self) -> u64;
    fn statfs(&self) -> Result<Statfs>;

    /// The node of file `number`, which is `name` in `dir`, or the root. More
    /// than one may be asked for the same file: each is closed.
    fn open(&self, number: u64, parent: Option<(&Self::Node, &[u8])>) -> Result<Arc<Self::Node>>;
    fn close(&self, node: &Self::Node);
    /// The file has no name, and lost its last user: its blocks go.
    fn evict(&self, node: &Self::Node);

    fn lookup(&self, dir: &Self::Node, name: &[u8]) -> Result<Stat>;
    fn stat(&self, node: &Self::Node) -> Result<Stat>;
    fn setattr(&self, node: &Self::Node, new: &Attributes) -> Result;
    fn readdir(&self, dir: &Self::Node, out: &mut Entries<'_>) -> Result;
    /// The VFS checked that `name` is free, or that the caller may remove it.
    fn create(&self, dir: &Self::Node, name: &[u8], mode: u32) -> Result;
    fn mkdir(&self, dir: &Self::Node, name: &[u8], mode: u32) -> Result;
    fn unlink(&self, dir: &Self::Node, name: &[u8]) -> Result;
    fn rmdir(&self, dir: &Self::Node, name: &[u8]) -> Result;
    /// `to` may exist: a file of the same kind, or an empty directory.
    fn rename(&self, from: (&Self::Node, &[u8]), to: (&Self::Node, &[u8])) -> Result;

    /// The bytes read: fewer at the end of the file.
    fn read(&self, node: &Self::Node, buf: &mut [u8], pos: u64) -> Result<usize>;
    /// All of a write but its data: blocks for `count` bytes, how many have
    /// them, the size and the times.
    fn reserve(&self, node: &Self::Node, count: usize, pos: u64) -> Result<usize>;
    /// The data of reserved blocks. Neither the size nor the times change.
    fn write_page(&self, node: &Self::Node, buf: &[u8], pos: u64) -> Result;
    fn truncate(&self, node: &Self::Node, len: u64) -> Result;
}

/// The struct file_system_type of T, for scripts/make/fs/<name>.mk to name.
#[repr(transparent)]
pub struct Type(UnsafeCell<bindings::file_system_type>);

// SAFETY: the C core alone changes it, under the lock of its list.
unsafe impl Sync for Type {}

impl Type {
    pub const fn of<T: FileSystem>() -> Self {
        Self(UnsafeCell::new(Tables::<T>::TYPE))
    }
}

/// `file_system!(vfat_fs_type, Volume)`: the symbol that the C table has.
macro_rules! file_system {
    ($symbol:ident, $volume:ty) => {
        #[allow(unsafe_code, non_upper_case_globals)]
        #[no_mangle]
        pub static $symbol: $crate::fs::Type = $crate::fs::Type::of::<$volume>();
    };
}
pub(crate) use file_system;

struct Tables<T>(PhantomData<T>);

impl<T: FileSystem> Tables<T> {
    const SUPER: bindings::super_operations = bindings::super_operations {
        open_inode: Some(open_inode::<T>),
        free_inode: Some(free_inode::<T>),
        evict_inode: Some(evict_inode::<T>),
        statfs: Some(statfs::<T>),
        remount: None,
    };
    const NAMES: bindings::inode_operations = bindings::inode_operations {
        own_locks: true,
        lookup: Some(lookup::<T>),
        stat: Some(stat::<T>),
        setattr: Some(setattr::<T>),
        readdir: Some(readdir::<T>),
        create: Some(create::<T>),
        mkdir: Some(mkdir::<T>),
        unlink: Some(unlink::<T>),
        rmdir: Some(rmdir::<T>),
        rename: Some(rename::<T>),
        // SAFETY: the rest are Option<fn>: all zeros is none.
        ..unsafe { core::mem::zeroed() }
    };
    const DATA: bindings::inode_io_operations = bindings::inode_io_operations {
        own_locks: true,
        page_cache: true,
        read: Some(read::<T>),
        write: Some(write::<T>),
        reserve: Some(reserve::<T>),
        writepage: Some(writepage::<T>),
        truncate: Some(truncate::<T>),
        // SAFETY: the rest are false and Option<fn>: all zeros is none.
        ..unsafe { core::mem::zeroed() }
    };
    const ENTRIES: bindings::dentry_operations = bindings::dentry_operations {
        d_hash: Some(d_hash::<T>),
        d_compare: Some(d_compare::<T>),
    };
    const TYPE: bindings::file_system_type = bindings::file_system_type {
        name: T::NAME.as_ptr(),
        fs_flags: bindings::FS_REQUIRES_DEV as c_int,
        s_op: &Self::SUPER,
        i_op: &Self::NAMES,
        io_op: &Self::DATA,
        d_op: &Self::ENTRIES,
        fill_super: Some(fill_super::<T>),
        kill_sb: Some(kill_sb::<T>),
        // SAFETY: Option<fn> and pointers that may be NULL.
        ..unsafe { core::mem::zeroed() }
    };
}

/// A NUL-terminated string of C; empty for NULL.
///
/// # Safety
///
/// `s` is NULL or a string that nobody changes during the call.
unsafe fn bytes<'a>(s: *const c_char) -> &'a [u8] {
    if s.is_null() {
        return &[];
    }
    // SAFETY: by the contract.
    unsafe { CStr::from_ptr(s) }.to_bytes()
}

/// # Safety
///
/// `len` bytes at `name`, which nobody changes during the call.
unsafe fn name_of<'a>(name: *const c_char, len: usize) -> &'a [u8] {
    if len == 0 {
        return &[];
    }
    // SAFETY: by the contract.
    unsafe { core::slice::from_raw_parts(name.cast(), len) }
}

extern "C" fn d_hash<T: FileSystem>(name: *const c_char, len: usize) -> core::ffi::c_uint {
    // SAFETY: the VFS gives a name of its own and its length.
    T::hash(unsafe { name_of(name, len) })
}

extern "C" fn d_compare<T: FileSystem>(
    a: *const c_char,
    alen: usize,
    b: *const c_char,
    blen: usize,
) -> bool {
    // A rename may be changing `a` under an RCU reader, who then does not use
    // the answer: same() gets bytes that stay as they are.
    let mut copy = [0; NAME_MAX as usize];
    let Some(copy) = copy.get_mut(..alen) else {
        return false;
    };
    // SAFETY: the VFS gives two names and their lengths.
    unsafe {
        core::ptr::copy_nonoverlapping(a.cast::<u8>(), copy.as_mut_ptr(), alen);
        T::same(copy, name_of(b, blen))
    }
}

/// The volume and the node of `inode`.
///
/// # Safety
///
/// `inode` is one that open_inode::<T>() filled, held for the call.
unsafe fn target<'a, T: FileSystem>(inode: *mut bindings::inode) -> (&'a T, &'a T::Node) {
    // SAFETY: fill_super() and open_inode() put an Arc of each there, that
    // kill_sb() and free_inode() take back when nobody calls any more.
    unsafe { (Arc::borrow((*(*inode).i_sb).s_fs_info), Arc::borrow((*inode).i_private)) }
}

extern "C" fn fill_super<T: FileSystem>(
    sb: *mut bindings::super_block,
    fc: *const bindings::fs_context,
) -> c_int {
    let mount = || {
        // SAFETY: a type of bytes and numbers: zeros are a value.
        let mut bdev: bindings::vfs_bdev = unsafe { core::mem::zeroed() };
        // SAFETY: C gives a context with strings, or NULL, that live for the
        // call; lookup_bdev() takes both.
        let options = unsafe {
            from_c(bindings::lookup_bdev((*fc).source, &mut bdev))?;
            bytes((*fc).options)
        };
        let inodes = Inodes { sb: NonNull::new(sb).ok_or(EINVAL)? };
        let volume = Arc::new(T::mount(Medium { dev: bdev.dev }, inodes, options)?)?;
        let root = volume.root();
        // SAFETY: a new super_block, that only this task has.
        unsafe {
            (*sb).s_root_ino = root as _;
            (*sb).s_fs_info = volume.into_raw();
        }
        Ok(())
    };
    to_c(mount())
}

extern "C" fn kill_sb<T: FileSystem>(sb: *mut bindings::super_block) {
    // SAFETY: the last use of the super_block; NULL when fill_super() failed.
    let volume = unsafe {
        if (*sb).s_fs_info.is_null() {
            return;
        }
        Arc::<T>::from_raw((*sb).s_fs_info)
    };
    volume.unmount();
    // SAFETY: as above.
    unsafe { (*sb).s_fs_info = core::ptr::null_mut() };
}

extern "C" fn statfs<T: FileSystem>(
    sb: *mut bindings::super_block,
    buf: *mut bindings::ir0_statfs,
) -> c_int {
    // SAFETY: a mounted volume, and a zeroed buffer of the caller.
    let (volume, buf) = unsafe { (Arc::<T>::borrow((*sb).s_fs_info), &mut *buf) };
    to_c(volume.statfs().map(|st| {
        buf.f_type = st.magic as _;
        buf.f_bsize = st.block_size as _;
        buf.f_frsize = st.block_size as _;
        buf.f_blocks = st.blocks as _;
        buf.f_bfree = st.free as _;
        buf.f_bavail = st.free as _;
        buf.f_namelen = st.name_max as _;
    }))
}

extern "C" fn open_inode<T: FileSystem>(
    inode: *mut bindings::inode,
    dir: *mut bindings::inode,
    name: *const c_char,
) -> c_int {
    // SAFETY: a new inode of a mounted volume; `dir` is NULL or an inode of it
    // whose names are locked.
    let opened = unsafe {
        let parent = (!dir.is_null()).then(|| (target::<T>(dir).1, bytes(name)));
        Arc::<T>::borrow((*(*inode).i_sb).s_fs_info).open((*inode).i_ino as u64, parent)
    };
    to_c(opened.map(|node| {
        // SAFETY: nobody else has the inode yet.
        unsafe { (*inode).i_private = node.into_raw() }
    }))
}

extern "C" fn free_inode<T: FileSystem>(inode: *mut bindings::inode) {
    // SAFETY: the last use of an inode that open_inode() filled.
    unsafe {
        let node = Arc::<T::Node>::from_raw((*inode).i_private);
        Arc::<T>::borrow((*(*inode).i_sb).s_fs_info).close(&node);
        (*inode).i_private = core::ptr::null_mut();
    }
}

extern "C" fn evict_inode<T: FileSystem>(inode: *mut bindings::inode) {
    // SAFETY: before free_inode().
    let (volume, node) = unsafe { target::<T>(inode) };
    volume.evict(node);
}

/// # Safety
///
/// `out` is a stat_t of the caller.
unsafe fn give_stat(st: Result<Stat>, out: *mut bindings::stat) -> c_int {
    to_c(st.map(|st| {
        // SAFETY: by the contract; numbers alone, for which zeros are a value.
        let out = unsafe {
            out.write(core::mem::zeroed());
            &mut *out
        };
        let kind = if st.kind == Kind::Directory { S_IFDIR } else { S_IFREG };
        out.st_ino = st.number as _;
        out.st_mode = (kind | st.mode) as _;
        out.st_nlink = st.links as _;
        out.st_uid = st.uid as _;
        out.st_gid = st.gid as _;
        out.st_size = st.size as _;
        out.st_blksize = st.block_size as _;
        out.st_blocks = st.sectors as _;
        out.st_atime = st.atime as _;
        out.st_mtime = st.mtime as _;
        out.st_ctime = st.ctime as _;
    }))
}

extern "C" fn lookup<T: FileSystem>(
    dir: *mut bindings::inode,
    name: *const c_char,
    st: *mut bindings::stat,
) -> c_int {
    // SAFETY: the VFS gives an inode of T, a string and a stat_t.
    unsafe {
        let (volume, node) = target::<T>(dir);
        give_stat(volume.lookup(node, bytes(name)), st)
    }
}

extern "C" fn stat<T: FileSystem>(inode: *mut bindings::inode, st: *mut bindings::stat) -> c_int {
    // SAFETY: as in lookup().
    unsafe {
        let (volume, node) = target::<T>(inode);
        give_stat(volume.stat(node), st)
    }
}

extern "C" fn setattr<T: FileSystem>(
    inode: *mut bindings::inode,
    ia: *const bindings::iattr,
) -> c_int {
    // SAFETY: the VFS gives an inode of T and a filled iattr.
    let ((volume, node), ia) = unsafe { (target::<T>(inode), &*ia) };
    let has = |bit: u32| ia.ia_valid & bit != 0;
    to_c(volume.setattr(
        node,
        &Attributes {
            mode: has(bindings::ATTR_MODE).then_some(ia.ia_mode as u32),
            uid: has(bindings::ATTR_UID).then_some(ia.ia_uid as u32),
            gid: has(bindings::ATTR_GID).then_some(ia.ia_gid as u32),
            atime: has(bindings::ATTR_ATIME).then_some(ia.ia_atime.tv_sec as i64),
            mtime: has(bindings::ATTR_MTIME).then_some(ia.ia_mtime.tv_sec as i64),
        },
    ))
}

extern "C" fn readdir<T: FileSystem>(
    dir: *mut bindings::inode,
    entries: *mut bindings::vfs_dirent,
    max: c_int,
) -> c_int {
    if entries.is_null() || max <= 0 {
        return EINVAL.to_c();
    }
    // SAFETY: an inode of T, and room for `max` entries, which are bytes and
    // numbers.
    let ((volume, node), out) =
        unsafe { (target::<T>(dir), core::slice::from_raw_parts_mut(entries, max as usize)) };
    let mut entries = Entries { out, used: 0 };
    match volume.readdir(node, &mut entries) {
        Ok(()) => entries.used as c_int,
        Err(err) => err.to_c(),
    }
}

/// The calls on one name of a directory.
macro_rules! on_name {
    ($($op:ident($($arg:ident: $ty:ty),*);)+) => {
        $(
            extern "C" fn $op<T: FileSystem>(
                dir: *mut bindings::inode,
                name: *const c_char
                $(, $arg: $ty)*
            ) -> c_int {
                // SAFETY: the VFS gives an inode of T and a string.
                let ((volume, node), name) = unsafe { (target::<T>(dir), bytes(name)) };
                to_c(volume.$op(node, name $(, $arg as u32)*))
            }
        )+
    };
}

on_name! {
    create(mode: bindings::mode_t);
    mkdir(mode: bindings::mode_t);
    unlink();
    rmdir();
}

extern "C" fn rename<T: FileSystem>(
    old_dir: *mut bindings::inode,
    old_name: *const c_char,
    new_dir: *mut bindings::inode,
    new_name: *const c_char,
) -> c_int {
    // SAFETY: the VFS gives two inodes of one volume of T and two strings.
    unsafe {
        let (volume, from) = target::<T>(old_dir);
        let (_, to) = target::<T>(new_dir);
        to_c(volume.rename((from, bytes(old_name)), (to, bytes(new_name))))
    }
}

/// `count` bytes at `offset`, checked: an offset that can be added to.
fn span(count: usize, offset: bindings::off_t) -> Result<u64> {
    let pos = u64::try_from(offset).map_err(|_| EINVAL)?;
    pos.checked_add(count as u64).ok_or(EFBIG)?;
    Ok(pos)
}

/// # Safety
///
/// `done` is a size_t of the caller.
unsafe fn give_done(result: Result<usize>, done: *mut usize) -> c_int {
    // SAFETY: by the contract.
    unsafe { *done = result.unwrap_or(0) };
    to_c(result.map(|_| ()))
}

extern "C" fn read<T: FileSystem>(
    inode: *mut bindings::inode,
    buf: *mut c_void,
    count: usize,
    done: *mut usize,
    offset: bindings::off_t,
) -> c_int {
    // SAFETY: an inode of T, `count` bytes of the kernel at buf, a size_t.
    unsafe {
        let (volume, node) = target::<T>(inode);
        let buf = if count == 0 { &mut [][..] } else { core::slice::from_raw_parts_mut(buf.cast(), count) };
        give_done(span(count, offset).and_then(|pos| volume.read(node, buf, pos)), done)
    }
}

extern "C" fn write<T: FileSystem>(
    inode: *mut bindings::inode,
    buf: *const c_void,
    count: usize,
    done: *mut usize,
    offset: bindings::off_t,
) -> c_int {
    // SAFETY: as in read().
    unsafe {
        let (volume, node) = target::<T>(inode);
        let buf: &[u8] = if count == 0 { &[] } else { core::slice::from_raw_parts(buf.cast(), count) };
        let write = |pos| {
            let count = volume.reserve(node, buf.len(), pos)?;
            volume.write_page(node, buf.get(..count).ok_or(EINVAL)?, pos)?;
            Ok(count)
        };
        give_done(span(count, offset).and_then(write), done)
    }
}

extern "C" fn reserve<T: FileSystem>(
    inode: *mut bindings::inode,
    count: usize,
    done: *mut usize,
    offset: bindings::off_t,
) -> c_int {
    // SAFETY: an inode of T and a size_t.
    unsafe {
        let (volume, node) = target::<T>(inode);
        give_done(span(count, offset).and_then(|pos| volume.reserve(node, count, pos)), done)
    }
}

extern "C" fn writepage<T: FileSystem>(
    inode: *mut bindings::inode,
    buf: *const c_void,
    count: usize,
    offset: bindings::off_t,
) -> c_int {
    // SAFETY: an inode of T and `count` bytes of the kernel at buf.
    unsafe {
        let (volume, node) = target::<T>(inode);
        let buf: &[u8] = if count == 0 { &[] } else { core::slice::from_raw_parts(buf.cast(), count) };
        to_c(span(count, offset).and_then(|pos| volume.write_page(node, buf, pos)))
    }
}

extern "C" fn truncate<T: FileSystem>(inode: *mut bindings::inode, len: usize) -> c_int {
    // SAFETY: an inode of T.
    let (volume, node) = unsafe { target::<T>(inode) };
    to_c(volume.truncate(node, len as u64))
}
