// SPDX-License-Identifier: GPL-3.0-only
//! A volume: its boot sector, its options, and the calls of the VFS.

use core::ffi::CStr;

use crate::arc::Arc;
use crate::errno::{Result, EINVAL};
use crate::fs::{Attributes, Entries, FileSystem, Inodes, Medium, Stat, Statfs};
use crate::sync::Mutex;
use crate::task;

use super::dir::Place;
use super::inode::{Live, Node, ROOT};
use super::name;
use super::table::{Layout, Table, Width, FIRST};

const MAGIC: u32 = 0x4d44;
const BOOT: usize = 512;
/// Most clusters of a FAT12, by the kinds of Linux.
const FAT12_MAX: u32 = 0xff4;
const FAT16_MAX: u32 = 0xfff4;
const FAT32_MAX: u32 = 0x0fff_fff6;

pub fn le16(raw: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([raw[at], raw[at + 1]])
}

pub fn le32(raw: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([raw[at], raw[at + 1], raw[at + 2], raw[at + 3]])
}

/// What the disk cannot tell of a file.
pub struct Options {
    pub uid: u32,
    pub gid: u32,
    /// The bits that files and directories do not have.
    pub fmask: u32,
    pub dmask: u32,
    /// A chmod or chown that cannot be kept is no error.
    pub quiet: bool,
}

pub struct Volume {
    pub medium: Medium,
    pub inodes: Inodes,
    pub options: Options,
    pub table: Table,
    pub live: Mutex<Live>,
    pub root: Place,
    pub cluster_size: u32,
    /// Where cluster FIRST begins.
    data: u64,
    fsinfo: Option<u64>,
}

/// What a boot sector says, checked.
struct Boot {
    layout: Layout,
    root: Place,
    cluster_size: u32,
    data: u64,
    fsinfo: Option<u64>,
}

fn parse_boot(raw: &[u8; BOOT]) -> Result<Boot> {
    let sector = u32::from(le16(raw, 11));
    let per_cluster = u32::from(raw[13]);
    let reserved = u64::from(le16(raw, 14));
    let copies = u32::from(raw[16]);
    let root_entries = u32::from(le16(raw, 17));
    let media = raw[21];
    let (fat16_len, fat32_len) = (u32::from(le16(raw, 22)), le32(raw, 36));
    let total = match le16(raw, 19) {
        0 => le32(raw, 32),
        small => small.into(),
    };
    let wide = fat16_len == 0;
    let table_len = if wide { fat32_len } else { fat16_len };

    if !(512..=4096).contains(&sector)
        || !sector.is_power_of_two()
        || !per_cluster.is_power_of_two()
        || reserved == 0
        || copies == 0
        || table_len == 0
        || (media < 0xf8 && media != 0xf0)
        || root_entries % (sector / 32) != 0
    {
        return Err(EINVAL);
    }
    let sector = u64::from(sector);
    let start = reserved * sector;
    let len = u64::from(table_len) * sector;
    let root_pos = start + u64::from(copies) * len;
    let root_len = u64::from(root_entries) * 32;
    let data = root_pos + root_len;
    let cluster_size = sector as u32 * per_cluster;
    let left = (u64::from(total) * sector).checked_sub(data).ok_or(EINVAL)?;
    let clusters = left / u64::from(cluster_size);
    let (width, max) = match clusters {
        _ if wide => (Width::Fat32, FAT32_MAX),
        few if few <= FAT12_MAX.into() => (Width::Fat12, FAT12_MAX),
        _ => (Width::Fat16, FAT16_MAX),
    };
    let described = match width {
        Width::Fat12 => len * 2 / 3,
        Width::Fat16 => len / 2,
        Width::Fat32 => len / 4,
    };
    // A cluster that the table does not reach does not exist.
    let clusters = clusters.min(described.saturating_sub(FIRST.into())).min(max.into());
    if clusters == 0 {
        return Err(EINVAL);
    }
    // FAT32: bit 7 of the flags means one table in use, its number below.
    let flags = le16(raw, 40);
    let active = (wide && flags & 0x80 != 0).then_some(u32::from(flags & 15));
    let root = if wide { Place::Chain(le32(raw, 44)) } else { Place::Fixed { pos: root_pos, len: root_len } };
    if active.is_some_and(|copy| copy >= copies) {
        return Err(EINVAL);
    }
    Ok(Boot {
        layout: Layout { width, start, len, copies, active, end: FIRST + clusters as u32 },
        root,
        cluster_size,
        data,
        fsinfo: wide.then(|| u64::from(le16(raw, 48)) * sector),
    })
}

fn number(value: &[u8], radix: u32) -> Result<u32> {
    let text = core::str::from_utf8(value).map_err(|_| EINVAL)?;
    u32::from_str_radix(text, radix).map_err(|_| EINVAL)
}

