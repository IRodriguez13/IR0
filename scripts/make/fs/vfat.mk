# SPDX-License-Identifier: GPL-3.0-only
# FAT12, FAT16 and FAT32 with long names. fs/fat is Rust, in the kernel crate:
# here is only its type.
fs-type-$(CONFIG_ENABLE_FS_VFAT) += vfat_fs_type
