# SPDX-License-Identifier: GPL-3.0-only
# MINIX v1 on the root block device.
fs-obj-$(CONFIG_ENABLE_FS_MINIX) += $(addprefix fs/minix/, \
	super.o balloc.o inode.o dir.o namei.o file.o)
fs-type-$(CONFIG_ENABLE_FS_MINIX) += minix_fs_type
