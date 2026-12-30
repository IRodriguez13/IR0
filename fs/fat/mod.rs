// SPDX-License-Identifier: GPL-3.0-only
//! FAT12, FAT16 and FAT32 with long names (Linux fs/fat, type "vfat").
//!
//! Everything read here comes from a disk that anybody may have written: a
//! position is used after geometry checked it, and a chain ends.
//!
//! Locks: the VFS has the i_data_sem of the file or directory; inside it the
//! state of a node, then the table of clusters or the list of live nodes.

mod dir;
mod file;
mod inode;
mod name;
mod namei;
mod super_block;
mod table;
mod time;

crate::fs::file_system!(vfat_fs_type, super_block::Volume);
