// SPDX-License-Identifier: GPL-3.0-only
//! MBR and GPT partition tables. Disk I/O goes through the block facade.

use crate::block;
use crate::klog;
use crate::raw::Slot;

const MAX_DISKS: usize = 8;
const MAX_PER_DISK: usize = 128;
const MAX_TOTAL: usize = MAX_DISKS * MAX_PER_DISK;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct partition_info_t {
    pub disk_id: u8,
    pub partition_number: u8,
    pub is_gpt: u8,
    pub system_id: u8,
    pub start_lba: u64,
    pub end_lba: u64,
    pub total_sectors: u64,
    pub type_guid: [u8; 16],
    pub unique_guid: [u8; 16],
    pub bootable: u8,
}

const EMPTY: partition_info_t = partition_info_t {
    disk_id: 0,
    partition_number: 0,
    is_gpt: 0,
    system_id: 0,
    start_lba: 0,
    end_lba: 0,
    total_sectors: 0,
    type_guid: [0; 16],
    unique_guid: [0; 16],
    bootable: 0,
};

static PARTITIONS: Slot<[partition_info_t; MAX_TOTAL]> = Slot::new([EMPTY; MAX_TOTAL]);
static PARTITION_COUNT: Slot<u32> = Slot::new(0);
static COUNTS_PER_DISK: Slot<[u32; MAX_DISKS]> = Slot::new([0; MAX_DISKS]);

fn read_sector(disk_id: u8, lba: u64, sector: &mut [u8; 512]) -> bool {
    let name = block::disk_name(disk_id);
    if name.is_null() {
        return false;
    }
    let dev = block::lookup_by_name(name);
    if !block::is_present(dev) {
        return false;
    }
    block::read(dev, lba, 1, sector) == 0
}

fn le16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes([b[off], b[off + 1]])
}

fn le32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

fn le64(b: &[u8], off: usize) -> u64 {
    let mut v = [0u8; 8];
    v.copy_from_slice(&b[off..off + 8]);
    u64::from_le_bytes(v)
}

fn vbr(sector: &[u8; 512]) -> bool {
    if sector[510] != 0x55 || sector[511] != 0xaa {
        return false;
    }
    if sector[0] != 0xeb && sector[0] != 0xe9 {
        return false;
    }
    let bps = le16(sector, 0x0b);
    if bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0 {
        return false;
    }
    &sector[0x36..0x3e] == b"FAT12   "
        || &sector[0x36..0x3e] == b"FAT16   "
        || &sector[0x52..0x5a] == b"FAT32   "
        || &sector[0x03..0x0b] == b"NTFS    "
}

fn mbr_plausible(sector: &[u8; 512], index: usize) -> bool {
    let off = 446 + index * 16;
    let boot = sector[off];
    let system = sector[off + 4];
    let total = le32(sector, off + 12);
    if system == 0 {
        return false;
    }
    if boot != 0x00 && boot != 0x80 {
        return false;
    }
    total != 0
}

fn add(info: partition_info_t) -> bool {
    let count = *PARTITION_COUNT.get();
    if count as usize >= MAX_TOTAL || info.disk_id as usize >= MAX_DISKS {
        return false;
    }
    PARTITION_COUNT_SET(count);
    PARTITIONS.get_mut()[count as usize] = info;
    COUNTS_PER_DISK.get_mut()[info.disk_id as usize] += 1;
    true
}

fn PARTITION_COUNT_SET(count: u32) {
    *PARTITION_COUNT.get_mut() = count + 1;
}

