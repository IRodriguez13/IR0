/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vfs_file.h
 * Description: Open-file description (Linux struct file / fd_install).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/errseq.h>
#include <ir0/types.h>
#include <ir0/user_namespace.h>
#include <stddef.h>

/* Linux PATH_MAX: a user path name with its NUL (uapi/linux/limits.h). */
#define IR0_PATH_MAX 4096
/*
 * A name inside the VFS: a user name joined to the name of the cwd or the
 * root (fs_struct references). The walk takes whole names, so a relative
 * name whose cwd and itself exceed this is ENAMETOOLONG (Linux walks from
 * the cwd reference and has no such limit).
 */
#define IR0_VFS_PATH_MAX (IR0_PATH_MAX + 256)

struct dentry;
struct file;
struct inode;
struct vfs_dirent;

/*
 * What a struct file of a file system names: path, cursor and flags. It has
 * one owner, which vfs_close() ends: the struct file, or the kernel code
 * that opened it. A regular file and a directory pin their inode (@inode, one
 * reference); what is done to them goes through it, so it keeps working after
 * the file lost the name in @path.
 */
struct vfs_file
{
	off_t pos;
	int flags;
	struct inode *inode;
	/* Its place in the tree, referenced; with @f_mnt a path. NULL: O_TMPFILE. */
	struct dentry *f_dentry;
	struct ns_cred f_cred; /* who opened it (Linux file->f_cred) */
	struct vfs_mount *f_mnt; /* it was opened through, referenced */
	int mnt_writer;		 /* and holds writable: mnt_want_write() */
	/*
	 * The failed writes it was told of, each once (Linux f_wb_err and
	 * f_sb_err): of the pages of its file, of the disk, and by syncfs(2).
	 */
	errseq_t f_wb_err;
	errseq_t f_bdev_err;
	errseq_t f_sb_err;
	int write_access; /* 1: it writes @inode, -1: it runs it, 0: neither */
	/* mountinfo: the namespace event this open last reported (Linux seq_file.poll_event). */
	unsigned long poll_event;
	/*
	 * getdents snapshot of a directory, reused while its i_version, mtime
	 * and ctime stay the ones taken with the listing. NULL when there is
	 * none.
	 */
	struct vfs_dirent *dirents;
	int dirent_count;
	int64_t dirent_version;
	time_t dirent_mtime;
	time_t dirent_ctime;
	/* The name it was opened by, sized to it (at most IR0_VFS_PATH_MAX). */
	char path[];
};

struct vfs_file *vfs_file_alloc(const char *path, int flags);
/* fsync(2) and syncfs(2): 0 when all is on the disk, or -errno. */
int vfs_fsync(struct vfs_file *f);
int vfs_syncfs(struct vfs_file *f);
/*
 * The struct file of an open(2), or ERR_PTR() (file_alloc()). It comes before
 * the open, which may make a name: private_data is for the vfs_file.
 */
struct file *alloc_empty_file(int flags);
