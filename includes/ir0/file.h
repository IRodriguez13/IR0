/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: file.h
 * Description: Open files (Linux struct file) and the calls that find them.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/cleanup.h>
#include <ir0/fcntl.h>
#include <ir0/mutex.h>
#include <ir0/poll.h>
#include <ir0/rcupdate.h>
#include <ir0/refcount.h>
#include <ir0/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct dentry;
struct devfs_node;
struct epitem;
struct file;
struct files_struct;
struct iov_iter;
struct stat;
struct mmap_region;
struct process;
struct vfs_file;
struct vfs_mount;

/* What file->private_data is, for the few calls that only one class takes. */
enum file_type
{
	FILE_VFS,	/* struct vfs_file: a name in a file system */
	FILE_DEVFS,	/* the state a device keeps per open, may be NULL */
	FILE_PIPE,	/* pipe_t */
	FILE_SOCKET,	/* net/socket_sys.c */
	FILE_EPOLL,
	FILE_SHMEM,
	FILE_EVENTFD,
	FILE_TIMERFD,
	FILE_SIGNALFD,
	FILE_INOTIFY,
	FILE_DMABUF,	/* struct dma_buf */
	FILE_NSFS,	/* struct inode of nsfs */
	FILE_PIDFD,	/* struct process, referenced */
	FILE_MQUEUE,	/* struct mqueue, ipc/mqueue.c */
	FILE_SYNC_FILE,	/* struct ir0_sync_file, fs/sync_file.c */
	FILE_SECCOMP,	/* struct seccomp_filter, kernel/process/seccomp_notify.c */
};

/*
 * What a class of open file does (Linux struct file_operations). The buffers
 * are user pointers. A missing read or write is EINVAL, a missing ioctl
 * ENOTTY, a missing llseek ESPIPE; a class without poll is always ready.
 * release() runs once, with the last reference, and may sleep. flush() runs
 * at every close of a descriptor: @files is the table that lost it.
 *
 * A class whose files have no path in a filesystem says what fstat(2)
 * reports with getattr() and what /proc/<pid>/fd names with dname() (Linux
 * pipefs, sockfs: "pipe:[ino]"). Without them such a file is one of
 * Linux's anonymous inodes: mode 0600 and "anon_inode:<name>".
 */
struct file_operations
{
	enum file_type type;
	const char *name;
	int (*open)(struct file *f); /* of a device node: set private_data */
	/*
	 * A file has read or read_iter, and write or write_iter. With the
	 * second, readv(2) or writev(2) is one operation; with the first, one
	 * for each buffer.
	 */
	int64_t (*read_iter)(struct file *f, struct iov_iter *to);
	int64_t (*write_iter)(struct file *f, struct iov_iter *from);
	int64_t (*read)(struct file *f, void *buf, size_t count);
	int64_t (*write)(struct file *f, const void *buf, size_t count);
	/* At @pos, whatever the file position is; missing, pread is ESPIPE. */
	int64_t (*pread)(struct file *f, void *buf, size_t count, uint64_t pos);
	int64_t (*pwrite)(struct file *f, const void *buf, size_t count,
			  uint64_t pos);
	/*
	 * Set @vma up, a region whose place, length and protection are chosen:
	 * vm_ops and what they use. mmap_lock is held. One that leaves vm_ops
	 * alone maps private anonymous memory. Missing, mmap(2) is ENODEV.
	 */
	int (*mmap)(struct file *f, struct mmap_region *vma);
	/* Its events now; poll_wait() the queues that announce a change. */
	unsigned int (*poll)(struct file *f, poll_table *pt);
	int64_t (*ioctl)(struct file *f, uint32_t request, void *arg);
	int64_t (*llseek)(struct file *f, off_t offset, int whence);
	int (*fsync)(struct file *f); /* missing: EINVAL */
	void (*flush)(struct file *f, struct files_struct *files);
	void (*release)(struct file *f);
	int (*getattr)(struct file *f, struct stat *st);
	/*
	 * Its own lines of /proc/<pid>/fdinfo/<fd>, as snprintf() puts them
	 * in @buf: the length they need.
	 */
	int (*show_fdinfo)(struct file *f, char *buf, size_t count);
	int (*dname)(struct file *f, char *buf, size_t count);
};

/*
 * One open file. Every descriptor that names it (dup, fork, SCM_RIGHTS)
 * holds a reference, and so does every system call at work on it, so a close
 * in another thread never frees it under the caller.
 */
struct file
{
	refcount_t refs;
	int flags;		/* O_ACCMODE and the F_SETFL flags */
	const struct file_operations *op;
	void *private_data;
	uint64_t offset;	/* FILE_VFS keeps it in its vfs_file */
	union
	{
		struct mutex f_pos_lock; /* one read, write, lseek or getdents at a time */
		struct rcu_head rcu;	/* once it is closed */
	};
	int32_t async_owner;	/* F_SETOWN, for O_ASYNC */
	struct devfs_node *dev_node; /* FILE_DEVFS */
	struct epitem *f_ep;	/* its epoll watches (Linux f_ep), fs/epoll_sys.c */
	/*
	 * A device or a FIFO: where open(2) found it, with references (Linux
	 * f_path). A FILE_VFS has it in its vfs_file; file_get_path() has both.
	 */
	struct vfs_mount *f_mnt;
	struct dentry *f_dentry;
	char path[];		/* its name; see file_path() */
};