fn read_gpt(disk_id: u8) -> i32 {
    let mut header = [0u8; 512];
    if !read_sector(disk_id, 1, &mut header) {
        return -1;
    }
    if &header[0..8] != b"EFI PART" {
        return -1;
    }
    let entry_lba = le64(&header, 72);
    let num = le32(&header, 80);
    let entry_size = le32(&header, 84);
    if entry_size < 128 || entry_size as usize > 512 || 512 % entry_size != 0 {
        return -1;
    }
    let per = 512 / entry_size;
    let sectors = (num + per - 1) / per;
    let mut i = 0u32;
    while i < sectors {
        let mut buf = [0u8; 512];
        if !read_sector(disk_id, entry_lba + i as u64, &mut buf) {
            return -1;
        }
        let mut this = per;
        if i == sectors - 1 {
            this = num % per;
            if this == 0 {
                this = per;
            }
        }
        let mut j = 0u32;
        while j < this {
            let off = (j * entry_size) as usize;
            let mut zero = true;
            let mut k = 0;
            while k < 16 {
                if buf[off + k] != 0 {
                    zero = false;
                }
                k += 1;
            }
            if !zero {
                let first = le64(&buf, off + 32);
                let last = le64(&buf, off + 40);
                if !(first == 0 && last == 0) && first <= last {
                    let mut info = partition_info_t {
                        disk_id,
                        partition_number: (i * per + j) as u8,
                        is_gpt: 1,
                        system_id: 0,
                        start_lba: first,
                        end_lba: last,
                        total_sectors: last - first + 1,
                        type_guid: [0; 16],
                        unique_guid: [0; 16],
                        bootable: 0,
                    };
                    info.type_guid.copy_from_slice(&buf[off..off + 16]);
                    info.unique_guid.copy_from_slice(&buf[off + 16..off + 32]);
                    add(info);
                }
            }
            j += 1;
        }
        i += 1;
    }
    klog::smoke(c"GPT_PARTITION_OK");
    0
}

#[no_mangle]
pub extern "C" fn read_partition_table(disk_id: u8) -> i32 {
    let mut sector = [0u8; 512];
    if !read_sector(disk_id, 0, &mut sector) {
        return -1;
    }
    if le16(&sector, 510) != 0xaa55 {
        return -1;
    }
    if sector[446 + 4] == 0xee && read_gpt(disk_id) == 0 {
        return 0;
    }
    if vbr(&sector) {
        return 0;
    }
    let mut i = 0usize;
    while i < 4 {
        if mbr_plausible(&sector, i) {
            let off = 446 + i * 16;
            let start = le32(&sector, off + 8) as u64;
            let total = le32(&sector, off + 12) as u64;
            add(partition_info_t {
                disk_id,
                partition_number: i as u8,
                is_gpt: 0,
                system_id: sector[off + 4],
                start_lba: start,
                end_lba: start + total - 1,
                total_sectors: total,
                type_guid: [0; 16],
                unique_guid: [0; 16],
                bootable: (sector[off] == 0x80) as u8,
            });
        }
        i += 1;
    }
    0
}

#[no_mangle]
pub extern "C" fn get_partition_count(disk_id: u8) -> i32 {
    if disk_id as usize >= MAX_DISKS {
        return -1;
    }
    COUNTS_PER_DISK.get()[disk_id as usize] as i32
}

#[no_mangle]
pub extern "C" fn get_partition_info(
    disk_id: u8,
    partition_num: u8,
    info: *mut partition_info_t,
) -> i32 {
    if info.is_null() || disk_id as usize >= MAX_DISKS {
        return -1;
    }
    let Some(out) = crate::raw::obj_mut(info) else {
        return -1;
    };
    let count = *PARTITION_COUNT.get();
    let mut i = 0u32;
    while i < count {
        let p = PARTITIONS.get()[i as usize];
        if p.disk_id == disk_id && p.partition_number == partition_num {
            *out = p;
            return 0;
        }
        i += 1;
    }
    -1
}

#[no_mangle]
pub extern "C" fn partition_nth_on_disk(
    disk_id: u8,
    ordinal: u32,
    info: *mut partition_info_t,
) -> i32 {
    if info.is_null() || disk_id as usize >= MAX_DISKS {
        return -1;
    }
    let Some(out) = crate::raw::obj_mut(info) else {
        return -1;
    };
    let count = *PARTITION_COUNT.get();
    let mut seen = 0u32;
    let mut i = 0u32;
    while i < count {
        let p = PARTITIONS.get()[i as usize];
        if p.disk_id == disk_id {
            if seen == ordinal {
                *out = p;
                return 0;
            }
            seen += 1;
        }
        i += 1;
    }
    -1
}