fn parse_options(text: &[u8]) -> Result<Options> {
    let (uid, gid) = task::fs_ids();
    let umask = task::umask();
    let mut options = Options { uid, gid, fmask: umask, dmask: umask, quiet: false };

    for option in text.split(|&c| c == b',').filter(|option| !option.is_empty()) {
        let (key, value) = match option.iter().position(|&c| c == b'=') {
            Some(at) => (&option[..at], &option[at + 1..]),
            None => (option, &[][..]),
        };
        match key {
            b"uid" => options.uid = number(value, 10)?,
            b"gid" => options.gid = number(value, 10)?,
            b"umask" => {
                options.fmask = number(value, 8)? & 0o777;
                options.dmask = options.fmask;
            }
            b"fmask" => options.fmask = number(value, 8)? & 0o777,
            b"dmask" => options.dmask = number(value, 8)? & 0o777,
            b"quiet" => options.quiet = true,
            // What this driver does whatever they say.
            b"utf8" | b"flush" => {}
            b"iocharset" if value == b"utf8" => {}
            b"codepage" if value == b"437" => {}
            b"shortname" if value == b"mixed" => {}
            b"errors" if value == b"continue" => {}
            _ => return Err(EINVAL),
        }
    }
    Ok(options)
}

impl Volume {
    /// Where `cluster`, one of the table's, begins on the medium.
    pub fn cluster_pos(&self, cluster: u32) -> u64 {
        self.data + u64::from(cluster - FIRST) * u64::from(self.cluster_size)
    }

    /// FSInfo is a hint for the next mount: it is written once, at the end.
    fn write_fsinfo(&self) -> Result {
        let (Some(pos), Some((free, next))) = (self.fsinfo, self.table.changes()) else {
            return Ok(());
        };
        let mut raw = [0; BOOT];
        self.medium.read(pos, &mut raw)?;
        if le32(&raw, 0) != 0x4161_5252 || le32(&raw, 484) != 0x6141_7272 {
            return Ok(());
        }
        raw[488..492].copy_from_slice(&free.unwrap_or(u32::MAX).to_le_bytes());
        raw[492..496].copy_from_slice(&next.to_le_bytes());
        self.medium.write(pos, &raw)
    }
}

impl FileSystem for Volume {
    type Node = Node;
    const NAME: &'static CStr = c"vfat";

    fn hash(name: &[u8]) -> u32 {
        name::hash(name)
    }

    fn same(a: &[u8], b: &[u8]) -> bool {
        name::same(a, b)
    }

    fn mount(medium: Medium, inodes: Inodes, options: &[u8]) -> Result<Self> {
        let options = parse_options(options)?;
        let mut raw = [0; BOOT];
        medium.read(0, &mut raw)?;
        let boot = parse_boot(&raw)?;
        let table = Table::new(boot.layout);
        if matches!(boot.root, Place::Chain(first) if !table.is_data(first)) {
            return Err(EINVAL);
        }
        Ok(Self {
            medium,
            inodes,
            options,
            table,
            live: Mutex::new(Live::new()?),
            root: boot.root,
            cluster_size: boot.cluster_size,
            data: boot.data,
            fsinfo: boot.fsinfo,
        })
    }

    fn unmount(&self) {
        // Nobody is left to tell; the block layer reports the error.
        let _ = self.write_fsinfo();
        let _ = self.medium.sync();
    }

    fn root(&self) -> u64 {
        ROOT.into()
    }

    fn statfs(&self) -> Result<Statfs> {
        Ok(Statfs {
            magic: MAGIC,
            block_size: self.cluster_size,
            blocks: self.table.clusters().into(),
            free: self.table.count_free(&self.medium)?.into(),
            name_max: crate::fs::NAME_MAX,
        })
    }

    fn open(&self, number: u64, parent: Option<(&Node, &[u8])>) -> Result<Arc<Node>> {
        self.open_node(number, parent)
    }

    fn close(&self, node: &Node) {
        self.close_node(node);
    }

    fn evict(&self, node: &Node) {
        self.free_data(node);
    }

    fn lookup(&self, dir: &Node, name: &[u8]) -> Result<Stat> {
        self.lookup_name(dir, name)
    }

    fn stat(&self, node: &Node) -> Result<Stat> {
        self.stat_node(node)
    }

    fn setattr(&self, node: &Node, new: &Attributes) -> Result {
        self.set_attributes(node, new)
    }

    fn readdir(&self, dir: &Node, out: &mut Entries<'_>) -> Result {
        self.list(dir, out)
    }

    fn create(&self, dir: &Node, name: &[u8], _mode: u32) -> Result {
        self.make_file(dir, name)
    }

    fn mkdir(&self, dir: &Node, name: &[u8], _mode: u32) -> Result {
        self.make_dir(dir, name)
    }

    fn unlink(&self, dir: &Node, name: &[u8]) -> Result {
        self.remove(dir, name, crate::fs::Kind::File)
    }

    fn rmdir(&self, dir: &Node, name: &[u8]) -> Result {
        self.remove(dir, name, crate::fs::Kind::Directory)
    }

    fn rename(&self, from: (&Node, &[u8]), to: (&Node, &[u8])) -> Result {
        self.rename_entry(from, to)
    }

    fn read(&self, node: &Node, buf: &mut [u8], pos: u64) -> Result<usize> {
        self.read_file(node, buf, pos)
    }

    fn reserve(&self, node: &Node, count: usize, pos: u64) -> Result<usize> {
        self.reserve_file(node, count, pos)
    }

    fn write_page(&self, node: &Node, buf: &[u8], pos: u64) -> Result {
        self.write_file(node, buf, pos)
    }

    fn truncate(&self, node: &Node, len: u64) -> Result {
        self.truncate_file(node, len)
    }
}