/*
 * A new open file with one reference, or ERR_PTR(): -ENFILE at the limit of
 * the system, -ENOMEM. @path names the files that are not FILE_VFS, and may
 * be NULL. On failure @private_data stays the caller's.
 */
struct file *file_alloc(const struct file_operations *op, void *private_data,
			int flags, const char *path);
/* A file of file_alloc() that nobody else saw, without its release(). */
void file_free(struct file *f);
/* /proc/sys/fs/file-max, for who has no CAP_SYS_ADMIN, and the open files. */
extern unsigned long sysctl_max_files;
void files_maxfiles_init(void);
int64_t get_nr_files(void);
struct file *get_file(struct file *f);
/*
 * A reference to @f unless its last one is gone (Linux get_file_active()):
 * NULL for a file whose release is pending. The caller keeps @f's memory
 * alive, by rcu_read_lock() or by a lock its release takes.
 */
struct file *get_file_active(struct file *f);
/* Drop a reference; the last one releases the object. May sleep. */
void fput(struct file *f);
DEFINE_FREE(fput, struct file *, if (_T) fput(_T))

/* The file behind @fd of the caller, or of @p, referenced, or NULL. */
struct file *fget(int fd);
struct file *fget_task(struct process *p, int fd);

/*
 * Linux struct fd: a file for the time of one system call. A task that shares
 * its table with nobody is the only one that can close @word's file, and it is
 * here: no reference is taken then, which every user of the file would write.
 * Bit 0 tells that one was.
 */
struct fd
{
	uintptr_t word;
};

/* The file behind @fd of the caller. To keep it longer: get_file(). */
struct fd fdget(int fd);

static inline struct file *fd_file(struct fd f)
{
	return (struct file *)(f.word & ~(uintptr_t)1);
}

static inline void fdput(struct fd f)
{
	if (f.word & 1)
		fput(fd_file(f));
}
DEFINE_FREE(fdput, struct fd, fdput(_T))

/*
 * Linux get_unused_fd_flags(): reserve the lowest descriptor >= @from, with
 * the O_CLOEXEC of @flags. fd_install() makes it name @f, whose reference it
 * takes; put_unused_fd() gives it back.
 */
int get_unused_fd_flags(int from, int flags);
void put_unused_fd(int fd);
void fd_install(int fd, struct file *f);
/* Both in one step. Takes the reference of @f on success only. */
int fd_install_file(struct file *f, int flags);
/*
 * Linux replace_fd(): @fd of the caller names @f from now on, with a
 * reference of its own, and not its old file. @fd, or -errno.
 */
int replace_fd(int fd, struct file *f, int flags);
/*
 * Linux anon_inode_getfd(): a descriptor for a new file of @private_data,
 * which stays the caller's on failure. O_CLOEXEC comes in @flags.
 */
int anon_file_getfd(const struct file_operations *op, void *private_data,
		    int flags);

/* fstat(2) of @f (Linux vfs_getattr() of its path): 0 or -errno. */
int file_getattr(struct file *f, struct stat *st);

/* FD_CLOEXEC of the caller's @fd: 0 or 1 (0 for the set), or -EBADF. */
int fd_get_cloexec(int fd);
int fd_set_cloexec(int fd, int cloexec);

static inline enum file_type file_type(const struct file *f)
{
	return f->op->type;
}

static inline int file_is(const struct file *f, enum file_type type)
{
	return f && f->op->type == type;
}

/* The struct vfs_file of @f, or NULL for the other classes. */
static inline struct vfs_file *file_vfs(const struct file *f)
{
	return file_is(f, FILE_VFS) ? (struct vfs_file *)f->private_data : NULL;
}

static inline int file_nonblock(const struct file *f)
{
	return (f->flags & O_NONBLOCK) != 0;
}

static inline int file_readable(const struct file *f)
{
	return (f->flags & O_ACCMODE) != O_WRONLY;
}

static inline int file_writable(const struct file *f)
{
	return (f->flags & O_ACCMODE) != O_RDONLY;
}

/* The name @f was opened by; empty for an anonymous file. */
const char *file_path(const struct file *f);
/*
 * The name of @f: the one it has now, or had when it was removed, with
 * " (deleted)" after it; without a dentry the one it was opened by.
 */
int file_name_now(const struct file *f, char *buf, size_t size);

/*
 * lseek(2) for a class that keeps its position in @f->offset, over @size
 * bytes (Linux generic_file_llseek_size()); and for one whose position means
 * nothing, which stays where it is.
 */
int64_t file_seek(struct file *f, off_t size, off_t offset, int whence);
int64_t noop_llseek(struct file *f, off_t offset, int whence);

/* read() and write() of a class with pread and pwrite: at f->offset. */
int64_t file_pos_read(struct file *f, void *buf, size_t count);
int64_t file_pos_write(struct file *f, const void *buf, size_t count);

/* The poll(2) events @f has now (Linux vfs_poll()); @pt may be NULL. */
unsigned int file_poll(struct file *f, poll_table *pt);
/*
 * Sleep until @f has one of @events, POLLERR or POLLHUP, or until @expire
 * (monotonic ns, 0 for none). Returns 0 (the caller retries its operation) or
 * -ERESTARTSYS for a signal.
 */
int64_t file_wait_event(struct file *f, unsigned int events, uint64_t expire);

/*
 * Open the kernel path @kpath into a new descriptor of the caller, as
 * open(2) with the Linux @flags would (Linux dentry_open() and
 * fd_install()). The fd, or -errno.
 */
int64_t file_open_fd(const char *kpath, int flags);
