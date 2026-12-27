# SPDX-License-Identifier: GPL-3.0-only
# tmpfs (also mounted as ramfs): in-memory files, the fallback root, and
# devtmpfs, the tmpfs on /dev, and devpts, its /dev/pts.
fs-obj-$(CONFIG_ENABLE_FS_TMPFS) += \
	fs/tmpfs/super.o \
	fs/tmpfs/dir.o \
	fs/tmpfs/file.o \
	fs/tmpfs/inode.o \
	fs/tmpfs/xattr.o
fs-type-$(CONFIG_ENABLE_FS_TMPFS) += tmpfs_fs_type
fs-type-$(CONFIG_ENABLE_FS_TMPFS) += devtmpfs_fs_type
fs-type-$(CONFIG_ENABLE_FS_TMPFS) += devpts_fs_type
