# SPDX-License-Identifier: GPL-3.0-only
# tmpfs (also mounted as ramfs): in-memory files, the fallback root, and
# devtmpfs, the tmpfs on /dev, and devpts, its /dev/pts.
fs-obj-$(CONFIG_ENABLE_FS_TMPFS) += fs/tmpfs/tmpfs.o
fs-type-$(CONFIG_ENABLE_FS_TMPFS) += tmpfs_fs_type
fs-type-$(CONFIG_ENABLE_FS_TMPFS) += devtmpfs_fs_type
fs-type-$(CONFIG_ENABLE_FS_TMPFS) += devpts_fs_type
