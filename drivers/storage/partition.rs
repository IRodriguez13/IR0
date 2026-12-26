// SPDX-License-Identifier: GPL-3.0-only
//! MBR and GPT partition tables. Everything read from the disk is data that
//! somebody else wrote: it is checked before it is used.

use crate::block::{Disk, SECTOR_SIZE};
use crate::errno::{Result, EINVAL};
use crate::klog;
use crate::partition_info_t;
use crate::sync::Mutex;

const MAX_DISKS: usize = 8;
const MAX_PER_DISK: usize = 128;
const MAX_TOTAL: usize = MAX_DISKS * MAX_PER_DISK;

const MBR_ENTRIES: usize = 446;
const MBR_ENTRY_SIZE: usize = 16;
const MBR_SIGNATURE: usize = 440;
const MBR_ACTIVE: u8 = 0x80;
const MBR_TYPE_GPT: u8 = 0xee;

const GPT_HEADER_LBA: u64 = 1;
const GPT_ENTRY_SIZE_MIN: usize = 128;

type Sector = [u8; SECTOR_SIZE];

/// The partitions of every disk, in the order they were found.
struct Table {
    list: [partition_info_t; MAX_TOTAL],
    count: usize,
}

static TABLE: Mutex<Table> = Mutex::new(Table {
    list: [EMPTY; MAX_TOTAL],
    count: 0,
});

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

impl Table {
    fn of_disk(&self, disk_id: u8) -> impl Iterator<Item = &partition_info_t> {
        self.list[..self.count]
            .iter()
            .filter(move |p| p.disk_id == disk_id)
    }

    fn add(&mut self, info: partition_info_t) {
        if let Some(slot) = self.list.get_mut(self.count) {
            *slot = info;
            self.count += 1;
        }
    }

    fn forget_disk(&mut self, disk_id: u8) {
        let mut kept = 0;

        for i in 0..self.count {
            if self.list[i].disk_id != disk_id {
                self.list[kept] = self.list[i];
                kept += 1;
            }
        }
        self.count = kept;
    }
}

fn bytes<const N: usize>(b: &[u8], off: usize) -> [u8; N] {
    let mut out = [0; N];

    out.copy_from_slice(&b[off..off + N]);
    out
}

fn le32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(bytes(b, off))
}

fn le64(b: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(bytes(b, off))
}

/// A filesystem that starts at sector 0: the disk has no table.
fn is_volume(sector: &Sector) -> bool {
    let bytes_per_sector = u16::from_le_bytes(bytes(sector, 0x0b));

    matches!(sector[0], 0xeb | 0xe9)
        && (512..=4096).contains(&bytes_per_sector)
        && bytes_per_sector.is_power_of_two()
        && (&sector[0x36..0x3e] == b"FAT12   "
            || &sector[0x36..0x3e] == b"FAT16   "
            || &sector[0x52..0x5a] == b"FAT32   "
            || &sector[0x03..0x0b] == b"NTFS    ")
}

fn read_mbr(table: &mut Table, disk_id: u8, sector: &Sector) {
    let entries = sector[MBR_ENTRIES..].chunks_exact(MBR_ENTRY_SIZE);
    let mut unique_guid = [0; 16];

    unique_guid[..4].copy_from_slice(&sector[MBR_SIGNATURE..][..4]);

    for (number, entry) in (0u8..4).zip(entries) {
        let start = le32(entry, 8) as u64;
        let total = le32(entry, 12) as u64;

        if entry[4] == 0 || !matches!(entry[0], 0 | MBR_ACTIVE) || total == 0 {
            continue;
        }
        table.add(partition_info_t {
            disk_id,
            partition_number: number,
            system_id: entry[4],
            start_lba: start,
            end_lba: start + total - 1,
            total_sectors: total,
            unique_guid,
            bootable: (entry[0] == MBR_ACTIVE) as u8,
            ..EMPTY
        });
    }
}

fn read_gpt(table: &mut Table, disk: &Disk, disk_id: u8) -> Result {
    let header = disk.read_sector(GPT_HEADER_LBA)?;
    let first_lba = le64(&header, 72);
    let count = (le32(&header, 80) as usize).min(MAX_PER_DISK);
    let size = le32(&header, 84) as usize;

    if &header[..8] != b"EFI PART"
        || !(GPT_ENTRY_SIZE_MIN..=SECTOR_SIZE).contains(&size)
        || !size.is_power_of_two()
    {
        return Err(EINVAL);
    }
    let per_sector = SECTOR_SIZE / size;
    let mut sector = [0; SECTOR_SIZE];

    for i in 0..count {
        if i % per_sector == 0 {
            let lba = first_lba.checked_add((i / per_sector) as u64);
            sector = disk.read_sector(lba.ok_or(EINVAL)?)?;
        }
        let entry = &sector[i % per_sector * size..][..size];
        let type_guid: [u8; 16] = bytes(entry, 0);
        let start = le64(entry, 32);
        let end = le64(entry, 40);

        // Sector 0 is the MBR: no partition starts there.
        if type_guid == [0; 16] || start == 0 || start > end {
            continue;
        }
        table.add(partition_info_t {
            disk_id,
            partition_number: i as u8,
            is_gpt: 1,
            start_lba: start,
            end_lba: end,
            total_sectors: end - start + 1,
            type_guid,
            unique_guid: bytes(entry, 16),
            ..EMPTY
        });
    }
    klog::smoke(c"GPT_PARTITION_OK");
    Ok(())
}

fn read_table(disk_id: u8) -> Result {
    if disk_id as usize >= MAX_DISKS {
        return Err(EINVAL);
    }
    let disk = Disk::open(disk_id)?;
    let sector = disk.read_sector(0)?;
    let mut table = TABLE.lock();

    table.forget_disk(disk_id);
    if sector[510..] != [0x55, 0xaa] {
        return Err(EINVAL);
    }
    if sector[MBR_ENTRIES + 4] == MBR_TYPE_GPT {
        // The MBR of a GPT disk covers it whole: that is not a partition,
        // even when the GPT does not hold (Linux msdos_partition()).
        if read_gpt(&mut table, &disk, disk_id).is_err() {
            table.forget_disk(disk_id);
        }
    } else if !is_volume(&sector) {
        read_mbr(&mut table, disk_id, &sector);
    }
    Ok(())
}

fn copy_out(found: Option<&partition_info_t>, info: Option<&mut partition_info_t>) -> i32 {
    match (found, info) {
        (Some(p), Some(out)) => {
            *out = *p;
            0
        }
        _ => -1,
    }
}

c_fn! {
    /// Learn the partitions of a disk again: 0, or -1 when it has no table.
    fn read_partition_table(disk_id: u8) -> i32 {
        if read_table(disk_id).is_ok() { 0 } else { -1 }
    }

    fn get_partition_count(disk_id: u8) -> i32 {
        if disk_id as usize >= MAX_DISKS {
            return -1;
        }
        TABLE.lock().of_disk(disk_id).count() as i32
    }

    fn get_partition_info(disk_id: u8, number: u8, info: Option<&mut partition_info_t>) -> i32 {
        let table = TABLE.lock();
        let found = table.of_disk(disk_id).find(|p| p.partition_number == number);

        copy_out(found, info)
    }

    fn partition_nth_on_disk(disk_id: u8, ordinal: u32, info: Option<&mut partition_info_t>) -> i32 {
        let table = TABLE.lock();
        let found = table.of_disk(disk_id).nth(ordinal as usize);

        copy_out(found, info)
    }
}
