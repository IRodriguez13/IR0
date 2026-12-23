/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: virtio_9p.h
 * Description: Facade for QEMU virtio-9p host directory share (9P2000.L).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define HOSTSHARE_MOUNT_TAG "ir0share"
#define HOSTSHARE_MOUNT_PATH "/mnt/host"
#define HOSTSHARE_PAYLOAD_NAME "ir0_payload"

#define VIRTIO_9P_NAME_MAX 255

typedef struct virtio_9p_dirent
{
	char name[VIRTIO_9P_NAME_MAX + 1];
	uint8_t type; /* DT_DIR=4, DT_REG=8 */
} virtio_9p_dirent_t;

/* Subset of Rstatfs that df needs; fsid is skipped. */
struct virtio_9p_statfs
{
	uint32_t type;
	uint32_t bsize;
	uint64_t blocks;
	uint64_t bfree;
	uint64_t bavail;
	uint64_t files;
	uint64_t ffree;
	uint32_t namelen;
};

/*
 * virtio_9p_start - Agree on 9P2000.L with the share and attach its root,
 * once its virtio device is bound. -ENODEV without one.
 */
int virtio_9p_start(void);

/*
 * virtio_9p_exchange - One T-message out, its R-message back, over the
 * virtio-9p device (drivers/virtio/p9.rs). Returns the reply's length,
 * which may exceed @out_len (the copy stops there), or a negative errno.
 */
int virtio_9p_exchange(const uint8_t *in, size_t in_len, uint8_t *out,
		       size_t out_len);

int virtio_9p_statfs(struct virtio_9p_statfs *out);
int virtio_9p_ready(void);
int virtio_9p_stat_file(const char *relpath, uint64_t *size_out, uint32_t *mode_out,
			uint64_t *qid_out);
int virtio_9p_write_file(const char *relpath, const void *buf, size_t len);
int virtio_9p_write_at(const char *relpath, const void *buf, size_t len, uint64_t offset);
int virtio_9p_truncate(const char *relpath, uint64_t length);
int virtio_9p_read_at(const char *relpath, void *buf, size_t count, uint64_t offset,
		      size_t *got_out);
int virtio_9p_mkdir(const char *relpath, uint32_t mode);
int virtio_9p_unlink(const char *relpath, int is_dir);
int virtio_9p_rename(const char *oldpath, const char *newpath);
int virtio_9p_link(const char *oldpath, const char *newpath);
int virtio_9p_symlink(const char *linkpath, const char *target);
int virtio_9p_readlink(const char *relpath, char *buf, size_t buflen);
int virtio_9p_readdir(const char *relpath, virtio_9p_dirent_t *entries, int max);

/*
 * An open file by fid (Linux v9fs fid per inode): it keeps reaching the
 * file after its name goes. virtio_9p_open() walks and opens @relpath
 * (read-write, else read-only); virtio_9p_close() clunks the fid.
 */
int virtio_9p_open(const char *relpath, uint32_t *fid_out);
/*
 * virtio_9p_walk() walks @relpath into a fid that is not opened: a
 * directory to walk from, or a file to getattr. virtio_9p_fid_lookup()
 * gets the attributes of the entry @name of directory fid @dirfid.
 */
int virtio_9p_walk(const char *relpath, uint32_t *fid_out);
int virtio_9p_fid_lookup(uint32_t dirfid, const char *name, uint64_t *size_out,
			 uint32_t *mode_out, uint64_t *qid_out,
			 uint64_t *nlink_out);
int virtio_9p_close(uint32_t fid);
int virtio_9p_fid_getattr(uint32_t fid, uint64_t *size_out, uint32_t *mode_out,
			  uint64_t *qid_out, uint64_t *nlink_out);
int virtio_9p_fid_read(uint32_t fid, void *buf, size_t count, uint64_t offset,
		       size_t *got_out);
int virtio_9p_fid_write(uint32_t fid, const void *buf, size_t len,
			uint64_t offset);
int virtio_9p_fid_truncate(uint32_t fid, uint64_t length);
