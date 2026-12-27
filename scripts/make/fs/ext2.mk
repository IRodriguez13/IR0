# SPDX-License-Identifier: GPL-3.0-only
# ext2 on a block device: the ext2 product root and ext2 mounts.
fs-obj-$(CONFIG_ENABLE_FS_EXT2) += fs/ext2/super.o fs/ext2/balloc.o fs/ext2/inode.o fs/ext2/dir.o \
	fs/ext2/namei.o fs/ext2/ops.o
fs-type-$(CONFIG_ENABLE_FS_EXT2) += ext2_fs_type
