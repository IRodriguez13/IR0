// SPDX-License-Identifier: GPL-3.0-only
//! Block facade. Each call trusts the C return documented in `<ir0/blockdev.h>`
//! and `<ir0/buffer.h>`.

use crate::bindings;
use crate::errno::{from_c, Result, ENODEV};

pub const SECTOR_SIZE: usize = 512;

/// A disk that is there.
pub struct Disk {
    dev: bindings::dev_t,
}

impl Disk {
    /// The disk in slot `disk_id`.
    pub fn open(disk_id: u8) -> Result<Self> {
        // SAFETY: C returns a static name, or NULL for an empty slot.
        let name = unsafe { bindings::ir0_block_disk_name(disk_id) };

        if name.is_null() {
            return Err(ENODEV);
        }
        // SAFETY: name is the string C just returned; both take any device.
        let (dev, present) = unsafe {
            let dev = bindings::ir0_block_lookup_by_name(name);
            (dev, bindings::ir0_block_is_present(dev))
        };
        present.then_some(Self { dev }).ok_or(ENODEV)
    }

    /// Sector `lba`, through the disk cache.
    pub fn read_sector(&self, lba: u64) -> Result<[u8; SECTOR_SIZE]> {
        let mut sector = [0; SECTOR_SIZE];

        // SAFETY: C writes one sector, the size of the array.
        from_c(unsafe { bindings::bdev_read(self.dev, lba, 1, sector.as_mut_ptr().cast()) })?;
        Ok(sector)
    }
}
