# SPDX-License-Identifier: GPL-3.0-only
# FAT16 on a block device or one of its partitions.
fs-obj-$(CONFIG_ENABLE_FS_FAT16) += $(addprefix fs/fat16/, \
	super.o balloc.o inode.o dir.o namei.o file.o)
fs-type-$(CONFIG_ENABLE_FS_FAT16) += fat16_fs_type
