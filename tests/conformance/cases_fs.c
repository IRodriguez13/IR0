/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_fs.c
 * Description: Conformance cases for file I/O, fd operations, the stat
 *              family and directories. Expected results follow Linux
 *              (fs/open.c, fs/read_write.c, fs/namei.c, fs/stat.c,
 *              fs/fcntl.c) and the man-pages ERRORS sections.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/file.h>
#include <sys/time.h>

#include <dirent.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <termios.h>

#define MS_RDONLY 1
#define MS_REMOUNT 32

/* The ext2 superblock, its s_state in it, and "unmounted cleanly". */
#define EXT2_SUPER_POS 1024
#define EXT2_STATE_POS 58
#define EXT2_CLEAN 1

static const char hello[] = "hello world";
#define HELLO_LEN 11L
/* ext2 writers at once, and what each one writes in 1 KiB pieces. */
#define EXT2_WRITERS 4
#define EXT2_WRITER_KB 400
/* include/uapi/linux/mount.h: MNT_FORCE, MNT_DETACH, MNT_EXPIRE */
#define UMOUNT_FORCE 1
#define UMOUNT_DETACH 2
#define CONF_MS_BIND 4096UL
#define UMOUNT_EXPIRE 4
#define TMPFILE_UID 1
#define TMPFILE_GID 2
#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif
/* fd_memfd_seals: Linux include/uapi/linux/fcntl.h and memfd.h. */
#define MFD_ALLOW_SEALING_	0x2
#define MFD_NOEXEC_SEAL_	0x8
#define MFD_EXEC_		0x10
#define F_ADD_SEALS_		1033
#define F_GET_SEALS_		1034
#define SEAL_SEAL_		0x1
#define SEAL_SHRINK_		0x2
#define SEAL_GROW_		0x4
#define SEAL_WRITE_		0x8
#define SEAL_FUTURE_WRITE_	0x10
#define SEAL_EXEC_		0x20
/* fd_fallocate: Linux include/uapi/linux/falloc.h. */
#define FALLOC_KEEP_SIZE_	0x1
#define FALLOC_PUNCH_HOLE_	0x2

int fs_open_creat_excl(void)
{
	long fd;

	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_EXCL | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_EXCL | O_RDWR, 0644),
		   EEXIST);
	return CONF_PASS;
}

int fs_open_errors(void)
{
	long fd;

	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "missing", O_RDONLY, 0), ENOENT);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "", O_RDONLY, 0), ENOENT);
	OK(fd, conf_creat("f", 0));
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "f/x", O_RDONLY, 0), ENOTDIR);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "f", O_RDONLY | O_DIRECTORY, 0),
		   ENOTDIR);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, ".", O_WRONLY, 0), EISDIR);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "missing/x", O_CREAT | O_RDWR, 0644),
		   ENOENT);
	EXPECT_ERR(S4(SYS_openat, -1, "rel", O_RDONLY, 0), EBADF);
	return CONF_PASS;
}

int fs_write_read_roundtrip(void)
{
	char buf[32];
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 0);
	return CONF_PASS;
}

int fs_lseek_whence(void)
{
	long fd;
	long r;
	int p[2];

	OK(fd, conf_creat("f", hello));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_END), HELLO_LEN);
	EXPECT(S3(SYS_lseek, fd, -5, SEEK_CUR), HELLO_LEN - 5);
	EXPECT(S3(SYS_lseek, fd, 100, SEEK_SET), 100);
	EXPECT_ERR(S3(SYS_lseek, fd, -1, SEEK_SET), EINVAL);
	EXPECT_ERR(S3(SYS_lseek, fd, 0, 99), EINVAL);
	EXPECT_ERR(S3(SYS_lseek, -1, 0, SEEK_SET), EBADF);
	OK(r, S2(SYS_pipe2, p, 0));
	EXPECT_ERR(S3(SYS_lseek, p[0], 0, SEEK_SET), ESPIPE);
	return CONF_PASS;
}

int fs_pread_pwrite(void)
{
	struct stat st;
	char buf[16];
	long fd;

	OK(fd, conf_creat("f", 0));
	EXPECT(S4(SYS_pwrite64, fd, hello, HELLO_LEN, 100), HELLO_LEN);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_size, 100 + HELLO_LEN);
	rt_fill(buf, 'x', sizeof(buf));
	EXPECT(S4(SYS_pread64, fd, buf, 4, 50), 4);
	CHECK(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0);
	EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, 100), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT_ERR(S4(SYS_pread64, fd, buf, 1, -1), EINVAL);
	return CONF_PASS;
}

int fs_o_append(void)
{
	struct stat st;
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_WRONLY | O_APPEND, 0));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	EXPECT(S3(SYS_write, fd, "!", 1), 1);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), HELLO_LEN + 1);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_size, HELLO_LEN + 1);
	return CONF_PASS;
}

int fs_o_trunc(void)
{
	struct stat st;
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_RDWR | O_TRUNC, 0));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_size, 0);
	return CONF_PASS;
}

int fs_ftruncate(void)
{
	struct stat st;
	char buf[8];
	long fd;
	long ro;

	OK(fd, conf_creat("f", hello));
	EXPECT(S2(SYS_ftruncate, fd, 8192), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_size, 8192);
	EXPECT(S4(SYS_pread64, fd, buf, sizeof(buf), 4096), (long)sizeof(buf));
	CHECK(buf[0] == 0 && buf[7] == 0);
	EXPECT(S2(SYS_ftruncate, fd, 3), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_size, 3);
	EXPECT_ERR(S2(SYS_ftruncate, fd, -1), EINVAL);
	OK(ro, S4(SYS_openat, AT_FDCWD, "f", O_RDONLY, 0));
	EXPECT_ERR(S2(SYS_ftruncate, ro, 0), EINVAL);
	return CONF_PASS;
}

int fs_access_mode_ebadf(void)
{
	char buf[4];
	long wo;
	long ro;

	OK(wo, conf_creat("f", hello));
	EXPECT(S1(SYS_close, wo), 0);
	OK(wo, S4(SYS_openat, AT_FDCWD, "f", O_WRONLY, 0));
	OK(ro, S4(SYS_openat, AT_FDCWD, "f", O_RDONLY, 0));
	EXPECT_ERR(S3(SYS_read, wo, buf, sizeof(buf)), EBADF);
	EXPECT_ERR(S3(SYS_write, ro, "x", 1), EBADF);
	EXPECT_ERR(S3(SYS_read, -1, buf, sizeof(buf)), EBADF);
	EXPECT_ERR(S3(SYS_write, 4000, "x", 1), EBADF);
	return CONF_PASS;
}

int fs_readv_writev(void)
{
	struct iovec iov[2];
	char a[6];
	char b[5];
	long fd;

	OK(fd, conf_creat("f", 0));
	iov[0].iov_base = (void *)hello;
	iov[0].iov_len = 6;
	iov[1].iov_base = (void *)(hello + 6);
	iov[1].iov_len = 5;
	EXPECT(S3(SYS_writev, fd, iov, 2), HELLO_LEN);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	iov[0].iov_base = a;
	iov[1].iov_base = b;
	EXPECT(S3(SYS_readv, fd, iov, 2), HELLO_LEN);
	CHECK(rt_memeq(a, hello, 6) && rt_memeq(b, hello + 6, 5));
	EXPECT_ERR(S3(SYS_writev, fd, iov, -1), EINVAL);
	return CONF_PASS;
}

int fs_bad_buffer_efault(void)
{
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	EXPECT_ERR(S3(SYS_read, fd, 0, 4), EFAULT);
	EXPECT_ERR(S3(SYS_write, fd, 0, 4), EFAULT);
	EXPECT_ERR(S3(SYS_read, fd, RT_KERNEL_ADDR_A, 4), EFAULT);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, 0, O_RDONLY, 0), EFAULT);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, RT_KERNEL_ADDR_B, O_RDONLY, 0),
		   EFAULT);
	return CONF_PASS;
}

int fs_zero_length_io(void)
{
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S3(SYS_write, fd, 0, 0), 0);
	EXPECT(S3(SYS_read, fd, 0, 0), 0);
	return CONF_PASS;
}

int fs_read_directory_eisdir(void)
{
	char buf[8];
	long fd;

	OK(fd, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	EXPECT_ERR(S3(SYS_read, fd, buf, sizeof(buf)), EISDIR);
	return CONF_PASS;
}

int fs_unlink_open_file(void)
{
	struct stat st;
	char buf[16];
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "f", 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "f", &st, 0), ENOENT);
	EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, 0), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_nlink, 0);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "f", 0), ENOENT);
	return CONF_PASS;
}

/*
 * read(2) and write(2) need the descriptor's access mode, decided at open
 * (Linux FMODE_READ/FMODE_WRITE), not the file's name or mode now: an
 * unlinked file still reads and writes.
 */
int fs_rw_after_unlink(void)
{
	char buf[16];
	long fd;

	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_RDWR, 0644));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "f", 0), 0);
	EXPECT(S3(SYS_write, fd, hello, HELLO_LEN), HELLO_LEN);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* SEEK_END asks the open file for its size, whatever its name became. */
int fs_seek_end_without_name(void)
{
	long fd;
	long fd2;

	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_RDWR, 0644));
	EXPECT(S3(SYS_write, fd, hello, HELLO_LEN), HELLO_LEN);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "f", AT_FDCWD, "g"), 0);
	OK(fd2, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_RDWR, 0644));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_END), HELLO_LEN);
	EXPECT(S3(SYS_lseek, fd2, 0, SEEK_END), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "g", 0), 0);
	EXPECT(S3(SYS_lseek, fd, 1, SEEK_END), HELLO_LEN + 1);
	return CONF_PASS;
}

/*
 * flock(2) locks the file, whatever name opened it, for one open file: a
 * duplicate shares the lock, another open(2) conflicts with it. Record locks
 * of fcntl(2) are another kind and never meet it.
 */
int fs_flock_is_per_file(void)
{
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	long fd;
	long fd2;
	long dup;

	OK(fd, conf_creat("a", hello));
	EXPECT(S5(SYS_linkat, AT_FDCWD, "a", AT_FDCWD, "b", 0), 0);
	OK(fd2, S4(SYS_openat, AT_FDCWD, "b", O_RDWR, 0));
	OK(dup, S1(SYS_dup, fd));

	EXPECT(S2(SYS_flock, fd, LOCK_EX), 0);
	EXPECT(S2(SYS_flock, dup, LOCK_EX | LOCK_NB), 0);
	EXPECT_ERR(S2(SYS_flock, fd2, LOCK_SH | LOCK_NB), EAGAIN);
	EXPECT(S3(SYS_fcntl, fd2, F_SETLK, &fl), 0);
	EXPECT(S2(SYS_flock, dup, LOCK_UN), 0);
	EXPECT(S2(SYS_flock, fd2, LOCK_SH | LOCK_NB), 0);
	EXPECT(S2(SYS_flock, fd, LOCK_SH | LOCK_NB), 0);

	/* A conversion gives the old lock up first: a failed one loses it. */
	EXPECT_ERR(S2(SYS_flock, fd, LOCK_EX | LOCK_NB), EAGAIN);
	EXPECT(S2(SYS_flock, fd2, LOCK_EX | LOCK_NB), 0);

	/* The last descriptor of the open file takes its lock along. */
	EXPECT_ERR(S2(SYS_flock, fd, LOCK_EX | LOCK_NB), EAGAIN);
	EXPECT(S1(SYS_close, fd2), 0);
	EXPECT(S2(SYS_flock, fd, LOCK_EX | LOCK_NB), 0);
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd2, S4(SYS_openat, AT_FDCWD, "b", O_RDWR, 0));
	EXPECT_ERR(S2(SYS_flock, fd2, LOCK_EX | LOCK_NB), EAGAIN);
	EXPECT(S1(SYS_close, dup), 0);
	EXPECT(S2(SYS_flock, fd2, LOCK_EX | LOCK_NB), 0);

	EXPECT_ERR(S2(SYS_flock, fd2, LOCK_SH | LOCK_EX), EINVAL);
	EXPECT_ERR(S2(SYS_flock, fd2, LOCK_NB), EINVAL);
	EXPECT_ERR(S2(SYS_flock, -1, LOCK_EX), EBADF);
	return CONF_PASS;
}

static void on_alarm(int sig)
{
	(void)sig;
}

/* Without LOCK_NB the caller sleeps until the lock is free, or a signal. */
int fs_flock_waits(void)
{
	struct itimerval soon = { .it_value = { .tv_usec = 50000 } };
	int status = 0;
	long start;
	long fd;
	long fd2;
	long pid;
	long r;

	OK(fd, conf_creat("a", hello));
	OK(fd2, S4(SYS_openat, AT_FDCWD, "a", O_RDWR, 0));
	EXPECT(S2(SYS_flock, fd, LOCK_EX), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		start = rt_now_ms();
		if (S2(SYS_flock, fd2, LOCK_EX) != 0)
			rt_exit(2);
		rt_exit(rt_now_ms() - start >= 90 ? 0 : 3);
	}
	rt_sleep_ms(120);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(S2(SYS_flock, fd, LOCK_UN), 0);
	EXPECT(conf_child_status(pid, &status, 5000L), pid);
	EXPECT(status, 0);

	/* The child's lock stays: the parent holds the same open file. */
	OK(r, rt_sigaction(SIGALRM, on_alarm, 0, 0));
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &soon, 0), 0);
	EXPECT_ERR(S2(SYS_flock, fd, LOCK_EX), EINTR);
	return CONF_PASS;
}

/* A rename over an open file takes its name, not its data (Linux iput). */
int fs_rename_over_open_file(void)
{
	struct stat st;
	char buf[16];
	long fd;
	long fd2;

	OK(fd, conf_creat("a", hello));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, conf_creat("b", "old"));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "a", AT_FDCWD, "b"), 0);
	EXPECT(S4(SYS_pread64, fd, buf, sizeof(buf), 0), 3);
	CHECK(rt_memeq(buf, "old", 3));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_nlink, 0);
	EXPECT(S4(SYS_pwrite64, fd, "new", 3, 0), 3);
	OK(fd2, S4(SYS_openat, AT_FDCWD, "b", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd2, buf, sizeof(buf)), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	return CONF_PASS;
}

/* Two names of one file share its page cache (Linux address_space). */
int fs_link_shared_mapping(void)
{
	volatile char *pa;
	volatile char *pb;
	long fa;
	long fb;
	long va;

	OK(fa, conf_creat("a", hello));
	EXPECT(S5(SYS_linkat, AT_FDCWD, "a", AT_FDCWD, "b", 0), 0);
	OK(fb, S4(SYS_openat, AT_FDCWD, "b", O_RDWR, 0));
	OK(va, S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fa,
		  0));
	pa = (volatile char *)va;
	OK(va, S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fb,
		  0));
	pb = (volatile char *)va;
	CHECK(pa != pb);
	pa[0] = 'J';
	CHECK(pb[0] == 'J');
	pb[1] = 'E';
	CHECK(pa[1] == 'E');
	EXPECT(S2(SYS_munmap, (long)pa, RT_PAGE), 0);
	EXPECT(S2(SYS_munmap, (long)pb, RT_PAGE), 0);
	return CONF_PASS;
}

/* tmpfs keeps an unlinked open file and shares one cache per inode. */
int fs_tmpfs_inode_lifetime(void)
{
	struct stat st;
	volatile char *pa;
	volatile char *pb;
	char buf[16];
	long fd;
	long fb;
	long va;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	OK(fd, conf_creat("t/f", hello));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/f", 0), 0);
	EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, 0), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_nlink, 0);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, conf_creat("t/a", hello));
	EXPECT(S5(SYS_linkat, AT_FDCWD, "t/a", AT_FDCWD, "t/b", 0), 0);
	OK(fb, S4(SYS_openat, AT_FDCWD, "t/b", O_RDWR, 0));
	OK(va, S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		  0));
	pa = (volatile char *)va;
	OK(va, S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fb,
		  0));
	pb = (volatile char *)va;
	pa[0] = 'J';
	CHECK(pb[0] == 'J');
	EXPECT(S2(SYS_munmap, (long)pa, RT_PAGE), 0);
	EXPECT(S2(SYS_munmap, (long)pb, RT_PAGE), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, fb), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/*
 * mount(2) data for tmpfs (Linux shmem_parse_one()): mode, uid and gid of
 * its root, size and nr_inodes for its limits; options Linux takes and IR0
 * has nothing to do with pass; an unknown one fails the mount. Debian's
 * mountdevsubfs.sh mounts /dev/shm with "mode=1777", which shm_open(3)
 * of every user needs.
 */
int fs_tmpfs_mount_options(void)
{
	struct statfs sfs;
	struct stat top;
	struct stat st;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0,
		  "mode=1777,uid=5,gid=6,size=64k,nr_inodes=4"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t", &st, 0), 0);
	EXPECT(st.st_mode, S_IFDIR | 01777);
	EXPECT(st.st_uid, 5);
	EXPECT(st.st_gid, 6);
	EXPECT(S2(SYS_statfs, "t", &sfs), 0);
	EXPECT(sfs.f_blocks, 16);
	EXPECT(sfs.f_files, 4);
	EXPECT(S2(SYS_umount2, "t", 0), 0);

	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0,
		  "mode=700,size=1m,huge=never,noswap,inode64"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t", &st, 0), 0);
	EXPECT(st.st_mode, S_IFDIR | 0700);
	EXPECT(S2(SYS_statfs, "t", &sfs), 0);
	EXPECT(sfs.f_blocks, 256);
	EXPECT(S2(SYS_umount2, "t", 0), 0);

	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, "bogus=1"), -EINVAL);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, "mode=9"), -EINVAL);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, "size=12q"), -EINVAL);
	/* Nothing stays mounted after a refused one. */
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t", &st, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, ".", &top, 0), 0);
	EXPECT(st.st_dev, top.st_dev);
	return CONF_PASS;
}

/*
 * Linux mount(2) stacks a second tmpfs on an occupied mountpoint.
 * systemd sd-mkdcreds mounts a private ramfs/tmpfs on /dev/shm; EBUSY
 * there made credential setup fail and every service exit 243.
 */
int fs_tmpfs_overmount(void)
{
	struct stat st;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ov", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "ov", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "ov/under", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "none", "ov", "tmpfs", 0, "mode=0700"), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "ov/under", &st, 0), ENOENT);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ov", &st, 0), 0);
	EXPECT(st.st_mode, S_IFDIR | 0700);
	EXPECT(S2(SYS_umount2, "ov", 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ov/under", &st, 0), 0);
	EXPECT(S2(SYS_umount2, "ov", 0), 0);
	return CONF_PASS;
}

/*
 * Linux umount_tree() and do_move_mount() walk the mount tree, not the
 * path prefix. An overmount covers a mount whose children stay attached
 * to the covered mount: umount of the top peels it, and MS_MOVE of the
 * top leaves those children where they were (fs/namespace.c).
 */
int fs_overmount_tree(void)
{
	struct stat st;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ot", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "ot", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ot/in", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "ot/in", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "ot/in/marker", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "none", "ot", "tmpfs", 0, "mode=0700"), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "ot/in/marker", &st, 0), ENOENT);
	EXPECT(S2(SYS_umount2, "ot", UMOUNT_DETACH), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ot/in/marker", &st, 0), 0);
	EXPECT(S2(SYS_umount2, "ot/in", 0), 0);
	EXPECT(S2(SYS_umount2, "ot", 0), 0);

	EXPECT(S5(SYS_mount, "none", "ot", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ot/in", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "ot/in", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "ot/in/marker", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "none", "ot", "tmpfs", 0, "mode=0700"), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "od", 0755), 0);
	EXPECT(S5(SYS_mount, "ot", "od", 0, 8192, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ot/in/marker", &st, 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "od/in/marker", &st, 0), ENOENT);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "od", &st, 0), 0);
	EXPECT(st.st_mode, S_IFDIR | 0700);
	EXPECT(S2(SYS_umount2, "od", 0), 0);
	EXPECT(S2(SYS_umount2, "ot/in", 0), 0);
	EXPECT(S2(SYS_umount2, "ot", 0), 0);
	return CONF_PASS;
}

/*
 * Linux mount(2) MS_MOVE relocates a mount. systemd sd-mkdcreds moves the
 * credentials tmpfs from /dev/shm onto /run/credentials/<unit>; without
 * MS_MOVE that call is treated as a new mount and fails, and the service
 * exits 243/CREDENTIALS.
 */
int fs_move_mount(void)
{
	struct stat st;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "msrc", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "mdst", 0755), 0);
	EXPECT_ERR(S5(SYS_mount, "msrc", "mdst", 0, 8192, 0), EINVAL);
	EXPECT(S5(SYS_mount, "none", "msrc", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "msrc/under", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "msrc", "mdst", 0, 8192, 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "msrc/under", &st, 0), ENOENT);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "mdst/under", &st, 0), 0);
	EXPECT(S2(SYS_umount2, "mdst", 0), 0);
	return CONF_PASS;
}

/*
 * pivot_root(2) (Linux path_pivot_root(), pivot_root(2)): new_root becomes
 * /, the old root moves to put_old. put_old may be new_root itself
 * (pivot_root(".", ".")). systemd-udevd and logind use that form;
 * EINVAL or ENOSYS there is 226/NAMESPACE.
 */
int fs_pivot_root(void)
{
	struct stat st;
	long fd;
	long pid;
	int status = 0;
	long r;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "nr", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "nr", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "nr/old", 0755), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "nr/marker", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		/* A private mount tree: pivoting the guest root would wreck init. */
		if (S1(SYS_unshare, 0x00020000UL) != 0)
			rt_exit(10);
		r = S2(SYS_pivot_root, "nr", "nr/old");
		if (r == -ENOSYS)
			rt_exit(2);
		if (r != 0)
			rt_exit(3);
		if (S1(SYS_chdir, "/") != 0)
			rt_exit(4);
		if (S4(SYS_newfstatat, AT_FDCWD, "/marker", &st, 0) != 0)
			rt_exit(5);
		if (S4(SYS_newfstatat, AT_FDCWD, "/old", &st, 0) != 0)
			rt_exit(6);
		rt_exit(0);
	}
	CHECK(pid > 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT((status >> 8) & 0xff, 0);
	/*
	 * systemd mount_switch_root(): chdir(new_root), pivot_root(".", "."),
	 * umount2(".", MNT_DETACH). The old root is stacked on / and peeled.
	 */
	pid = rt_fork();
	if (pid == 0)
	{
		if (S1(SYS_unshare, 0x00020000UL) != 0)
			rt_exit(10);
		if (S1(SYS_chdir, "nr") != 0)
			rt_exit(11);
		r = S2(SYS_pivot_root, ".", ".");
		if (r == -ENOSYS)
			rt_exit(2);
		if (r != 0)
			rt_exit(3);
		if (S2(SYS_umount2, ".", UMOUNT_DETACH) != 0)
			rt_exit(7);
		if (S1(SYS_chdir, "/") != 0)
			rt_exit(4);
		if (S4(SYS_newfstatat, AT_FDCWD, "/marker", &st, 0) != 0)
			rt_exit(5);
		rt_exit(0);
	}
	CHECK(pid > 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT((status >> 8) & 0xff, 0);
	EXPECT(S2(SYS_umount2, "nr", 0), 0);
	return CONF_PASS;
}

/*
 * Linux do_loopback() stacks a bind on an occupied mountpoint.
 * systemd-logind bind-mounts /run/systemd/mount-rootfs onto itself;
 * EBUSY there is 226/NAMESPACE.
 */
int fs_bind_overmount(void)
{
	struct stat st;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ba", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "bb", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "ba", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "ba/under", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "ba", "bb", 0, CONF_MS_BIND, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "bb/under", &st, 0), 0);
	/* Second bind of the same tree onto the occupied point stacks. */
	EXPECT(S5(SYS_mount, "ba", "bb", 0, CONF_MS_BIND, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "bb/under", &st, 0), 0);
	EXPECT(S2(SYS_umount2, "bb", 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "bb/under", &st, 0), 0);
	EXPECT(S2(SYS_umount2, "bb", 0), 0);
	EXPECT(S2(SYS_umount2, "ba", 0), 0);
	return CONF_PASS;
}

/* A filesystem with an open file cannot be unmounted (Linux do_umount). */
int fs_umount_busy(void)
{
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	OK(fd, conf_creat("t/f", hello));
	EXPECT_ERR(S2(SYS_umount2, "t", 0), EBUSY);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/*
 * umount2(2): MNT_DETACH takes a busy mount, and those below it, out of the
 * tree at once, and its open files go on; MNT_EXPIRE unmounts one nobody
 * used since the last try; MNT_FORCE changes nothing for a local type.
 */
int fs_umount_flags(void)
{
	char buf[8];
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT_ERR(S2(SYS_umount2, "t", UMOUNT_DETACH), EINVAL);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	OK(fd, conf_creat("t/f", hello));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/in", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t/in", "tmpfs", 0, 0), 0);
	EXPECT_ERR(S2(SYS_umount2, "t", 0x10), EINVAL);
	EXPECT_ERR(S2(SYS_umount2, "t", UMOUNT_EXPIRE | UMOUNT_DETACH), EINVAL);
	EXPECT_ERR(S2(SYS_umount2, "t", UMOUNT_EXPIRE | UMOUNT_FORCE), EINVAL);
	EXPECT_ERR(S2(SYS_umount2, "t", UMOUNT_FORCE), EBUSY);
	EXPECT_ERR(S2(SYS_umount2, "t", UMOUNT_EXPIRE), EBUSY);
	EXPECT(S2(SYS_umount2, "t", UMOUNT_DETACH), 0);
	EXPECT_ERR(S4(SYS_faccessat, AT_FDCWD, "t/f", F_OK, 0), ENOENT);
	EXPECT_ERR(S4(SYS_faccessat, AT_FDCWD, "t/in", F_OK, 0), ENOENT);
	EXPECT_ERR(S2(SYS_umount2, "t", 0), EINVAL);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	EXPECT(S3(SYS_read, fd, buf, 2), 2);
	CHECK(rt_memeq(buf, hello, 2));
	EXPECT(S3(SYS_write, fd, "x", 1), 1);

	/* The place is free for another, apart from the one still in use. */
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	EXPECT_ERR(S4(SYS_faccessat, AT_FDCWD, "t/f", F_OK, 0), ENOENT);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S2(SYS_umount2, "t", UMOUNT_EXPIRE), EAGAIN);
	EXPECT_ERR(S4(SYS_faccessat, AT_FDCWD, "t/f", F_OK, 0), ENOENT);
	EXPECT_ERR(S2(SYS_umount2, "t", UMOUNT_EXPIRE), EAGAIN);
	EXPECT(S2(SYS_umount2, "t", UMOUNT_EXPIRE), 0);
	EXPECT_ERR(S2(SYS_umount2, "t", 0), EINVAL);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	EXPECT(S2(SYS_umount2, "t", UMOUNT_FORCE), 0);
	return CONF_PASS;
}

/* MemFree in kB, from sysinfo(2). */
static long free_kb(void)
{
	struct sysinfo si;

	return S1(SYS_sysinfo, &si) == 0 ? (long)(si.freeram * si.mem_unit / 1024) : -1;
}

#define DETACH_KB 8192
#define DETACH_SLACK_KB 2048

/* A tmpfs on "t" with DETACH_KB in the file "t/f": its descriptor. */
static long detach_tmpfs(void)
{
	static char page[4096];
	long fd;
	long ret = S5(SYS_mount, "none", "t", "tmpfs", 0, 0);

	if (ret != 0)
		return ret;
	rt_fill(page, 'x', sizeof(page));
	fd = S4(SYS_openat, AT_FDCWD, "t/f", O_RDWR | O_CREAT, 0644);
	for (int i = 0; fd >= 0 && i < DETACH_KB / 4; i++)
		if (S3(SYS_write, fd, page, sizeof(page)) != (long)sizeof(page))
			return -EIO;
	return fd;
}

/*
 * The filesystem of an MNT_DETACH goes with the last use of it, a file or a
 * current directory, and not at some later mount or umount.
 */
int fs_detached_freed(void)
{
	long before;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	/* Once first: what the first mount and write make stays. */
	OK(fd, detach_tmpfs());
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	before = free_kb();

	OK(fd, detach_tmpfs());
	EXPECT(S2(SYS_umount2, "t", UMOUNT_DETACH), 0);
	CHECK(free_kb() < before - DETACH_KB + DETACH_SLACK_KB);
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(free_kb() > before - DETACH_SLACK_KB);

	OK(fd, detach_tmpfs());
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_chdir, "t"), 0);
	EXPECT(S2(SYS_umount2, "../t", UMOUNT_DETACH), 0);
	CHECK(free_kb() < before - DETACH_KB + DETACH_SLACK_KB);
	EXPECT(S1(SYS_chdir, "/"), 0);
	CHECK(free_kb() > before - DETACH_SLACK_KB);
	return CONF_PASS;
}

/*
 * mount --bind of a file on a file: the name shows the other file, also
 * once the filesystem it is on has no other mount.
 */
int fs_bind_file(void)
{
	struct stat src;
	struct stat st;
	char buf[8];
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "u", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/d", 0755), 0);
	OK(fd, conf_creat("t/d/f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, conf_creat("g", ""));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S5(SYS_mount, "t/d/f", "u", 0, CONF_MS_BIND, 0), ENOTDIR);
	EXPECT_ERR(S5(SYS_mount, "t/d", "g", 0, CONF_MS_BIND, 0), ENOTDIR);
	EXPECT(S5(SYS_mount, "t/d/f", "g", 0, CONF_MS_BIND, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/d/f", &src, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "g", &st, 0), 0);
	EXPECT(st.st_ino, src.st_ino);
	EXPECT(st.st_dev, src.st_dev);
	EXPECT(S5(SYS_mount, "t/d", "u", 0, CONF_MS_BIND, 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(S4(SYS_faccessat, AT_FDCWD, "u/f", F_OK, 0), 0);
	EXPECT(S2(SYS_umount2, "u", 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "g", O_RDWR, 0));
	EXPECT(S3(SYS_read, fd, buf, 2), 2);
	CHECK(rt_memeq(buf, hello, 2));
	EXPECT(S3(SYS_write, fd, "x", 1), 1);
	EXPECT_ERR(S2(SYS_umount2, "g", 0), EBUSY);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "g", 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "g", &st, 0), 0);
	EXPECT(st.st_size, 0);
	return CONF_PASS;
}

/*
 * The scratch disks of the runner and their types, by the names they have on
 * IDE, on virtio and on Linux.
 */
static const char *const ext2_scratch[] = { "/dev/hdb", "/dev/vdb", "/dev/sda",
					    0 };
static const char *const fat_scratch[] = { "/dev/hdd", "/dev/hdc", "/dev/vdc",
					   "/dev/sdb", 0 };

/*
 * Mount on "t" the first of @disks that has @type or, for Linux, @linux_type
 * (devtmpfs on /dev when nothing mounted it). 0, or CONF_TCONF without one.
 */
static int conf_mount_scratch_disk(const char *const *disks, const char *type,
				   const char *linux_type, const char **disk)
{
	(void)S3(SYS_mkdirat, AT_FDCWD, "/dev", 0755);
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	(void)S3(SYS_mkdirat, AT_FDCWD, "t", 0755);
	for (; *disks; disks++)
	{
		if (S5(SYS_mount, *disks, "t", type, 0, 0) == 0 ||
		    S5(SYS_mount, *disks, "t", linux_type, 0, 0) == 0)
		{
			*disk = *disks;
			return 0;
		}
	}
	return CONF_TCONF;
}

int conf_mount_scratch(const char *const *disks, const char *type,
			      const char *linux_type)
{
	const char *disk;

	return conf_mount_scratch_disk(disks, type, linux_type, &disk);
}

/* ext2 keeps an unlinked open file and shares one cache per inode. */
int fs_ext2_inode_lifetime(void)
{
	struct stat st;
	volatile char *pa;
	volatile char *pb;
	char buf[16];
	long fd;
	long fb;
	long va;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	OK(fd, conf_creat("t/f", hello));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/f", 0), 0);
	EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, 0), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_nlink, 0);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, conf_creat("t/a", hello));
	EXPECT(S5(SYS_linkat, AT_FDCWD, "t/a", AT_FDCWD, "t/b", 0), 0);
	OK(fb, S4(SYS_openat, AT_FDCWD, "t/b", O_RDWR, 0));
	OK(va, S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		  0));
	pa = (volatile char *)va;
	OK(va, S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fb,
		  0));
	pb = (volatile char *)va;
	pa[0] = 'J';
	CHECK(pb[0] == 'J');
	EXPECT(S2(SYS_munmap, (long)pa, RT_PAGE), 0);
	EXPECT(S2(SYS_munmap, (long)pb, RT_PAGE), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, fb), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/*
 * IR0 simplefs (no Linux counterpart: TCONF there) keeps an unlinked open
 * file like tmpfs does.
 */
int fs_simplefs_unlink_open_file(void)
{
	struct stat st;
	char buf[16];
	long fd;
	long r;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	r = S5(SYS_mount, "conf-simplefs", "t", "simplefs", 0, 0);
	if (r == -ENODEV)
		return CONF_TCONF;
	EXPECT(r, 0);
	OK(fd, conf_creat("t/f", hello));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/f", 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "t/f", &st, 0), ENOENT);
	EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, 0), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_nlink, 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* FAT16 keeps an unlinked open file (its chain) until the last close. */
int fs_fat_unlink_open_file(void)
{
	struct stat st;
	char buf[16];
	long fd;
	int r;

	/* hdc is the CD-ROM on the x86 guest, so the disk may be hdd. */
	r = conf_mount_scratch(fat_scratch, "fat16", "vfat");
	if (r != 0)
		return r;
	OK(fd, conf_creat("t/f", hello));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/f", 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "t/f", &st, 0), ENOENT);
	OK(r, conf_creat("t/g", "other"));
	EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, 0), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_nlink, 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, r), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* 9p keeps reading an unlinked open file through its inode's fid. */
int fs_9p_unlink_open_file(void)
{
	struct stat st;
	char buf[16];
	long fd;
	long r;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	r = S5(SYS_mount, "conf9p", "t", "9p", 0,
	       "trans=virtio,version=9p2000.L");
	if (r == -ENODEV || r == -ENOENT)
		return CONF_TCONF;
	EXPECT(r, 0);
	OK(fd, conf_creat("t/f", hello));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/f", 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "t/f", &st, 0), ENOENT);
	EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, 0), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	/* fstat is the server's: QEMU's local backend answers ENOENT. */
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

int fs_rename(void)
{
	struct stat st;
	char buf[16];
	long fd;

	OK(fd, conf_creat("a", hello));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, conf_creat("b", "old"));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "a", AT_FDCWD, "b"), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "a", &st, 0), ENOENT);
	OK(fd, S4(SYS_openat, AT_FDCWD, "b", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), HELLO_LEN);
	EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, "a", AT_FDCWD, "c"), ENOENT);
	return CONF_PASS;
}

int fs_fsync(void)
{
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(S1(SYS_fdatasync, fd), 0);
	EXPECT_ERR(S1(SYS_fsync, -1), EBADF);
	return CONF_PASS;
}

/* syncfs(2): any descriptor of the file system will do, but one of O_PATH. */
int fs_syncfs(void)
{
	long dir;
	long fd;
	long at;

	OK(fd, conf_creat("f", hello));
	EXPECT(S1(SYS_syncfs, fd), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_syncfs, dir), 0);
	OK(at, S4(SYS_openat, AT_FDCWD, "f", O_PATH, 0));
	EXPECT_ERR(S1(SYS_syncfs, at), EBADF);
	EXPECT_ERR(S1(SYS_syncfs, -1), EBADF);
	return CONF_PASS;
}

int fd_close_ebadf(void)
{
	long fd;

	EXPECT_ERR(S1(SYS_close, -1), EBADF);
	EXPECT_ERR(S1(SYS_close, 4000), EBADF);
	OK(fd, conf_creat("f", 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S1(SYS_close, fd), EBADF);
	return CONF_PASS;
}

int fd_dup_lowest(void)
{
	long a;
	long b;

	OK(a, conf_creat("a", 0));
	OK(b, conf_creat("b", 0));
	EXPECT(S1(SYS_close, a), 0);
	EXPECT(S1(SYS_dup, b), a);
	EXPECT_ERR(S1(SYS_dup, -1), EBADF);
	return CONF_PASS;
}

int fd_dup3(void)
{
	long fd;

	OK(fd, conf_creat("f", 0));
	EXPECT_ERR(S3(SYS_dup3, fd, fd, 0), EINVAL);
	/* Below the soft RLIMIT_NOFILE (IR0 default is 1024). */
	EXPECT(S3(SYS_dup3, fd, 40, O_CLOEXEC), 40);
	EXPECT(S2(SYS_fcntl, 40, F_GETFD), FD_CLOEXEC);
	EXPECT(S3(SYS_dup3, fd, 41, 0), 41);
	EXPECT(S2(SYS_fcntl, 41, F_GETFD), 0);
	EXPECT_ERR(S3(SYS_dup3, fd, 42, 0x7fff0000), EINVAL);
	EXPECT_ERR(S3(SYS_dup3, -1, 43, 0), EBADF);
	return CONF_PASS;
}

int fd_fcntl_dupfd(void)
{
	long fd;
	long d;

	OK(fd, conf_creat("f", 0));
	OK(d, S3(SYS_fcntl, fd, F_DUPFD, 20));
	CHECK(d >= 20);
	EXPECT(S2(SYS_fcntl, d, F_GETFD), 0);
	OK(d, S3(SYS_fcntl, fd, F_DUPFD_CLOEXEC, 30));
	CHECK(d >= 30);
	EXPECT(S2(SYS_fcntl, d, F_GETFD), FD_CLOEXEC);
	EXPECT(S3(SYS_fcntl, d, F_SETFD, 0), 0);
	EXPECT(S2(SYS_fcntl, d, F_GETFD), 0);
	EXPECT_ERR(S2(SYS_fcntl, -1, F_GETFD), EBADF);
	EXPECT_ERR(S2(SYS_fcntl, fd, 0x7fff), EINVAL);
	return CONF_PASS;
}

int fd_fcntl_flags(void)
{
	long fd;
	long fl;

	OK(fd, conf_creat("f", 0));
	OK(fl, S2(SYS_fcntl, fd, F_GETFL));
	EXPECT(fl & O_ACCMODE, O_RDWR);
	EXPECT(S3(SYS_fcntl, fd, F_SETFL, O_WRONLY | O_APPEND | O_NONBLOCK), 0);
	OK(fl, S2(SYS_fcntl, fd, F_GETFL));
	EXPECT(fl & O_ACCMODE, O_RDWR);
	EXPECT(fl & (O_APPEND | O_NONBLOCK), O_APPEND | O_NONBLOCK);
	return CONF_PASS;
}

int fd_dup_shares_offset(void)
{
	long fd;
	long d;

	OK(fd, conf_creat("f", 0));
	OK(d, S1(SYS_dup, fd));
	EXPECT(S3(SYS_write, fd, hello, HELLO_LEN), HELLO_LEN);
	EXPECT(S3(SYS_lseek, d, 0, SEEK_CUR), HELLO_LEN);
	EXPECT(S3(SYS_lseek, d, 2, SEEK_SET), 2);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), 2);
	return CONF_PASS;
}

int stat_fstat_regular(void)
{
	struct stat st;
	struct stat st2;
	long fd;

	(void)S1(SYS_umask, 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_RDWR, 0640));
	EXPECT(S3(SYS_write, fd, hello, HELLO_LEN), HELLO_LEN);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT(st.st_mode & 07777, 0640);
	EXPECT(st.st_size, HELLO_LEN);
	EXPECT(st.st_nlink, 1);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "f", &st2, 0), 0);
	CHECK(st.st_ino == st2.st_ino && st.st_dev == st2.st_dev);
	EXPECT(st2.st_size, HELLO_LEN);
	EXPECT_ERR(S2(SYS_fstat, -1, &st), EBADF);
	EXPECT_ERR(S2(SYS_fstat, fd, 0), EFAULT);
	return CONF_PASS;
}

int stat_umask(void)
{
	struct stat st;
	long fd;

	EXPECT(S1(SYS_umask, 027), 022);
	EXPECT(S1(SYS_umask, 027), 027);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_RDWR, 0666));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_mode & 0777, 0640);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0777), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "d", &st, 0), 0);
	EXPECT(st.st_mode & 0777, 0750);
	return CONF_PASS;
}

int stat_empty_path(void)
{
	struct stat st;
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "", &st, 0), ENOENT);
	EXPECT(S4(SYS_newfstatat, fd, "", &st, AT_EMPTY_PATH), 0);
	EXPECT(st.st_size, HELLO_LEN);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "missing", &st, 0), ENOENT);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "f/x", &st, 0), ENOTDIR);
	return CONF_PASS;
}

int stat_symlink(void)
{
	struct stat st;
	char buf[32];
	long fd;

	OK(fd, conf_creat("target", hello));
	EXPECT(S3(SYS_symlinkat, "target", AT_FDCWD, "link"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "link", &st, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(st.st_size, 6);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "link", &st, 0), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT(st.st_size, HELLO_LEN);
	rt_fill(buf, 'z', sizeof(buf));
	EXPECT(S4(SYS_readlinkat, AT_FDCWD, "link", buf, sizeof(buf)), 6);
	CHECK(rt_memeq(buf, "target", 6) && buf[6] == 'z');
	EXPECT_ERR(S4(SYS_readlinkat, AT_FDCWD, "target", buf, sizeof(buf)),
		   EINVAL);
	EXPECT_ERR(S3(SYS_symlinkat, "x", AT_FDCWD, "link"), EEXIST);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "link", O_RDONLY | O_NOFOLLOW, 0),
		   ELOOP);
	return CONF_PASS;
}

int stat_hardlink(void)
{
	struct stat st;
	long fd;

	OK(fd, conf_creat("a", hello));
	EXPECT(S5(SYS_linkat, AT_FDCWD, "a", AT_FDCWD, "b", 0), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_nlink, 2);
	EXPECT_ERR(S5(SYS_linkat, AT_FDCWD, "a", AT_FDCWD, "b", 0), EEXIST);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "a", 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "b", &st, 0), 0);
	EXPECT(st.st_nlink, 1);
	EXPECT(st.st_size, HELLO_LEN);
	return CONF_PASS;
}

int stat_fifo_and_dir(void)
{
	struct stat st;
	int p[2];
	long r;

	OK(r, S2(SYS_pipe2, p, 0));
	EXPECT(S2(SYS_fstat, p[0], &st), 0);
	CHECK(S_ISFIFO(st.st_mode));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "d", &st, 0), 0);
	CHECK(S_ISDIR(st.st_mode));
	return CONF_PASS;
}

int stat_statx(void)
{
	/* struct statx: stx_mask at 0, stx_mode at 28, stx_size at 40. */
	unsigned char sx[256];
	unsigned long size;
	unsigned short mode;
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S5(SYS_statx, AT_FDCWD, "f", 0, 0x7ffU, sx), 0);
	rt_copy(&size, sx + 40, sizeof(size));
	rt_copy(&mode, sx + 28, sizeof(mode));
	EXPECT((long)size, HELLO_LEN);
	CHECK(S_ISREG(mode));
	EXPECT_ERR(S5(SYS_statx, AT_FDCWD, "missing", 0, 0x7ffU, sx), ENOENT);
	return CONF_PASS;
}

/* What statx(2) says of the mount @path is on: its mnt_id; is it the root? */
static long statx_mount(const char *path, unsigned long *id, int *root)
{
	/* stx_attributes at 8, stx_attributes_mask at 56, stx_mnt_id at 144. */
	unsigned char sx[256];
	unsigned long attr;
	unsigned long known;
	unsigned int mask;
	long r = S5(SYS_statx, AT_FDCWD, path, 0, 0x17ffU, sx);

	if (r < 0)
		return r;
	rt_copy(&mask, sx, sizeof(mask));
	rt_copy(&attr, sx + 8, sizeof(attr));
	rt_copy(&known, sx + 56, sizeof(known));
	rt_copy(id, sx + 144, sizeof(*id));
	*root = (attr & 0x2000UL) != 0;
	return (mask & 0x1000U) && (known & 0x2000UL) ? 0 : 1;
}

/*
 * STATX_MNT_ID and STATX_ATTR_MOUNT_ROOT: libmount and systemd ask them
 * whether a directory is a mount point.
 */
int stat_statx_mount(void)
{
	unsigned long sys;
	unsigned long id;
	int root;

	EXPECT(statx_mount("/sys", &sys, &root), 0);
	CHECK(root);
	EXPECT(statx_mount("/sys/fs", &id, &root), 0);
	CHECK(!root);
	CHECK(id == sys);
	EXPECT(statx_mount("/proc", &id, &root), 0);
	CHECK(root);
	CHECK(id != sys);
	EXPECT(statx_mount(".", &id, &root), 0);
	CHECK(id != sys);
	return CONF_PASS;
}

/*
 * Files of sysfs and proc have inode numbers: a directory whose number is
 * its parent's on the same device is taken for a root.
 */
int stat_pseudo_inode_numbers(void)
{
	static const char *const chain[] = { "/sys", "/sys/fs", "/sys/fs/cgroup",
					     "/proc", "/proc/sys", "/proc/sys/kernel" };
	unsigned long dev = 0;
	unsigned long ino = 0;
	struct stat st;
	unsigned int i;
	long fd;

	for (i = 0; i < sizeof(chain) / sizeof(chain[0]); i++)
	{
		EXPECT(S4(SYS_newfstatat, AT_FDCWD, chain[i], &st, 0), 0);
		CHECK(st.st_ino != 0);
		CHECK(st.st_ino != ino || st.st_dev != dev);
		ino = st.st_ino;
		dev = st.st_dev;
		OK(fd, S4(SYS_openat, AT_FDCWD, chain[i], O_RDONLY, 0));
		EXPECT(S2(SYS_fstat, fd, &st), 0);
		CHECK(st.st_ino == ino);
		CHECK(st.st_dev == dev);
		(void)S1(SYS_close, fd);
	}
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/proc", &st, 0), 0);
	EXPECT((long)st.st_ino, 1);
	return CONF_PASS;
}

int stat_faccessat(void)
{
	long fd;

	OK(fd, conf_creat("f", 0));
	EXPECT(S3(SYS_faccessat, AT_FDCWD, "f", F_OK), 0);
	EXPECT(S3(SYS_faccessat, AT_FDCWD, "f", R_OK | W_OK), 0);
	EXPECT_ERR(S3(SYS_faccessat, AT_FDCWD, "missing", F_OK), ENOENT);
	EXPECT_ERR(S3(SYS_faccessat, AT_FDCWD, "f", 0x40), EINVAL);
	return CONF_PASS;
}

/*
 * faccessat(2) follows a symlink in the last component, as stat(2) does:
 * a link to nothing is ENOENT (a shell's [ -r f ] is false and . f is not
 * tried). faccessat2(2) with AT_SYMLINK_NOFOLLOW checks the link itself.
 */
int stat_faccessat_follows_symlink(void)
{
	long fd;

	OK(fd, conf_creat("f", 0));
	EXPECT(S3(SYS_symlinkat, "missing", AT_FDCWD, "dangling"), 0);
	EXPECT(S3(SYS_symlinkat, "f", AT_FDCWD, "link"), 0);
	EXPECT_ERR(S3(SYS_faccessat, AT_FDCWD, "dangling", F_OK), ENOENT);
	EXPECT_ERR(S3(SYS_faccessat, AT_FDCWD, "dangling", R_OK), ENOENT);
	EXPECT_ERR(S4(SYS_faccessat2, AT_FDCWD, "dangling", R_OK, AT_EACCESS),
		   ENOENT);
	EXPECT(S4(SYS_faccessat2, AT_FDCWD, "dangling", F_OK,
		  AT_SYMLINK_NOFOLLOW), 0);
	EXPECT(S3(SYS_faccessat, AT_FDCWD, "link", R_OK | W_OK), 0);
	return CONF_PASS;
}

int dir_mkdir_rmdir(void)
{
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT_ERR(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), EEXIST);
	EXPECT_ERR(S3(SYS_mkdirat, AT_FDCWD, "missing/d", 0755), ENOENT);
	OK(fd, conf_creat("d/f", 0));
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "d", AT_REMOVEDIR), ENOTEMPTY);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "d", 0), EISDIR);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "d/f", AT_REMOVEDIR), ENOTDIR);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d/f", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d", AT_REMOVEDIR), 0);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "d", AT_REMOVEDIR), ENOENT);
	return CONF_PASS;
}

int dir_getdents64(void)
{
	char buf[1024];
	unsigned int seen = 0;
	unsigned int entries = 0;
	long fd;
	long n;

	OK(fd, conf_creat("a", 0));
	OK(fd, conf_creat("b", 0));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "c", 0755), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	while ((n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		long off = 0;

		while (off < n)
		{
			struct dirent *d = (struct dirent *)(buf + off);

			CHECK(d->d_reclen != 0);
			entries++;
			if (rt_streq(d->d_name, "."))
				seen |= 1;
			else if (rt_streq(d->d_name, ".."))
				seen |= 2;
			else if (rt_streq(d->d_name, "a"))
				seen |= 4;
			else if (rt_streq(d->d_name, "b"))
				seen |= 8;
			else if (rt_streq(d->d_name, "c"))
			{
				seen |= 16;
				EXPECT(d->d_type, DT_DIR);
			}
			off += d->d_reclen;
		}
	}
	EXPECT(n, 0);
	EXPECT(seen, 31);
	EXPECT(entries, 5);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	EXPECT_ERR(S3(SYS_getdents64, fd, buf, 1), EINVAL);
	return CONF_PASS;
}

/* Bit @i when the listing of @fd, from its start, has a name of the letter @i. */
static unsigned int dir_letters(long fd)
{
	char buf[1024];
	unsigned int seen = 0;
	long n;

	if (S3(SYS_lseek, fd, 0, SEEK_SET) != 0)
		return 1U << 31;
	while ((n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		long off;

		for (off = 0; off < n; off += ((struct dirent *)(buf + off))->d_reclen)
		{
			const char *name = ((struct dirent *)(buf + off))->d_name;

			if (name[0] >= 'a' && name[0] <= 'z')
				seen |= 1U << (name[0] - 'a');
		}
	}
	return seen;
}

/*
 * An open directory read again from its start has the names of now, however
 * soon after the last time: each way to change them.
 */
int dir_getdents64_again(void)
{
	long dir;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "again", 0755), 0);
	EXPECT(S1(SYS_chdir, "again"), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(dir_letters(dir), 0);
	OK(fd, conf_creat("a", 0));
	EXPECT(dir_letters(dir), 1);
	EXPECT(S5(SYS_linkat, AT_FDCWD, "a", AT_FDCWD, "b", 0), 0);
	EXPECT(dir_letters(dir), 3);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "c", 0755), 0);
	EXPECT(dir_letters(dir), 7);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "a", AT_FDCWD, "c/a"), 0);
	EXPECT(dir_letters(dir), 6);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "c/a", AT_FDCWD, "d"), 0);
	EXPECT(dir_letters(dir), 14);
	EXPECT(S3(SYS_symlinkat, "d", AT_FDCWD, "e"), 0);
	EXPECT(dir_letters(dir), 30);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "c", AT_REMOVEDIR), 0);
	EXPECT(dir_letters(dir), 26);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "b", 0), 0);
	EXPECT(dir_letters(dir), 24);
	EXPECT(S1(SYS_close, dir), 0);
	return CONF_PASS;
}

/* Open the directory @name, new and with one file, @file. */
static long dir_with(const char *name, const char *file)
{
	long dir;
	long fd;

	if (S3(SYS_mkdirat, AT_FDCWD, name, 0700) != 0)
		return -1;
	dir = S4(SYS_openat, AT_FDCWD, name, O_RDONLY | O_DIRECTORY, 0);
	fd = S4(SYS_openat, dir, file, O_RDWR | O_CREAT, 0600);
	return fd < 0 || S1(SYS_close, fd) != 0 ? -1 : dir;
}

/* As user 1000: open(2) asked for the permission, getdents(2) does not again. */
static int dirs_as_user(long private)
{
	long own;

	if (S2(SYS_setgroups, 0, 0) != 0 || S3(SYS_setresgid, 1000, 1000, 1000) != 0 ||
	    S3(SYS_setresuid, 1000, 1000, 1000) != 0)
		return 1;
	if (S4(SYS_openat, AT_FDCWD, "ld/priv", O_RDONLY | O_DIRECTORY, 0) != -EACCES)
		return 2;
	if (dir_letters(private) != 1)
		return 3;
	/* What takes the name of an open directory is not listed for it. */
	own = dir_with("ld/own", "b");
	if (own < 0 || dir_letters(own) != 2)
		return 4;
	if (S4(SYS_renameat, AT_FDCWD, "ld/own", AT_FDCWD, "ld/moved") != 0 ||
	    S3(SYS_symlinkat, "priv", AT_FDCWD, "ld/own") != 0)
		return 5;
	return dir_letters(own) == 2 ? 0 : 6;
}

int dir_getdents64_dropped(void)
{
	int status = 0;
	long pid;
	long dir;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ld", 0777), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "ld", 0777), 0);
	OK(dir, dir_with("ld/priv", "a"));
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(dirs_as_user(dir));
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/* An open directory is the same one under another name, and with none. */
int dir_getdents64_moved(void)
{
	char buf[256];
	struct stat before;
	struct stat st;
	long dir;
	long fd;

	OK(dir, dir_with("lm", "a"));
	EXPECT(S2(SYS_fstat, dir, &before), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "lm", AT_FDCWD, "ln"), 0);
	EXPECT(dir_letters(dir), 1);
	OK(fd, conf_creat("ln/b", 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(dir_letters(dir), 3);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "ln/a", 0), 0);
	EXPECT(dir_letters(dir), 2);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "ln/b", 0), 0);
	EXPECT(S2(SYS_fchmod, dir, 0711), 0);
	EXPECT(S2(SYS_fstat, dir, &st), 0);
	EXPECT(st.st_ino, before.st_ino);
	EXPECT(st.st_mode & 07777, 0711);

	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "ln", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_lseek, dir, 0, SEEK_SET), 0);
	EXPECT_ERR(S3(SYS_getdents64, dir, buf, sizeof(buf)), ENOENT);
	EXPECT(S2(SYS_fstat, dir, &st), 0);
	EXPECT(st.st_ino, before.st_ino);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ln", 0755), 0);
	EXPECT_ERR(S3(SYS_getdents64, dir, buf, sizeof(buf)), ENOENT);
	EXPECT(S1(SYS_close, dir), 0);
	return CONF_PASS;
}

/* An open directory keeps its mount busy, and is listed once detached. */
int dir_getdents64_umount(void)
{
	long dir;
	long top;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	OK(dir, dir_with("t/d", "a"));
	EXPECT_ERR(S2(SYS_umount2, "t", 0), EBUSY);
	OK(top, S4(SYS_openat, AT_FDCWD, "t", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT_ERR(S2(SYS_umount2, "t", 0), EBUSY);
	OK(dir, S4(SYS_openat, AT_FDCWD, "t/d", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S2(SYS_umount2, "t", UMOUNT_DETACH), 0);
	EXPECT(dir_letters(top), 1U << ('d' - 'a'));
	EXPECT(dir_letters(dir), 1);
	EXPECT(S1(SYS_close, top), 0);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* openat(2) and fchdir(2) of an open directory go to it, not to its old name. */
int dir_openat_moved(void)
{
	char cwd[256];
	char link[32];
	struct stat st;
	long dir;
	long fd;
	long n;

	OK(dir, dir_with("om", "a"));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "om", AT_FDCWD, "on"), 0);
	OK(fd, S4(SYS_openat, dir, "a", O_RDONLY, 0));
	EXPECT(S1(SYS_close, fd), 0);
	/* Another directory takes the name. */
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "om", 0755), 0);
	EXPECT(S4(SYS_newfstatat, dir, "a", &st, 0), 0);
	EXPECT(S3(SYS_mkdirat, dir, "c", 0755), 0);
	EXPECT(S4(SYS_faccessat, AT_FDCWD, "on/c", F_OK, 0), 0);
	EXPECT(S3(SYS_unlinkat, dir, "c", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, dir, "a", 0), 0);
	link[0] = '\0';
	rt_cat(link, sizeof(link), "/proc/self/fd/");
	rt_catn(link, sizeof(link), dir);
	n = S4(SYS_readlinkat, AT_FDCWD, link, cwd, sizeof(cwd));
	CHECK(n > 3 && rt_memeq(cwd + n - 3, "/on", 3));
	EXPECT(S1(SYS_fchdir, dir), 0);
	n = S2(SYS_getcwd, cwd, sizeof(cwd));
	CHECK(n > 4 && rt_memeq(cwd + n - 4, "/on", 4));
	EXPECT(S1(SYS_chdir, ".."), 0);

	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "on", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "on", 0755), 0);
	EXPECT_ERR(S4(SYS_openat, dir, "x", O_RDWR | O_CREAT, 0600), ENOENT);
	EXPECT(S1(SYS_close, dir), 0);
	return CONF_PASS;
}

int dir_getdents64_not_dir(void)
{
	char buf[256];
	long fd;

	OK(fd, conf_creat("f", 0));
	EXPECT_ERR(S3(SYS_getdents64, fd, buf, sizeof(buf)), ENOTDIR);
	EXPECT_ERR(S3(SYS_getdents64, -1, buf, sizeof(buf)), EBADF);
	return CONF_PASS;
}

int dir_chdir_getcwd(void)
{
	char before[256];
	char after[256];
	long n;
	long m;
	long fd;

	OK(n, S2(SYS_getcwd, before, sizeof(before)));
	/* Linux returns the length including the terminating NUL. */
	EXPECT(n, (long)rt_strlen(before) + 1);
	CHECK(before[0] == '/');
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "sub", 0755), 0);
	EXPECT(S1(SYS_chdir, "sub"), 0);
	OK(m, S2(SYS_getcwd, after, sizeof(after)));
	EXPECT(m, n + 4);
	CHECK(rt_memeq(after, before, (size_t)n - 1));
	CHECK(rt_streq(after + n - 1, "/sub"));
	EXPECT_ERR(S2(SYS_getcwd, after, 1), ERANGE);
	EXPECT_ERR(S1(SYS_chdir, "missing"), ENOENT);
	OK(fd, conf_creat("f", 0));
	EXPECT_ERR(S1(SYS_chdir, "f"), ENOTDIR);
	OK(fd, S4(SYS_openat, AT_FDCWD, "..", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_fchdir, fd), 0);
	OK(m, S2(SYS_getcwd, after, sizeof(after)));
	CHECK(rt_streq(after, before));
	return CONF_PASS;
}

/* 14 bytes, the MINIX root disk's longest name. */
#define DEEP_NAME "deep_level_dir"
#define DEEP_LEVELS 48

/*
 * Linux keeps the cwd as a path reference (fs_struct), so it has no length
 * of its own: 48 nested directories of 14-byte names make a 720-byte cwd,
 * then getcwd() and relative names at the bottom, and back up. Every
 * relative name still costs a walk from "/" in IR0's name-keyed VFS, so
 * the depth stays well under the case timeout.
 */
int dir_chdir_deep(void)
{
	static char before[4096];
	static char deep[4096];
	char small[64];
	struct stat st;
	long n;
	long m;
	long fd;
	int i;

	OK(n, S2(SYS_getcwd, before, sizeof(before)));
	for (i = 0; i < DEEP_LEVELS; i++)
	{
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, DEEP_NAME, 0755), 0);
		EXPECT(S1(SYS_chdir, DEEP_NAME), 0);
	}
	OK(m, S2(SYS_getcwd, deep, sizeof(deep)));
	EXPECT(m, n + DEEP_LEVELS * (long)rt_strlen("/" DEEP_NAME));
	CHECK(rt_memeq(deep, before, (size_t)n - 1));
	CHECK(rt_streq(deep + m - 1 - (long)rt_strlen("/" DEEP_NAME),
		       "/" DEEP_NAME));
	EXPECT_ERR(S2(SYS_getcwd, small, sizeof(small)), ERANGE);

	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_RDWR, 0644));
	EXPECT(S3(SYS_write, fd, "deep", 4), 4);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "../" DEEP_NAME "/f", &st, 0), 0);
	EXPECT((long)st.st_size, 4);
	/* The same file by its absolute name. */
	CHECK(m + 2 <= (long)sizeof(deep));
	deep[m - 1] = '/';
	deep[m] = 'f';
	deep[m + 1] = '\0';
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, deep, &st, 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "f", 0), 0);

	for (i = 0; i < DEEP_LEVELS; i++)
	{
		EXPECT(S1(SYS_chdir, ".."), 0);
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, DEEP_NAME, AT_REMOVEDIR), 0);
	}
	OK(m, S2(SYS_getcwd, deep, sizeof(deep)));
	CHECK(rt_streq(deep, before));
	return CONF_PASS;
}

/*
 * An open file keeps its whole name (Linux struct file f_path): at the
 * bottom of DEEP_LEVELS, /proc/self/fd/N reads back the file's absolute
 * name, a link through it works (LTP openat03 test 3, on a tmpfs like its
 * TMPDIR: the link goes by inode), and a directory fd works for fchdir()
 * and openat().
 */
int dir_deep_fd_paths(void)
{
	static char top[4096];
	static char deep[4096];
	static char want[4096];
	static char link[4096];
	char proc[64];
	struct stat st;
	long n;
	long fd;
	long dfd;
	int i;

	if (S4(SYS_newfstatat, AT_FDCWD, "/proc/self", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	}
	OK(n, S2(SYS_getcwd, top, sizeof(top) - 8));
	rt_cat(top, sizeof(top), "/t");
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "tmpfs", top, "tmpfs", 0, 0), 0);
	EXPECT(S1(SYS_chdir, "t"), 0);
	for (i = 0; i < DEEP_LEVELS; i++)
	{
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, DEEP_NAME, 0755), 0);
		EXPECT(S1(SYS_chdir, DEEP_NAME), 0);
	}
	OK(n, S2(SYS_getcwd, deep, sizeof(deep)));
	want[0] = '\0';
	rt_cat(want, sizeof(want), deep);
	rt_cat(want, sizeof(want), "/f");

	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_RDWR, 0644));
	proc[0] = '\0';
	rt_cat(proc, sizeof(proc), "/proc/self/fd/");
	rt_catn(proc, sizeof(proc), fd);
	OK(n, S4(SYS_readlinkat, AT_FDCWD, proc, link, sizeof(link) - 1));
	link[n] = '\0';
	CHECK(rt_streq(link, want));
	EXPECT(S5(SYS_linkat, AT_FDCWD, proc, AT_FDCWD, "g", AT_SYMLINK_FOLLOW), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "g", &st, 0), 0);
	EXPECT((long)st.st_nlink, 2);
	EXPECT(S1(SYS_close, fd), 0);

	OK(dfd, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_chdir, "/"), 0);
	OK(fd, S4(SYS_openat, dfd, "h", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_fchdir, dfd), 0);
	OK(n, S2(SYS_getcwd, link, sizeof(link)));
	CHECK(rt_streq(link, deep));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "h", &st, 0), 0);
	EXPECT(S1(SYS_close, dfd), 0);

	/* A cwd inside a mount keeps it busy (Linux do_umount()). */
	EXPECT_ERR(S2(SYS_umount2, top, 0), EBUSY);
	EXPECT(S1(SYS_chdir, top), 0);
	/* Its root too: the mount counts the reference, not the inode. */
	EXPECT_ERR(S2(SYS_umount2, top, 0), EBUSY);
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S2(SYS_umount2, top, 0), 0);
	return CONF_PASS;
}

int dir_openat_dirfd(void)
{
	struct stat st;
	long dfd;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	OK(dfd, S4(SYS_openat, AT_FDCWD, "d", O_RDONLY | O_DIRECTORY, 0));
	OK(fd, S4(SYS_openat, dfd, "inner", O_CREAT | O_RDWR, 0644));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "d/inner", &st, 0), 0);
	EXPECT(S3(SYS_mkdirat, dfd, "sub", 0755), 0);
	EXPECT(S4(SYS_newfstatat, dfd, "sub", &st, 0), 0);
	CHECK(S_ISDIR(st.st_mode));
	EXPECT_ERR(S4(SYS_openat, fd, "x", O_RDONLY, 0), ENOTDIR);
	return CONF_PASS;
}

/*
 * Every path lookup needs search (x) permission on each directory it
 * walks, and that check comes before anything about the final name: a
 * caller without it learns neither that a name exists (EEXIST) nor that
 * it is missing (ENOENT). Each call below gets EACCES on Linux.
 */
#define NS_CALLS 16

static long ns_call(int i)
{
	struct timespec ts[2] = { { 0, 0 }, { 0, 0 } };
	char buf[256];
	struct stat st;

	switch (i)
	{
	case 0: return S4(SYS_newfstatat, AT_FDCWD, "ns/f", &st, 0);
	case 1: return S4(SYS_newfstatat, AT_FDCWD, "ns/missing", &st, 0);
	case 2: return S4(SYS_faccessat, AT_FDCWD, "ns/f", F_OK, 0);
	case 3: return S1(SYS_chdir, "ns/sub");
	case 4: return S4(SYS_readlinkat, AT_FDCWD, "ns/f", buf, sizeof(buf));
	case 5: return S4(SYS_fchmodat, AT_FDCWD, "ns/f", 0644, 0);
	case 6: return S5(SYS_fchownat, AT_FDCWD, "ns/f", -1, -1, 0);
	case 7: return S2(SYS_truncate, "ns/f", 0);
	case 8: return S4(SYS_utimensat, AT_FDCWD, "ns/f", ts, 0);
	case 9: return S2(SYS_statfs, "ns/f", buf);
	case 10: return S4(SYS_mknodat, AT_FDCWD, "ns/fifo", S_IFIFO | 0644, 0);
	case 11: return S3(SYS_mkdirat, AT_FDCWD, "ns/f", 0755);
	case 12: return S4(SYS_openat, AT_FDCWD, "ns/f",
			   O_CREAT | O_EXCL | O_WRONLY, 0644);
	case 13: return S3(SYS_unlinkat, AT_FDCWD, "ns/missing", 0);
	case 14: return S4(SYS_openat, AT_FDCWD, "ns/sub", O_RDONLY | O_DIRECTORY, 0);
	default: return S5(SYS_linkat, AT_FDCWD, "ns/f", AT_FDCWD, "ns/g", 0);
	}
}

int fs_search_permission_first(void)
{
	long fd, pid;
	int status, i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ns", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ns/sub", 0755), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "ns/f", O_CREAT | O_WRONLY, 0666));
	EXPECT(S1(SYS_close, fd), 0);
	/* Readable, so its names can be listed, but not searchable. */
	EXPECT(S4(SYS_fchmodat, AT_FDCWD, "ns", 0666, 0), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		if (S1(SYS_setgid, 1000) != 0 || S1(SYS_setuid, 1000) != 0)
			rt_exit(100);
		for (i = 0; i < NS_CALLS; i++)
		{
			long r = ns_call(i);

			if (r != -EACCES)
			{
				rt_diag("call=", i);
				rt_diag("ret=", r);
				rt_exit(1 + i);
			}
		}
		rt_exit(0);
	}
	CHECK(pid > 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	(void)S4(SYS_fchmodat, AT_FDCWD, "ns", 0755, 0);
	EXPECT((status >> 8) & 0xff, 0);
	return CONF_PASS;
}

/*
 * "s/s/.../s/f" with @n components "s", each a symlink to ".": the walk
 * follows @n links (Linux MAXSYMLINKS is 40 per lookup, then ELOOP).
 */
static long stat_through_links(int n, struct stat *st)
{
	char path[128];
	int i;

	for (i = 0; i < n; i++)
	{
		path[2 * i] = 's';
		path[2 * i + 1] = '/';
	}
	path[2 * n] = 'f';
	path[2 * n + 1] = '\0';
	return S4(SYS_newfstatat, AT_FDCWD, path, st, 0);
}

int fs_symlink_loop_limit(void)
{
	struct stat st;
	long fd;

	OK(fd, conf_creat("f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, ".", AT_FDCWD, "s"), 0);
	EXPECT(S3(SYS_symlinkat, "b", AT_FDCWD, "a"), 0);
	EXPECT(S3(SYS_symlinkat, "a", AT_FDCWD, "b"), 0);
	EXPECT(stat_through_links(12, &st), 0);
	EXPECT(stat_through_links(40, &st), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT_ERR(stat_through_links(41, &st), ELOOP);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "a", &st, 0), ELOOP);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "a/f", &st, 0), ELOOP);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "a", O_RDONLY, 0), ELOOP);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "a", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "b", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "s", 0), 0);
	return CONF_PASS;
}

static char g_long_path[4300];

/* "./" @n times, then @last. */
static const char *dot_path(int n, const char *last)
{
	int i;

	for (i = 0; i < n; i++)
	{
		g_long_path[2 * i] = '.';
		g_long_path[2 * i + 1] = '/';
	}
	g_long_path[2 * n] = '\0';
	rt_cat(g_long_path, sizeof(g_long_path), last);
	return g_long_path;
}

/*
 * Linux PATH_MAX (4096 with the NUL) bounds a path name, NAME_MAX (255) a
 * component (getname(), link_path_walk()). LTP lstat02/stat03/readlink03
 * walk "." plus 43 "/test_eloop" through test_eloop/test_eloop ->
 * ../test_eloop, 474 bytes: ELOOP, not ENAMETOOLONG.
 */
int fs_path_max(void)
{
	char name[260];
	char buf[64];
	struct stat st;
	long fd;
	int i;

	OK(fd, conf_creat("f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "f", AT_FDCWD, "l"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, dot_path(1000, "f"), &st, 0), 0);
	CHECK(S_ISREG(st.st_mode));
	/* 4095 bytes and the NUL: the longest name. */
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, dot_path(2047, "f"), &st, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, dot_path(2047, "f"), O_RDONLY, 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_readlinkat, AT_FDCWD, dot_path(2047, "l"), buf,
		  sizeof(buf)), 1);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, dot_path(2047, "ff"), &st, 0),
		   ENAMETOOLONG);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, dot_path(2100, "f"), &st, 0),
		   ENAMETOOLONG);
	for (i = 0; i < 256; i++)
		name[i] = 'a';
	name[256] = '\0';
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, name, &st, 0), ENAMETOOLONG);

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "test_eloop", 0777), 0);
	EXPECT(S3(SYS_symlinkat, "../test_eloop", AT_FDCWD,
		  "test_eloop/test_eloop"), 0);
	g_long_path[0] = '.';
	g_long_path[1] = '\0';
	for (i = 0; i < 43; i++)
		rt_cat(g_long_path, sizeof(g_long_path), "/test_eloop");
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, g_long_path, &st, 0), ELOOP);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, g_long_path, &st,
		      AT_SYMLINK_NOFOLLOW), ELOOP);
	EXPECT_ERR(S4(SYS_readlinkat, AT_FDCWD, g_long_path, buf, sizeof(buf)),
		   ELOOP);
	return CONF_PASS;
}

/* /proc/self/fd/@fd of the caller, in @out. */
static const char *self_fd_path(char *out, size_t cap, long fd)
{
	out[0] = '\0';
	rt_cat(out, cap, "/proc/self/fd/");
	rt_catn(out, cap, fd);
	return out;
}

/*
 * open(2) O_TMPFILE (Linux do_tmpfile(), LTP openat03): an unnamed file in
 * the directory's filesystem, umask applied, link count 0, kept by its
 * descriptor after its directory is gone; linkat(2) names it through
 * /proc/self/fd or AT_EMPTY_PATH unless it was opened O_EXCL. MINIX has
 * no tmpfile operation: EOPNOTSUPP, as Linux minix.
 */
int fs_o_tmpfile(void)
{
	char dir[256];
	char name[256];
	char link[64];
	char buf[8];
	struct stat st;
	long fd, fd2, fd3;

	(void)S1(SYS_umask, 022);
	if (S4(SYS_newfstatat, AT_FDCWD, "/proc/self", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	}
	/* A filesystem that has none; the root may have them. */
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "/proc", O_TMPFILE | O_RDWR, 0600),
		   EOPNOTSUPP);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, ".", O_TMPFILE | O_RDONLY, 0600),
		   EINVAL);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, ".",
		      O_TMPFILE | O_CREAT | O_RDWR, 0600), EINVAL);
	CHECK(S2(SYS_getcwd, dir, sizeof(dir) - 8) > 0);
	rt_cat(dir, sizeof(dir), "/t");
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, dir, 0777), 0);
	EXPECT(S5(SYS_mount, "tmpfs", dir, "tmpfs", 0, 0), 0);
	EXPECT(S1(SYS_chdir, dir), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_CREAT | O_WRONLY, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "f", O_TMPFILE | O_RDWR, 0600),
		   ENOTDIR);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0700), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "d", O_TMPFILE | O_RDWR, 0666));
	/* The directory stays empty: it can go while the file lives. */
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_write, fd, "hello", 5), 5);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0644);
	CHECK(st.st_size == 5 && st.st_nlink == 0);
	EXPECT(S4(SYS_pread64, fd, buf, 5, 0), 5);
	CHECK(buf[0] == 'h' && buf[4] == 'o');
	CHECK(S4(SYS_readlinkat, AT_FDCWD, self_fd_path(link, sizeof(link), fd),
		 name, sizeof(name)) > 0);
	EXPECT(S5(SYS_linkat, AT_FDCWD, self_fd_path(link, sizeof(link), fd),
		  AT_FDCWD, "named", AT_SYMLINK_FOLLOW), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "named", &st, 0), 0);
	CHECK(st.st_size == 5 && st.st_nlink == 1);
	EXPECT_ERR(S5(SYS_linkat, AT_FDCWD,
		      self_fd_path(link, sizeof(link), fd), AT_FDCWD, "named",
		      AT_SYMLINK_FOLLOW), EEXIST);

	OK(fd2, S4(SYS_openat, AT_FDCWD, ".", O_TMPFILE | O_WRONLY | O_EXCL,
		   0600));
	EXPECT_ERR(S5(SYS_linkat, AT_FDCWD,
		      self_fd_path(link, sizeof(link), fd2), AT_FDCWD, "excl",
		      AT_SYMLINK_FOLLOW), ENOENT);
	OK(fd3, S4(SYS_openat, AT_FDCWD, ".", O_TMPFILE | O_WRONLY, 07777));
	EXPECT(S5(SYS_linkat, fd3, "", AT_FDCWD, "byfd", AT_EMPTY_PATH), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "byfd", &st, 0), 0);
	CHECK((st.st_mode & 07777) == 07755);

	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, fd2), 0);
	EXPECT(S1(SYS_close, fd3), 0);
	/* The named ones outlive their descriptors. */
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "named", &st, 0), 0);
	CHECK(st.st_size == 5);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "named", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "byfd", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "f", 0), 0);
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S2(SYS_umount2, dir, 0), 0);
	return CONF_PASS;
}

/*
 * The attributes of an O_TMPFILE file in @dir, before and after it is
 * named: fchmod(2), fchown(2) and fchownat(2) AT_EMPTY_PATH act on the
 * open file, which has no name (systemd's fopen_temporary(): fchmod then
 * linkat). A chown of a non-directory drops S_ISUID (chown_common()).
 */
static int tmpfile_attributes(const char *dir)
{
	char named[64];
	struct stat st;
	long fd;

	named[0] = 0;
	rt_cat(named, sizeof(named), dir);
	rt_cat(named, sizeof(named), "/named");
	OK(fd, S4(SYS_openat, AT_FDCWD, dir, O_TMPFILE | O_WRONLY, 0640));
	EXPECT(S2(SYS_fchmod, fd, 0444), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0444);
	EXPECT(S3(SYS_fchown, fd, TMPFILE_UID, TMPFILE_GID), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(st.st_uid == TMPFILE_UID && st.st_gid == TMPFILE_GID);
	EXPECT(S3(SYS_fchown, fd, -1, -1), 0);
	EXPECT(S2(SYS_fchmod, fd, 04755), 0);
	EXPECT(S5(SYS_fchownat, fd, "", 0, -1, AT_EMPTY_PATH), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(st.st_uid == 0 && st.st_gid == TMPFILE_GID);
	CHECK((st.st_mode & 07777) == 0755);
	EXPECT_ERR(S5(SYS_fchownat, fd, "", 0, 0, 0), ENOENT);
	EXPECT(S5(SYS_linkat, fd, "", AT_FDCWD, named, AT_EMPTY_PATH), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, named, &st, 0), 0);
	CHECK((st.st_mode & 07777) == 0755 && st.st_nlink == 1);
	EXPECT(S2(SYS_fchmod, fd, 0600), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, named, &st, 0), 0);
	CHECK((st.st_mode & 07777) == 0600);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, named, 0), 0);
	return CONF_PASS;
}

int fs_o_tmpfile_attributes(void)
{
	int r;

	(void)S3(SYS_mkdirat, AT_FDCWD, "ta", 0755);
	EXPECT(S5(SYS_mount, "tmpfs", "ta", "tmpfs", 0, 0), 0);
	r = tmpfile_attributes("ta");
	EXPECT(S2(SYS_umount2, "ta", 0), 0);
	if (r != CONF_PASS)
		return r;
	if (conf_mount_scratch(ext2_scratch, "ext2", "ext2") != 0)
		return CONF_PASS;
	r = tmpfile_attributes("t");
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return r;
}

/*
 * A symlink is resolved by walking its target: every directory on the
 * way needs search permission, the target's included (may_lookup()).
 */
/*
 * A trailing slash names a directory: path resolution follows a symlink
 * in the last component even for lstat, and a non-directory is ENOTDIR.
 */
int fs_trailing_slash_follows_links(void)
{
	struct stat st;
	char buf[16];
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	OK(fd, conf_creat("f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "d", AT_FDCWD, "ld"), 0);
	EXPECT(S3(SYS_symlinkat, "f", AT_FDCWD, "lf"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ld", &st, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ld/", &st, AT_SYMLINK_NOFOLLOW),
	       0);
	CHECK(S_ISDIR(st.st_mode));
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "lf/", &st,
		      AT_SYMLINK_NOFOLLOW), ENOTDIR);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "f/", &st, 0), ENOTDIR);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "f/", O_RDONLY, 0), ENOTDIR);
	EXPECT_ERR(S4(SYS_readlinkat, AT_FDCWD, "ld/", buf, sizeof(buf)),
		   EINVAL);
	/* Calls that create or remove the last name take "name/" too. */
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "f/", 0), ENOTDIR);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "e/", 0755), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "e", &st, 0), 0);
	CHECK(S_ISDIR(st.st_mode));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "e/", AT_FDCWD, "g/"), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "g/", AT_REMOVEDIR), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "g", &st, 0), ENOENT);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "ld", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "lf", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "f", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

int fs_symlink_search_permission(void)
{
	struct stat st;
	long fd, pid;
	int status;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	OK(fd, conf_creat("d/f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "d", AT_FDCWD, "l"), 0);
	EXPECT(S4(SYS_fchmodat, AT_FDCWD, "d", 0644, 0), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		if (S1(SYS_setgid, 1000) != 0 || S1(SYS_setuid, 1000) != 0)
			rt_exit(100);
		/* The link itself is reachable. */
		if (S4(SYS_newfstatat, AT_FDCWD, "l", &st,
		       AT_SYMLINK_NOFOLLOW) != 0)
			rt_exit(1);
		if (S4(SYS_newfstatat, AT_FDCWD, "l/f", &st, 0) != -EACCES)
			rt_exit(2);
		if (S4(SYS_openat, AT_FDCWD, "l/f", O_RDONLY, 0) != -EACCES)
			rt_exit(3);
		rt_exit(0);
	}
	CHECK(pid > 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	(void)S4(SYS_fchmodat, AT_FDCWD, "d", 0755, 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "l", 0);
	EXPECT((status >> 8) & 0xff, 0);
	return CONF_PASS;
}

/* ".." in the root of a mount is the parent of its mount point. */
int fs_dotdot_mount_point(void)
{
	struct stat here, dir, up, mnt;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "m", 0755), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, ".", &here, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "m", &dir, 0), 0);
	EXPECT(S5(SYS_mount, "none", "m", "tmpfs", 0, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "m", &mnt, 0), 0);
	CHECK(mnt.st_dev != dir.st_dev || mnt.st_ino != dir.st_ino);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "m/..", &up, 0), 0);
	CHECK(up.st_dev == here.st_dev && up.st_ino == here.st_ino);
	/* Through a symlink in the mounted root, resolved at its directory. */
	EXPECT(S3(SYS_symlinkat, "..", AT_FDCWD, "m/up"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "m/up/m", &up, 0), 0);
	CHECK(up.st_dev == mnt.st_dev && up.st_ino == mnt.st_ino);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "m/up", 0), 0);
	EXPECT(S2(SYS_umount2, "m", 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "m", &up, 0), 0);
	CHECK(up.st_dev == dir.st_dev && up.st_ino == dir.st_ino);
	return CONF_PASS;
}

/* A name looked up before a rename reflects the rename afterwards. */
int fs_rename_cached_names(void)
{
	struct stat st, sb;
	long fd;

	OK(fd, conf_creat("a", hello));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, conf_creat("c", "x"));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "a", &st, 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "b", &sb, 0), ENOENT);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "a", AT_FDCWD, "b"), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "a", &sb, 0), ENOENT);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "b", &sb, 0), 0);
	EXPECT(sb.st_size, HELLO_LEN);
	/* Over an existing, already looked-up name. */
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "c", &sb, 0), 0);
	EXPECT(sb.st_size, 1);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "b", AT_FDCWD, "c"), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "b", &sb, 0), ENOENT);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "c", &sb, 0), 0);
	EXPECT(sb.st_size, HELLO_LEN);
	return CONF_PASS;
}

/* A name found missing exists once it is created, and not after removal. */
int fs_negative_name_created(void)
{
	struct stat st;
	long fd;

	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "n", &st, 0), ENOENT);
	OK(fd, conf_creat("n", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "n", &st, 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "d/x", &st, 0), ENOENT);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "d/x", &st, 0), ENOENT);
	OK(fd, conf_creat("d/x", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "d/x", &st, 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "h", &st, 0), ENOENT);
	EXPECT(S5(SYS_linkat, AT_FDCWD, "n", AT_FDCWD, "h", 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "h", &st, 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "y", &st,
		      AT_SYMLINK_NOFOLLOW), ENOENT);
	EXPECT(S3(SYS_symlinkat, "n", AT_FDCWD, "y"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "y", &st, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "y", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d/x", 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "d/x", &st, 0), ENOENT);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d", AT_REMOVEDIR), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "d", &st, 0), ENOENT);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "d/x", &st, 0), ENOENT);
	return CONF_PASS;
}

/*
 * A writer child and the caller meet at the FIFO: @wpath opened for
 * writing, @rpath for reading, both names of one FIFO inode.
 */
static int fifo_roundtrip(const char *wpath, const char *rpath)
{
	char buf[8];
	int status = 0;
	long pid;
	long fd;

	pid = rt_fork();
	if (pid == 0)
	{
		long w = S4(SYS_openat, AT_FDCWD, wpath, O_WRONLY, 0);

		if (w < 0 || S3(SYS_write, w, "fifo", 4) != 4)
			rt_exit(1);
		rt_exit(0);
	}
	CHECK(pid > 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, rpath, O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 4);
	CHECK(rt_memeq(buf, "fifo", 4));
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT((status >> 8) & 0xff, 0);
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * The writer waits in open(2), is woken by the reader's and runs first: it
 * may write and be gone before the reader goes on, whose open(2) returns all
 * the same (Linux wait_for_partner()).
 */
int fs_fifo_writer_gone(void)
{
	unsigned long cpu = 1;
	int prio = 10;
	int status = 0;
	int go[2];
	char buf[8];
	long pid;
	long fd;
	int i;

	EXPECT(S4(SYS_mknodat, AT_FDCWD, "p", S_IFIFO | 0644, 0), 0);
	EXPECT(S2(SYS_pipe2, go, 0), 0);
	EXPECT(S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		/* SCHED_FIFO */
		if (S3(SYS_sched_setscheduler, 0, 1, &prio) != 0)
			rt_exit(1);
		for (i = 0; i < 50; i++)
		{
			long w;

			if (S3(SYS_read, go[0], buf, 1) != 1)
				rt_exit(3);
			w = S4(SYS_openat, AT_FDCWD, "p", O_WRONLY, 0);
			if (w < 0 || S3(SYS_write, w, "fifo", 4) != 4 ||
			    S1(SYS_close, w) != 0)
				rt_exit(2);
		}
		rt_exit(0);
	}
	CHECK(pid > 0);
	for (i = 0; i < 50; i++)
	{
		/* It runs at once, up to its open(2). */
		EXPECT(S3(SYS_write, go[1], "g", 1), 1);
		OK(fd, S4(SYS_openat, AT_FDCWD, "p", O_RDONLY, 0));
		EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 4);
		EXPECT(S1(SYS_close, fd), 0);
	}
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	EXPECT(status, 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p", 0), 0);
	(void)S1(SYS_close, go[0]);
	(void)S1(SYS_close, go[1]);
	return CONF_PASS;
}

/* A FIFO made on ext2 is an inode on disk: it is there after a remount. */
int fs_fifo_ext2(void)
{
	struct stat st;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	EXPECT(S4(SYS_mknodat, AT_FDCWD, "t/p", S_IFIFO | 0644, 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	EXPECT(r, 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/p", &st, 0), 0);
	CHECK(S_ISFIFO(st.st_mode));
	EXPECT(st.st_size, 0);
	r = fifo_roundtrip("t/p", "t/p");
	if (r != CONF_PASS)
		return r;
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/p", 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* The s_state of the ext2 on @disk, as fsck reads it, or an error. */
static long ext2_disk_state(const char *disk)
{
	unsigned short state = 0;
	long fd;
	long r;

	fd = S4(SYS_openat, AT_FDCWD, disk, O_RDONLY, 0);
	if (fd < 0)
		return fd;
	r = S4(SYS_pread64, fd, &state, sizeof(state),
	       EXT2_SUPER_POS + EXT2_STATE_POS);
	(void)S1(SYS_close, fd);
	return r == (long)sizeof(state) ? state : -EIO;
}

/*
 * What a system does before it powers off: mount -o remount,ro. It is EBUSY
 * while a file is open for writing or an unlinked one is still open; after
 * it nothing writes, and the disk says it was left clean.
 */
int fs_remount_ro_ext2(void)
{
	const char *disk;
	long fd;
	int r;

	r = conf_mount_scratch_disk(ext2_scratch, "ext2", "ext2", &disk);
	if (r != 0)
		return r;
	OK(fd, conf_creat("t/ro", hello));
	EXPECT(ext2_disk_state(disk) & EXT2_CLEAN, 0);
	EXPECT_ERR(S5(SYS_mount, "", "t", "", MS_REMOUNT | MS_RDONLY, 0), EBUSY);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, "t/ro", O_RDONLY, 0));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/ro", 0), 0);
	EXPECT_ERR(S5(SYS_mount, "", "t", "", MS_REMOUNT | MS_RDONLY, 0), EBUSY);
	EXPECT(S1(SYS_close, fd), 0);

	EXPECT(S5(SYS_mount, "", "t", "", MS_REMOUNT | MS_RDONLY, 0), 0);
	EXPECT(ext2_disk_state(disk) & EXT2_CLEAN, EXT2_CLEAN);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "t/ro", O_CREAT | O_RDWR, 0644), EROFS);

	EXPECT(S5(SYS_mount, "", "t", "", MS_REMOUNT, 0), 0);
	OK(fd, conf_creat("t/ro", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(ext2_disk_state(disk) & EXT2_CLEAN, 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/ro", 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(ext2_disk_state(disk) & EXT2_CLEAN, EXT2_CLEAN);
	return CONF_PASS;
}

/*
 * Nothing about a file changes through a read-only mount, and one does not
 * turn read-only while a file is open for writing through it; the mount next
 * to it goes on (Linux mnt_want_write()).
 */
int fs_mount_ro_attr(void)
{
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "u", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	OK(fd, conf_creat("t/f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "t", "u", 0, CONF_MS_BIND, 0), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, "u/f", O_RDWR, 0));
	EXPECT_ERR(S5(SYS_mount, "", "u", 0, CONF_MS_BIND | MS_REMOUNT | MS_RDONLY, 0), EBUSY);
	EXPECT(S4(SYS_pwrite64, fd, "x", 1, 0), 1);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "", "u", 0, CONF_MS_BIND | MS_REMOUNT | MS_RDONLY, 0), 0);

	EXPECT_ERR(S3(SYS_fchmodat, AT_FDCWD, "u/f", 0600), EROFS);
	EXPECT_ERR(S5(SYS_fchownat, AT_FDCWD, "u/f", 1, 1, 0), EROFS);
	EXPECT_ERR(S4(SYS_utimensat, AT_FDCWD, "u/f", 0, 0), EROFS);
	EXPECT_ERR(S5(SYS_setxattr, "u/f", "user.a", "b", 1, 0), EROFS);
	EXPECT_ERR(S2(SYS_removexattr, "u/f", "user.a"), EROFS);
	OK(fd, S4(SYS_openat, AT_FDCWD, "u/f", O_RDONLY, 0));
	EXPECT_ERR(S2(SYS_fchmod, fd, 0600), EROFS);
	EXPECT_ERR(S3(SYS_fchown, fd, 1, 1), EROFS);
	EXPECT(S1(SYS_close, fd), 0);

	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "t/f", 0600), 0);
	EXPECT(S5(SYS_mount, "", "u", 0, CONF_MS_BIND | MS_REMOUNT, 0), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "u/f", 0640), 0);
	EXPECT(S2(SYS_umount2, "u", 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* A tmpfs FIFO is one inode under every name: link and rename keep it. */
int fs_fifo_tmpfs(void)
{
	struct stat st;
	int r;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	EXPECT(S4(SYS_mknodat, AT_FDCWD, "t/p", S_IFIFO | 0644, 0), 0);
	EXPECT(S5(SYS_linkat, AT_FDCWD, "t/p", AT_FDCWD, "t/q", 0), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/p", AT_FDCWD, "t/r"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/r", &st, 0), 0);
	CHECK(S_ISFIFO(st.st_mode));
	EXPECT(st.st_nlink, 2);
	r = fifo_roundtrip("t/r", "t/q");
	if (r != CONF_PASS)
		return r;
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* connect(2) finds the socket by its inode, under the name it has now. */
int fs_socket_rename_connect(void)
{
	struct sockaddr_un addr;
	struct stat st;
	unsigned int len;
	long s;
	long c;
	long a;

	rt_fill(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	rt_copy(addr.sun_path, "s", 2);
	len = (unsigned int)(sizeof(addr.sun_family) + 2);
	OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	EXPECT(S2(SYS_listen, s, 1), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "s", &st, 0), 0);
	CHECK(S_ISSOCK(st.st_mode));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "s", AT_FDCWD, "s2"), 0);
	OK(c, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT_ERR(S3(SYS_connect, c, &addr, len), ENOENT);
	rt_copy(addr.sun_path, "s2", 3);
	len = (unsigned int)(sizeof(addr.sun_family) + 3);
	EXPECT(S3(SYS_connect, c, &addr, len), 0);
	OK(a, S3(SYS_accept, s, 0, 0));
	EXPECT(S3(SYS_write, c, "x", 1), 1);
	EXPECT(S3(SYS_read, a, &st, 1), 1);
	/* Opening a socket inode is ENXIO (Linux no_open()). */
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "s2", O_RDONLY, 0), ENXIO);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "s2", 0), 0);
	return CONF_PASS;
}

/* A character device node on ext2 survives a remount and opens the driver. */
int fs_mknod_chr_ext2(void)
{
	struct stat st;
	char buf[4];
	long fd;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	/* (1, 3) is /dev/null. */
	EXPECT(S4(SYS_mknodat, AT_FDCWD, "t/null", S_IFCHR | 0666, 0x103), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	EXPECT(r, 0);
	/* The node is the inode, not its name. */
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/null", AT_FDCWD, "t/nul2"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/nul2", &st, 0), 0);
	CHECK(S_ISCHR(st.st_mode));
	EXPECT(st.st_rdev, 0x103);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/nul2", O_RDWR, 0));
	EXPECT(S3(SYS_write, fd, "abcde", 5), 5);
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/nul2", 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/*
 * Linux fs/namei.c may_mknod(): mknod(S_IFREG) and mknod(mode 0) create an
 * empty regular file. systemd make_inaccessible_nodes() uses
 * mknodat(..., S_IFREG | 0000) for /run/systemd/inaccessible/reg; ENOSYS
 * leaves ProtectKernelLogs unable to bind that node onto /proc/kmsg.
 */
int fs_mknodat_reg(void)
{
	struct stat st;

	(void)S1(SYS_umask, 0);
	EXPECT(S4(SYS_mknodat, AT_FDCWD, "mreg", S_IFREG, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "mreg", &st, 0), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT(st.st_size, 0);
	EXPECT_ERR(S4(SYS_mknodat, AT_FDCWD, "mreg", S_IFREG, 0), EEXIST);
	EXPECT(S4(SYS_mknodat, AT_FDCWD, "mzero", 0600, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "mzero", &st, 0), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT_ERR(S4(SYS_mknodat, AT_FDCWD, "mdir", S_IFDIR | 0755, 0), EPERM);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "mreg", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "mzero", 0), 0);
	(void)S1(SYS_umask, 022);
	return CONF_PASS;
}

/* Fast (in the inode) and slow (in a block) ext2 symlinks persist. */
int fs_symlink_ext2_remount(void)
{
	static const char slow[] =
		"./././././././././././././././././././././././././././target";
	struct stat st;
	char buf[96];
	long fd;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	OK(fd, conf_creat("t/target", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "target", AT_FDCWD, "t/fast"), 0);
	EXPECT(S3(SYS_symlinkat, slow, AT_FDCWD, "t/slow"), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	EXPECT(r, 0);
	EXPECT(S4(SYS_readlinkat, AT_FDCWD, "t/fast", buf, sizeof(buf)), 6);
	CHECK(rt_memeq(buf, "target", 6));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/slow", AT_FDCWD, "t/slow2"), 0);
	EXPECT(S4(SYS_readlinkat, AT_FDCWD, "t/slow2", buf, sizeof(buf)),
	       (long)sizeof(slow) - 1);
	CHECK(rt_memeq(buf, slow, sizeof(slow) - 1));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/slow2", &st, AT_SYMLINK_NOFOLLOW),
	       0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(st.st_size, (long)sizeof(slow) - 1);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/slow2", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), HELLO_LEN);
	CHECK(rt_memeq(buf, hello, HELLO_LEN));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/fast", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/slow2", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/target", 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* A file reaches every level of block tables; its holes take no blocks. */
int fs_ext2_large_file(void)
{
	static const long at[] = { 0, 20000, 300000, 70L << 20, 5L << 30 };
	const int n = sizeof(at) / sizeof(at[0]);
	struct statfs before;
	struct statfs after;
	struct stat st;
	char buf[16];
	long fd;
	int i;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	EXPECT(S2(SYS_statfs, "t", &before), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/big", O_CREAT | O_RDWR, 0600));
	for (i = 0; i < n; i++)
		EXPECT(S4(SYS_pwrite64, fd, hello, HELLO_LEN, at[i]), HELLO_LEN);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(conf_mount_scratch(ext2_scratch, "ext2", "ext2"), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, "t/big", O_RDWR, 0));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_size, at[n - 1] + HELLO_LEN);
	CHECK(st.st_blocks > 0 && st.st_blocks < 256);
	for (i = 0; i < n; i++)
	{
		EXPECT(S4(SYS_pread64, fd, buf, HELLO_LEN, at[i]), HELLO_LEN);
		CHECK(rt_memeq(buf, hello, HELLO_LEN));
	}
	EXPECT(S4(SYS_pread64, fd, buf, 4, 1L << 30), 4);
	CHECK(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0);

	EXPECT(S2(SYS_ftruncate, fd, 3), 0);
	EXPECT(S2(SYS_ftruncate, fd, 3L << 30), 0);
	EXPECT(S4(SYS_pread64, fd, buf, 8, 0), 8);
	CHECK(rt_memeq(buf, hello, 3) && buf[3] == 0 && buf[7] == 0);
	EXPECT(S4(SYS_pread64, fd, buf, 4, 20000), 4);
	CHECK(buf[0] == 0 && buf[3] == 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/big", 0), 0);
	EXPECT(S2(SYS_statfs, "t", &after), 0);
	EXPECT(after.f_bfree, before.f_bfree);
	EXPECT(after.f_ffree, before.f_ffree);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/*
 * write(2) may reach the disk later, but not be known later: a full disk is
 * told by the write, a time set after it stays, umount(2) waits for it, and a
 * file that is unlinked gives its blocks back at once.
 */
int fs_ext2_write_reaches_disk_late(void)
{
	static char piece[8192];
	const struct timespec old[2] = { { 1000, 0 }, { 1000, 0 } };
	struct statfs before;
	struct statfs after;
	struct stat st;
	long size = 0;
	long back;
	long fd;
	long n;
	int i;

	i = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (i != 0)
		return i;
	EXPECT(S2(SYS_statfs, "t", &before), 0);
	/* Around what is written, a hole and the old contents. */
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/f", O_CREAT | O_RDWR, 0600));
	EXPECT(S4(SYS_pwrite64, fd, hello, HELLO_LEN, 5000), HELLO_LEN);
	EXPECT(S1(SYS_syncfs, fd), 0);
	EXPECT(S4(SYS_pwrite64, fd, hello, 2, 5001), 2);
	EXPECT(S4(SYS_utimensat, AT_FDCWD, "t/f", old, 0), 0);
	EXPECT(S1(SYS_syncfs, fd), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_mtime, 1000);
	EXPECT(st.st_size, 5000 + HELLO_LEN);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(conf_mount_scratch(ext2_scratch, "ext2", "ext2"), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/f", O_RDWR, 0));
	EXPECT(S3(SYS_read, fd, piece, sizeof(piece)), 5000 + HELLO_LEN);
	CHECK(piece[0] == 0 && piece[4095] == 0 && piece[4096] == 0 && piece[4999] == 0);
	CHECK(piece[5000] == hello[0] && piece[5001] == hello[0] &&
	      piece[5002] == hello[1] && piece[5003] == hello[3]);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/f", 0), 0);
	EXPECT(S2(SYS_statfs, "t", &after), 0);
	EXPECT(after.f_bfree, before.f_bfree);

	OK(fd, S4(SYS_openat, AT_FDCWD, "t/full", O_CREAT | O_RDWR, 0600));
	for (;;)
	{
		for (i = 0; i < (int)sizeof(piece); i++)
			piece[i] = (char)(size / 512 + i);
		n = S3(SYS_write, fd, piece, sizeof(piece));
		if (n <= 0)
			break;
		size += n;
	}
	EXPECT_ERR(n, ENOSPC);
	/* All that was taken had its place. */
	EXPECT(S1(SYS_syncfs, fd), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(conf_mount_scratch(ext2_scratch, "ext2", "ext2"), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/full", O_RDONLY, 0));
	for (back = 0; (n = S3(SYS_read, fd, piece, sizeof(piece))) > 0; back += n)
	{
		for (i = 0; i < n; i += 97)
			CHECK(piece[i] == (char)(back / 512 + i));
	}
	EXPECT(n, 0);
	EXPECT(back, size);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/full", 0), 0);

	/* Nobody waits for a file that is gone. */
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/gone", O_CREAT | O_RDWR, 0600));
	for (i = 0; i < 32; i++)
		EXPECT(S3(SYS_write, fd, piece, sizeof(piece)), (long)sizeof(piece));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/gone", 0), 0);
	EXPECT(S2(SYS_statfs, "t", &after), 0);
	EXPECT(after.f_bfree, before.f_bfree);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

#define HOLE_PAGES 20

/*
 * What can be read of a buffer that ends in memory that is not there is
 * written, by write(2) and by pwrite(2), and the rest is not an error yet.
 */
int fs_write_up_to_a_hole(void)
{
	static char back[HOLE_PAGES * (long)RT_PAGE];
	char *buf;
	long fd;
	long a;
	long i;

	OK(a, S6(SYS_mmap, 0, (HOLE_PAGES + 1) * RT_PAGE, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	buf = (char *)a;
	for (i = 0; i < HOLE_PAGES * (long)RT_PAGE; i++)
		buf[i] = (char)(i / 7);
	EXPECT(S2(SYS_munmap, buf + HOLE_PAGES * (long)RT_PAGE, RT_PAGE), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "hole", O_CREAT | O_RDWR, 0600));
	EXPECT(S3(SYS_write, fd, buf, (HOLE_PAGES + 1) * RT_PAGE), HOLE_PAGES * (long)RT_PAGE);
	EXPECT_ERR(S3(SYS_write, fd, buf + HOLE_PAGES * (long)RT_PAGE, RT_PAGE), EFAULT);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), HOLE_PAGES * (long)RT_PAGE);
	EXPECT(S4(SYS_pread64, fd, back, sizeof(back), 0), HOLE_PAGES * (long)RT_PAGE);
	CHECK(rt_memeq(back, buf, sizeof(back)));
	EXPECT(S2(SYS_ftruncate, fd, 0), 0);
	EXPECT(S4(SYS_pwrite64, fd, buf + RT_PAGE, HOLE_PAGES * (long)RT_PAGE, RT_PAGE),
	       (HOLE_PAGES - 1) * RT_PAGE);
	EXPECT(S4(SYS_pread64, fd, back, sizeof(back), RT_PAGE), (HOLE_PAGES - 1) * RT_PAGE);
	CHECK(rt_memeq(back, buf + RT_PAGE, (HOLE_PAGES - 1) * RT_PAGE));
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define RANDOM_MAX (96 * 1024)
#define RANDOM_OPS 1200

static uint32_t random_next(uint32_t *x)
{
	*x ^= *x << 13;
	*x ^= *x >> 17;
	*x ^= *x << 5;
	return *x;
}

/*
 * Writes, reads, stores to a mapping and truncations in any order: the file
 * always has what a copy of it in memory has (fsx).
 */
int fs_ext2_random_ops(void)
{
	static unsigned char good[RANDOM_MAX];
	static unsigned char buf[RANDOM_MAX];
	uint32_t x = 0x2545f491U;
	unsigned char *map;
	long size = 0;
	long fd;
	long i;
	int op;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/x", O_CREAT | O_RDWR, 0600));
	for (op = 0; op < RANDOM_OPS; op++)
	{
		long off = random_next(&x) % RANDOM_MAX;
		long len = 1 + random_next(&x) % (op % 4 ? 5000 : 40000);
		long has;

		if (len > RANDOM_MAX - off)
			len = RANDOM_MAX - off;
		has = off >= size ? 0 : size - off < len ? size - off : len;
		switch (random_next(&x) % 8)
		{
		case 0:
		case 1:
		case 2:
			for (i = 0; i < len; i++)
				good[off + i] = (unsigned char)(op + i / 3);
			EXPECT(S4(SYS_pwrite64, fd, good + off, len, off), len);
			if (off + len > size)
				size = off + len;
			break;
		case 3:
		case 4:
			EXPECT(S4(SYS_pread64, fd, buf, len, off), has);
			CHECK(rt_memeq(buf, good + off, (unsigned long)has));
			break;
		case 5:
			EXPECT(S2(SYS_ftruncate, fd, off), 0);
			for (i = off; i < size; i++)
				good[i] = 0;
			size = off;
			break;
		case 6:
			if (size == 0)
				break;
			OK(i, S6(SYS_mmap, 0, size, PROT_READ | PROT_WRITE,
				 MAP_SHARED, fd, 0));
			map = (unsigned char *)i;
			CHECK(rt_memeq(map, good, (unsigned long)size));
			for (i = off; i < off + has; i++)
				map[i] = good[i] = (unsigned char)(op * 5 + i);
			EXPECT(S2(SYS_munmap, map, size), 0);
			break;
		default:
			if (op % 5 == 0)
				EXPECT(S1(SYS_fsync, fd), 0);
			break;
		}
	}
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(conf_mount_scratch(ext2_scratch, "ext2", "ext2"), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/x", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), size);
	CHECK(rt_memeq(buf, good, (unsigned long)size));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/x", 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* t/w<n>: piece @k of writer @n says who wrote it and where. */
static void writer_piece(char *buf, int n, int k)
{
	int i;

	for (i = 0; i < 1024; i++)
		buf[i] = (char)('a' + n);
	buf[0] = (char)k;
	buf[1] = (char)(k >> 8);
}

/* Writer @n starts when @gate closes, with every other writer. */
static int ext2_writer(int n, const int *gate)
{
	char path[] = "t/w0";
	char buf[1024];
	unsigned long cpu;
	long fd;
	int k;

	cpu = 1UL << n;
	/* One CPU each, where there are enough: they really run at once. */
	(void)S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu);
	S1(SYS_close, gate[1]);
	(void)S3(SYS_read, gate[0], buf, 1);
	path[3] = (char)('0' + n);
	fd = S4(SYS_openat, AT_FDCWD, path, O_CREAT | O_WRONLY, 0600);
	if (fd < 0)
		return 1;
	for (k = 0; k < EXT2_WRITER_KB; k++)
	{
		writer_piece(buf, n, k);
		if (S3(SYS_write, fd, buf, sizeof(buf)) != (long)sizeof(buf))
			return 1;
	}
	return S1(SYS_close, fd) == 0 ? 0 : 1;
}

/*
 * Files written at once on several CPUs never share a block, and the free
 * count drops by exactly what they hold.
 */
int fs_ext2_parallel_writers(void)
{
	char path[] = "t/w0";
	char want[1024];
	char got[1024];
	struct statfs before;
	struct statfs after;
	struct stat st;
	long pid[EXT2_WRITERS];
	long sectors = 0;
	int gate[2];
	long fd;
	int status;
	int n;
	int k;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	EXPECT(S2(SYS_statfs, "t", &before), 0);
	EXPECT(S2(SYS_pipe2, gate, 0), 0);
	for (n = 0; n < EXT2_WRITERS; n++)
	{
		OK(pid[n], rt_fork());
		if (pid[n] == 0)
			rt_exit(ext2_writer(n, gate));
	}
	rt_sleep_ms(50);
	S1(SYS_close, gate[0]);
	S1(SYS_close, gate[1]);
	for (n = 0; n < EXT2_WRITERS; n++)
	{
		EXPECT(rt_wait(pid[n], &status, 0), pid[n]);
		EXPECT(RT_EXITCODE(status), 0);
	}
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(conf_mount_scratch(ext2_scratch, "ext2", "ext2"), 0);

	for (n = 0; n < EXT2_WRITERS; n++)
	{
		path[3] = (char)('0' + n);
		OK(fd, S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0));
		EXPECT(S2(SYS_fstat, fd, &st), 0);
		EXPECT(st.st_size, EXT2_WRITER_KB * 1024L);
		sectors += st.st_blocks;
		for (k = 0; k < EXT2_WRITER_KB; k++)
		{
			writer_piece(want, n, k);
			EXPECT(S3(SYS_read, fd, got, sizeof(got)), (long)sizeof(got));
			if (!rt_memeq(got, want, sizeof(got)))
			{
				rt_diag("writer=", n);
				rt_diag("piece=", k);
				CHECK(0);
			}
		}
		EXPECT(S1(SYS_close, fd), 0);
	}
	EXPECT(S2(SYS_statfs, "t", &after), 0);
	EXPECT((long)(before.f_bfree - after.f_bfree),
	       sectors / (before.f_bsize / 512));
	for (n = 0; n < EXT2_WRITERS; n++)
	{
		path[3] = (char)('0' + n);
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, path, 0), 0);
	}
	EXPECT(S2(SYS_statfs, "t", &after), 0);
	EXPECT(after.f_bfree, before.f_bfree);
	EXPECT(after.f_ffree, before.f_ffree);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

#define LONG_NAMES 100
#define LONG_NAME_LEN 250

/* t/d/<number, then the letter x to LONG_NAME_LEN characters> */
static const char *long_name(char *buf, int number)
{
	int i;

	buf[0] = 't';
	buf[1] = '/';
	buf[2] = 'd';
	buf[3] = '/';
	for (i = 0; i < LONG_NAME_LEN; i++)
		buf[4 + i] = 'x';
	buf[4] = (char)('0' + number / 100);
	buf[5] = (char)('0' + number / 10 % 10);
	buf[6] = (char)('0' + number % 10);
	buf[4 + LONG_NAME_LEN] = 0;
	return buf;
}

/* Long names, a directory of many blocks, and 32-bit owners stay. */
int fs_ext2_names_and_owners(void)
{
	char path[4 + LONG_NAME_LEN + 1];
	struct stat st;
	long fd;
	int i;
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/d", 0755), 0);
	for (i = 0; i < LONG_NAMES; i++)
	{
		OK(fd, S4(SYS_openat, AT_FDCWD, long_name(path, i),
			  O_CREAT | O_EXCL | O_WRONLY, 0600));
		EXPECT(S3(SYS_fchown, fd, 100000 + i, 200000 + i), 0);
		/* chown(2): -1 leaves that owner as it is. */
		EXPECT(S3(SYS_fchown, fd, -1, 200000 + i), 0);
		EXPECT(S3(SYS_fchown, fd, 100000 + i, -1), 0);
		EXPECT(S1(SYS_close, fd), 0);
	}
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(conf_mount_scratch(ext2_scratch, "ext2", "ext2"), 0);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "t/d", AT_REMOVEDIR), ENOTEMPTY);
	for (i = 0; i < LONG_NAMES; i++)
	{
		EXPECT(S4(SYS_newfstatat, AT_FDCWD, long_name(path, i), &st, 0),
		       0);
		EXPECT(st.st_uid, 100000 + i);
		EXPECT(st.st_gid, 200000 + i);
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, path, 0), 0);
	}
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/d", AT_REMOVEDIR), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* An absolute symlink target starts at the process root (chroot). */
int fs_symlink_chroot_absolute(void)
{
	int status = 0;
	long pid;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "r", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "r/d", 0755), 0);
	OK(fd, conf_creat("r/d/f", hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "/d/f", AT_FDCWD, "r/l"), 0);
	EXPECT(S3(SYS_symlinkat, "/d", AT_FDCWD, "r/d2"), 0);
	EXPECT(S3(SYS_symlinkat, "/../../d/f", AT_FDCWD, "r/up"), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		char buf[16];

		if (S1(SYS_chroot, "r") != 0 || S1(SYS_chdir, "/") != 0)
			rt_exit(100);
		fd = S4(SYS_openat, AT_FDCWD, "/l", O_RDONLY, 0);
		if (fd < 0 || S3(SYS_read, fd, buf, sizeof(buf)) != HELLO_LEN)
			rt_exit(1);
		if (S4(SYS_openat, AT_FDCWD, "d2/f", O_RDONLY, 0) < 0)
			rt_exit(2);
		if (S4(SYS_openat, AT_FDCWD, "up", O_RDONLY, 0) < 0)
			rt_exit(3);
		rt_exit(0);
	}
	CHECK(pid > 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT((status >> 8) & 0xff, 0);
	return CONF_PASS;
}

/*
 * Directory rename under @base: in place, to another parent (its ".."
 * follows), over an empty directory, never into itself.
 */
static int rename_dir_in(const char *a, const char *b, const char *c,
			 const char *cb, const char *cbsub, const char *e,
			 const char *cbx)
{
	struct stat st, dir, up;
	long fd;
	char f[48];

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, a, 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, c, 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, e, 0755), 0);
	f[0] = '\0';
	rt_cat(f, sizeof(f), a);
	rt_cat(f, sizeof(f), "/f");
	OK(fd, conf_creat(f, hello));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, a, AT_FDCWD, b), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, a, &st, 0), ENOENT);
	EXPECT(S4(SYS_renameat, AT_FDCWD, b, AT_FDCWD, cb), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, cbsub, &st, 0), 0);
	EXPECT(st.st_size, HELLO_LEN);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, c, &dir, 0), 0);
	f[0] = '\0';
	rt_cat(f, sizeof(f), cb);
	rt_cat(f, sizeof(f), "/..");
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, f, &up, 0), 0);
	CHECK(up.st_ino == dir.st_ino && up.st_dev == dir.st_dev);
	EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, c, AT_FDCWD, cbx), EINVAL);
	EXPECT(S4(SYS_renameat, AT_FDCWD, cb, AT_FDCWD, e), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, cb, &st, 0), ENOENT);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, c, &dir, 0), 0);
	EXPECT(dir.st_nlink, 2);
	return CONF_PASS;
}

/* rename(2) of a directory on the runner's filesystem (MINIX on IR0). */
int fs_rename_dir(void)
{
	return rename_dir_in("a", "b", "c", "c/b", "c/b/f", "e", "c/b/x");
}

/* rename(2) of a directory on tmpfs. */
int fs_rename_dir_tmpfs(void)
{
	int r;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	r = rename_dir_in("t/a", "t/b", "t/c", "t/c/b", "t/c/b/f", "t/e",
			  "t/c/b/x");
	if (r != CONF_PASS)
		return r;
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* rename(2) of a directory on ext2: ".." and both parents follow it. */
int fs_rename_dir_ext2(void)
{
	int r;

	r = conf_mount_scratch(ext2_scratch, "ext2", "ext2");
	if (r != 0)
		return r;
	/* The scratch disk is shared by the ext2 cases: names of its own. */
	r = rename_dir_in("t/ra", "t/rb", "t/rc", "t/rc/rb", "t/rc/rb/f",
			  "t/re", "t/rc/rb/x");
	if (r != CONF_PASS)
		return r;
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* mount(2) of tmpfs has no limit but memory: each one is a tree of its own. */
int fs_tmpfs_many_mounts(void)
{
	enum { MOUNTS = 48 };
	struct stat st;
	int i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	for (i = 0; i < MOUNTS; i++)
	{
		EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
		EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "t/f", &st, 0), ENOENT);
		EXPECT(S1(SYS_close, conf_creat("t/f", hello)), 0);
	}
	for (i = 0; i < MOUNTS; i++)
	{
		EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/f", &st, 0), 0);
		EXPECT(S2(SYS_umount2, "t", 0), 0);
	}
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "t/f", &st, 0), ENOENT);
	return CONF_PASS;
}

static int fat_holds(const char *path, const char *want, long len)
{
	char buf[16];
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n = S3(SYS_read, fd, buf, sizeof(buf));

	S1(SYS_close, fd);
	return n == len && rt_memeq(buf, want, (size_t)len);
}

/*
 * rename(2) on FAT16 moves the file, it does not copy it: one that is open
 * goes along, within a directory and to another, and so does a directory
 * with what it holds. FAT has no hard links.
 */
int fs_fat_rename(void)
{
	struct stat st;
	long fd;
	int r;

	r = conf_mount_scratch(fat_scratch, "fat16", "vfat");
	if (r != 0)
		return r;
	OK(fd, conf_creat("t/ra", "one"));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/rd", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/re", 0755), 0);
	EXPECT_ERR(S5(SYS_linkat, AT_FDCWD, "t/ra", AT_FDCWD, "t/rl", 0), EPERM);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "t/rl", &st, 0), ENOENT);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/ra", AT_FDCWD, "t/rb"), 0);
	EXPECT(S4(SYS_pwrite64, fd, "two", 3, 0), 3);
	CHECK(fat_holds("t/rb", "two", 3));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/rb", AT_FDCWD, "t/rd/rc"), 0);
	EXPECT(S4(SYS_pwrite64, fd, "three", 5, 0), 5);
	CHECK(fat_holds("t/rd/rc", "three", 5));
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "t/rb", &st, 0), ENOENT);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/rd", AT_FDCWD, "t/re/rf"), 0);
	CHECK(fat_holds("t/re/rf/rc", "three", 5));
	CHECK(fat_holds("t/re/rf/../rf/rc", "three", 5));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/re/rf/rc", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/re/rf", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/re", AT_REMOVEDIR), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* FAT16 stores no FIFO, device or symlink: mknod and symlink are EPERM. */
int fs_fat_mknod_eperm(void)
{
	int r;

	r = conf_mount_scratch(fat_scratch, "fat16", "vfat");
	if (r != 0)
		return r;
	EXPECT_ERR(S4(SYS_mknodat, AT_FDCWD, "t/p", S_IFIFO | 0644, 0), EPERM);
	EXPECT_ERR(S3(SYS_symlinkat, "x", AT_FDCWD, "t/l"), EPERM);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/*
 * open(2): the status flags and the offset belong to the open file
 * description, which dup(2) and fork(2) share; FD_CLOEXEC belongs to the
 * descriptor.
 */
static int dup_shares_flags(int fd)
{
	int status = 0;
	long pid;
	long dup;

	dup = S1(SYS_dup, fd);
	if (dup < 0)
		return 1;
	if (S3(SYS_fcntl, fd, F_SETFL, O_NONBLOCK) != 0)
		return 2;
	if (!(S3(SYS_fcntl, dup, F_GETFL, 0) & O_NONBLOCK))
		return 3;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S3(SYS_fcntl, dup, F_SETFL, 0) != 0);
	if (pid < 0 || rt_wait(pid, &status, 0) != pid || status != 0)
		return 4;
	if (S3(SYS_fcntl, fd, F_GETFL, 0) & O_NONBLOCK)
		return 5;
	if (S3(SYS_fcntl, fd, F_SETFD, FD_CLOEXEC) != 0)
		return 6;
	if (S3(SYS_fcntl, dup, F_GETFD, 0) & FD_CLOEXEC)
		return 7;
	return S1(SYS_close, dup) == 0 ? 0 : 8;
}

int fs_dup_shares_status_flags(void)
{
	int p[2];
	long fd;

	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(dup_shares_flags(p[0]), 0);
	EXPECT(S1(SYS_close, p[0]), 0);
	EXPECT(S1(SYS_close, p[1]), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "dupf", O_CREAT | O_RDWR, 0644));
	EXPECT(dup_shares_flags((int)fd), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Every open takes the lowest free descriptor, 0 included. */
int fd_lowest_free_anonymous(void)
{
	long saved;
	long fd;
	int p[2];
	int ok;

	OK(saved, S3(SYS_fcntl, 0, F_DUPFD, 10));
	EXPECT(S1(SYS_close, 0), 0);
	ok = S2(SYS_pipe2, p, 0) == 0 && p[0] == 0;
	S1(SYS_close, p[0]);
	S1(SYS_close, p[1]);
	fd = S2(SYS_eventfd2, 0, 0);
	ok = ok && fd == 0;
	S1(SYS_close, fd);
	fd = S1(SYS_epoll_create1, 0);
	ok = ok && fd == 0;
	S1(SYS_close, fd);
	fd = S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
	ok = ok && fd == 0;
	S1(SYS_close, fd);
	EXPECT(S3(SYS_dup3, saved, 0, 0), 0);
	EXPECT(S1(SYS_close, saved), 0);
	EXPECT(ok, 1);
	return CONF_PASS;
}

/* A private mapping of a memfd keeps its writes to itself. */
int fd_memfd_private_map(void)
{
	volatile char *priv;
	volatile char *shared;
	char c = 'a';
	long fd;
	long p;

	OK(fd, S2(SYS_memfd_create, "priv", 0));
	EXPECT(S2(SYS_ftruncate, fd, 4096), 0);
	EXPECT(S4(SYS_pwrite64, fd, &c, 1, 0), 1);
	OK(p, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
	priv = (volatile char *)p;
	OK(p, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	shared = (volatile char *)p;
	CHECK(priv[0] == 'a');
	priv[0] = 'p';
	CHECK(shared[0] == 'a');
	shared[0] = 's';
	CHECK(priv[0] == 'p');
	EXPECT(S4(SYS_pread64, fd, &c, 1, 0), 1);
	EXPECT(c, 's');
	return CONF_PASS;
}

/* A mount(2) or umount2(2) that fails says so in its result and nowhere else. */
int fs_mount_failure_is_silent(void)
{
	char buf[64];
	long saved;
	int p[2];

	EXPECT(S2(SYS_pipe2, p, O_NONBLOCK), 0);
	OK(saved, S1(SYS_dup, 2));
	EXPECT(S3(SYS_dup3, p[1], 2, 0), 2);
	(void)S5(SYS_mount, "none", "no-such-dir", "tmpfs", 0, 0);
	(void)S2(SYS_umount2, "no-such-dir", 0);
	EXPECT(S3(SYS_dup3, saved, 2, 0), 2);
	EXPECT_ERR(S3(SYS_read, p[0], buf, sizeof(buf)), EAGAIN);
	return CONF_PASS;
}

/* memfd_create(2): read(2), write(2), pread(2) and lseek(2) like any file. */
int fd_memfd_read_write(void)
{
	char buf[16];
	long fd;

	OK(fd, S2(SYS_memfd_create, "rw", 0));
	EXPECT(S3(SYS_write, fd, "abcdef", 6), 6);
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 0);
	EXPECT(S3(SYS_lseek, fd, 2, SEEK_SET), 2);
	EXPECT(S3(SYS_read, fd, buf, 2), 2);
	EXPECT(rt_memeq(buf, "cd", 2), 1);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), 4);
	EXPECT(S4(SYS_pread64, fd, buf, sizeof(buf), 1), 5);
	EXPECT(rt_memeq(buf, "bcdef", 5), 1);
	EXPECT(S4(SYS_pwrite64, fd, "XY", 2, 5000), 2);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_END), 5002);
	EXPECT(S4(SYS_pread64, fd, buf, 4, 4999), 3);
	EXPECT(rt_memeq(buf, "\0XY", 3), 1);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The permission bits fstat(2) shows for @fd, or -1. */
static long fd_perm(long fd)
{
	struct stat st;

	if (S2(SYS_fstat, fd, &st) != 0)
		return -1;
	return st.st_mode & 07777;
}

/*
 * Linux memfd_add_seals() and its checks: a memfd made with
 * MFD_ALLOW_SEALING takes F_ADD_SEALS, and each seal stops what it names:
 * shrinking or growing it (ftruncate, a write past the end), writing it
 * (write, a shared writable mapping, mprotect to one), more seals. Without
 * the flag its one seal is F_SEAL_SEAL. MFD_NOEXEC_SEAL drops the x bits
 * and seals them (F_SEAL_EXEC). Mesa, Wayland and Firefox's IPC shared
 * memory create theirs this way.
 */
int fd_memfd_seals(void)
{
	long fd;
	long p;
	int pfd[2];

	EXPECT(S2(SYS_memfd_create, "bad", 0x100), -EINVAL);
	EXPECT(S2(SYS_memfd_create, "bad", MFD_EXEC_ | MFD_NOEXEC_SEAL_), -EINVAL);

	/* Without MFD_ALLOW_SEALING: sealed against seals. */
	OK(fd, S2(SYS_memfd_create, "plain", 0));
	EXPECT(S3(SYS_fcntl, fd, F_GET_SEALS_, 0), SEAL_SEAL_);
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_SHRINK_), -EPERM);
	EXPECT(fd_perm(fd), 0777);
	EXPECT(S1(SYS_close, fd), 0);

	/* Shrink and grow. */
	OK(fd, S2(SYS_memfd_create, "sz", MFD_ALLOW_SEALING_));
	EXPECT(S3(SYS_fcntl, fd, F_GET_SEALS_, 0), 0);
	EXPECT(S3(SYS_write, fd, "abcdefgh", 8), 8);
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, 0x40), -EINVAL);
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_SHRINK_ | SEAL_GROW_), 0);
	EXPECT(S3(SYS_fcntl, fd, F_GET_SEALS_, 0), SEAL_SHRINK_ | SEAL_GROW_);
	EXPECT(S2(SYS_ftruncate, fd, 4), -EPERM);
	EXPECT(S2(SYS_ftruncate, fd, 16), -EPERM);
	EXPECT(S2(SYS_ftruncate, fd, 8), 0);
	EXPECT(S4(SYS_pwrite64, fd, "XY", 2, 6), 2);
	EXPECT(S4(SYS_pwrite64, fd, "XY", 2, 7), -EPERM);

	/* Write: not while a shared mapping may write it. */
	OK(p, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_WRITE_), -EBUSY);
	EXPECT(S2(SYS_munmap, p, 4096), 0);
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_WRITE_), 0);
	EXPECT(S4(SYS_pwrite64, fd, "Z", 1, 0), -EPERM);
	EXPECT(S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), -EPERM);
	OK(p, S6(SYS_mmap, 0, 4096, PROT_READ, MAP_SHARED, fd, 0));
	EXPECT(*(volatile char *)p, 'a');
	EXPECT(S3(SYS_mprotect, p, 4096, PROT_READ | PROT_WRITE), -EACCES);
	EXPECT(S2(SYS_munmap, p, 4096), 0);
	OK(p, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
	EXPECT(S2(SYS_munmap, p, 4096), 0);
	/* And no more seals after F_SEAL_SEAL. */
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_SEAL_), 0);
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_EXEC_), -EPERM);
	EXPECT(S3(SYS_fcntl, fd, F_GET_SEALS_, 0),
	       SEAL_SEAL_ | SEAL_SHRINK_ | SEAL_GROW_ | SEAL_WRITE_);
	EXPECT(S1(SYS_close, fd), 0);

	/* A future write seal leaves a writable mapping that is there. */
	OK(fd, S2(SYS_memfd_create, "fw", MFD_ALLOW_SEALING_));
	EXPECT(S2(SYS_ftruncate, fd, 4096), 0);
	OK(p, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_FUTURE_WRITE_), 0);
	*(volatile char *)p = 'q';
	EXPECT(S3(SYS_write, fd, "q", 1), -EPERM);
	EXPECT(S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), -EPERM);
	EXPECT(S2(SYS_munmap, p, 4096), 0);
	EXPECT(S1(SYS_close, fd), 0);

	/* F_SEAL_EXEC on an executable memfd seals writes too. */
	OK(fd, S2(SYS_memfd_create, "ex", MFD_ALLOW_SEALING_));
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_EXEC_), 0);
	EXPECT(S3(SYS_fcntl, fd, F_GET_SEALS_, 0), SEAL_EXEC_ | SEAL_SHRINK_ |
	       SEAL_GROW_ | SEAL_WRITE_ | SEAL_FUTURE_WRITE_);
	EXPECT(S1(SYS_close, fd), 0);

	/* MFD_NOEXEC_SEAL: no x bits, sealed so, and other seals allowed. */
	OK(fd, S2(SYS_memfd_create, "nx", MFD_NOEXEC_SEAL_));
	EXPECT(S3(SYS_fcntl, fd, F_GET_SEALS_, 0), SEAL_EXEC_);
	EXPECT(fd_perm(fd), 0666);
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_GROW_), 0);
	EXPECT(S1(SYS_close, fd), 0);

	/* Seals are a memfd's: a pipe has none. */
	EXPECT(S2(SYS_pipe2, pfd, 0), 0);
	EXPECT(S3(SYS_fcntl, pfd[1], F_GET_SEALS_, 0), -EINVAL);
	EXPECT(S3(SYS_fcntl, pfd[1], F_ADD_SEALS_, SEAL_SEAL_), -EINVAL);
	EXPECT(S1(SYS_close, pfd[0]), 0);
	EXPECT(S1(SYS_close, pfd[1]), 0);
	return CONF_PASS;
}

/*
 * open(2) of /proc/self/fd/N of a memfd (Linux proc_fd_link()): a new open
 * file of the same memory, with the access mode it asks for; it lives on
 * when the first one is closed, and O_TRUNC empties it. Firefox reopens
 * its IPC memfd read-only this way to hand out a read-only copy.
 */
int fd_memfd_proc_reopen(void)
{
	char path[64];
	char buf[8];
	struct stat st;
	long fd, ro, rw;

	OK(fd, S2(SYS_memfd_create, "re", 0));
	EXPECT(S3(SYS_write, fd, "hello", 5), 5);
	OK(ro, S4(SYS_openat, AT_FDCWD, self_fd_path(path, sizeof(path), fd),
		  O_RDONLY | O_CLOEXEC, 0));
	EXPECT(S3(SYS_read, ro, buf, 5), 5);
	CHECK(rt_memeq(buf, "hello", 5));
	EXPECT(S3(SYS_write, ro, "x", 1), -EBADF);
	OK(rw, S4(SYS_openat, AT_FDCWD, self_fd_path(path, sizeof(path), fd),
		  O_RDWR, 0));
	EXPECT(S4(SYS_pwrite64, rw, "J", 1, 0), 1);
	EXPECT(S4(SYS_pread64, fd, buf, 5, 0), 5);
	CHECK(rt_memeq(buf, "Jello", 5));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, rw), 0);
	EXPECT(S4(SYS_pread64, ro, buf, 5, 0), 5);
	CHECK(rt_memeq(buf, "Jello", 5));
	OK(rw, S4(SYS_openat, AT_FDCWD, self_fd_path(path, sizeof(path), ro),
		  O_RDWR | O_TRUNC, 0));
	EXPECT(S2(SYS_fstat, ro, &st), 0);
	EXPECT(st.st_size, 0);
	EXPECT(S1(SYS_close, rw), 0);
	EXPECT(S1(SYS_close, ro), 0);
	return CONF_PASS;
}

/* The size fstat(2) shows for @fd, or -1. */
static long fd_size(long fd)
{
	struct stat st;

	if (S2(SYS_fstat, fd, &st) != 0)
		return -1;
	return st.st_size;
}

/*
 * fallocate(2) (Linux vfs_fallocate(), shmem_fallocate()): a memfd or a
 * tmpfs file takes the space, growing unless FALLOC_FL_KEEP_SIZE, and a
 * punched hole reads as zeros; the checks come in Linux's order. glibc's
 * posix_fallocate(3) emulates it only on EOPNOTSUPP, so ENOSYS fails it:
 * Firefox sizes its shared memory so and crashes.
 */
int fd_fallocate(void)
{
	char buf[4];
	long fd, ro;
	int pfd[2];
	char path[64];

	OK(fd, S2(SYS_memfd_create, "fa", MFD_ALLOW_SEALING_));
	EXPECT(S4(SYS_fallocate, fd, 0, 0, 8192), 0);
	EXPECT(fd_size(fd), 8192);
	EXPECT(S4(SYS_fallocate, fd, FALLOC_KEEP_SIZE_, 0, 16384), 0);
	EXPECT(fd_size(fd), 8192);
	EXPECT(S4(SYS_pwrite64, fd, "abc", 3, 0), 3);
	EXPECT(S4(SYS_fallocate, fd, FALLOC_PUNCH_HOLE_ | FALLOC_KEEP_SIZE_, 1, 1), 0);
	EXPECT(S4(SYS_pread64, fd, buf, 3, 0), 3);
	CHECK(rt_memeq(buf, "a\0c", 3));
	EXPECT(fd_size(fd), 8192);
	EXPECT(S4(SYS_fallocate, fd, FALLOC_PUNCH_HOLE_, 0, 1), -EOPNOTSUPP);
	EXPECT(S4(SYS_fallocate, fd, 0x100, 0, 1), -EOPNOTSUPP);
	EXPECT(S4(SYS_fallocate, fd, 0, 0, 0), -EINVAL);
	EXPECT(S4(SYS_fallocate, fd, 0, -1, 1), -EINVAL);
	OK(ro, S4(SYS_openat, AT_FDCWD, self_fd_path(path, sizeof(path), fd),
		  O_RDONLY, 0));
	EXPECT(S4(SYS_fallocate, ro, 0, 0, 1), -EBADF);
	EXPECT(S1(SYS_close, ro), 0);
	EXPECT(S3(SYS_fcntl, fd, F_ADD_SEALS_, SEAL_GROW_), 0);
	EXPECT(S4(SYS_fallocate, fd, 0, 8000, 1000), -EPERM);
	EXPECT(S4(SYS_fallocate, fd, 0, 0, 4096), 0);
	EXPECT(S1(SYS_close, fd), 0);

	EXPECT(S2(SYS_pipe2, pfd, 0), 0);
	EXPECT(S4(SYS_fallocate, pfd[1], 0, 0, 1), -ESPIPE);
	EXPECT(S1(SYS_close, pfd[0]), 0);
	EXPECT(S1(SYS_close, pfd[1]), 0);

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/f", O_RDWR | O_CREAT, 0600));
	EXPECT(S4(SYS_fallocate, fd, 0, 0, 4096), 0);
	EXPECT(fd_size(fd), 4096);
	EXPECT(S4(SYS_fallocate, fd, FALLOC_KEEP_SIZE_, 4096, 4096), 0);
	EXPECT(fd_size(fd), 4096);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/* An epoll instance has no read or write operation. */
int fd_epoll_has_no_read(void)
{
	char c = 0;
	long fd;

	OK(fd, S1(SYS_epoll_create1, 0));
	EXPECT(S3(SYS_read, fd, &c, 1), -EINVAL);
	EXPECT(S3(SYS_write, fd, &c, 1), -EINVAL);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* sock_read_iter() and sock_write_iter(): recv and send without address. */
int fd_udp_read_write(void)
{
	char c = 0;
	long fd;

	fd = S3(SYS_socket, AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	if (fd == -EAFNOSUPPORT || fd == -ENOSYS)
		return CONF_TCONF;
	EXPECT(fd >= 0, 1);
	EXPECT(S3(SYS_read, fd, &c, 1), -EAGAIN);
	EXPECT(S3(SYS_write, fd, &c, 1), -EDESTADDRREQ);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A new master in @fd, unlocked; its slave's path goes to @name. */
static int pty_master(long *fd, char name[32])
{
	int unlock = 0;
	unsigned int n;

	OK(*fd, S4(SYS_openat, AT_FDCWD, "/dev/ptmx", O_RDWR | O_NOCTTY, 0));
	EXPECT(S3(SYS_ioctl, *fd, TIOCGPTN, &n), 0);
	EXPECT(S3(SYS_ioctl, *fd, TIOCSPTLCK, &unlock), 0);
	rt_copy(name, "/dev/pts/", 9);
	if (n >= 10)
		name[9] = (char)('0' + n / 10 % 10);
	name[n >= 10 ? 10 : 9] = (char)('0' + n % 10);
	name[n >= 10 ? 11 : 10] = '\0';
	return 0;
}

/* Raw input on @fd that a read takes by @vmin bytes or @vtime tenths. */
static int pty_set_raw(long fd, int vmin, int vtime)
{
	struct termios t = {0};

	EXPECT(S3(SYS_ioctl, fd, TCGETS, &t), 0);
	t.c_lflag &= ~(unsigned int)(ICANON | ECHO | ISIG);
	t.c_oflag = 0;
	t.c_cc[VMIN] = (unsigned char)vmin;
	t.c_cc[VTIME] = (unsigned char)vtime;
	EXPECT(S3(SYS_ioctl, fd, TCSETS, &t), 0);
	return 0;
}

/* poll(2) of @fd right now. */
static long pty_events(long fd, short events)
{
	const struct timespec now = {0, 0};
	struct pollfd pfd = { .fd = (int)fd, .events = events };
	long n = S5(SYS_ppoll, &pfd, 1, &now, 0, 8);

	return n < 0 ? n : pfd.revents;
}

/* termios(3), noncanonical mode: the four cases of VMIN and VTIME. */
int fd_pty_vmin_vtime(void)
{
	char name[32];
	char buf[8];
	long master;
	long slave;

	EXPECT(pty_master(&master, name), 0);
	OK(slave, S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0));

	/* Neither: what there is, at once. */
	EXPECT(pty_set_raw(slave, 0, 0), 0);
	EXPECT(S3(SYS_read, slave, buf, 8), 0);
	EXPECT(S3(SYS_write, master, "ab", 2), 2);
	EXPECT(S3(SYS_read, slave, buf, 8), 2);

	/* VTIME alone: a wait with an end. */
	EXPECT(pty_set_raw(slave, 0, 1), 0);
	EXPECT(S3(SYS_read, slave, buf, 8), 0);

	/* VMIN alone: poll(2) counts bytes too. */
	EXPECT(pty_set_raw(slave, 3, 0), 0);
	EXPECT(S3(SYS_write, master, "ab", 2), 2);
	EXPECT(pty_events(slave, POLLIN), 0);
	EXPECT(S3(SYS_write, master, "c", 1), 1);
	EXPECT(pty_events(slave, POLLIN), POLLIN);
	EXPECT(S3(SYS_read, slave, buf, 8), 3);
	EXPECT(rt_memeq(buf, "abc", 3), 1);

	/* Both: the time runs from the last byte. */
	EXPECT(pty_set_raw(slave, 5, 1), 0);
	EXPECT(S3(SYS_write, master, "xy", 2), 2);
	EXPECT(S3(SYS_read, slave, buf, 8), 2);

	EXPECT(S1(SYS_close, slave), 0);
	EXPECT(S1(SYS_close, master), 0);
	return CONF_PASS;
}

/* Nobody reads the slave's output: it stops, and a flush lets it go on. */
int fd_pty_output_stops(void)
{
	static char block[512];
	char name[32];
	long master;
	long slave;
	long n;
	long total = 0;
	int queued;

	EXPECT(pty_master(&master, name), 0);
	OK(slave, S4(SYS_openat, AT_FDCWD, name,
		     O_RDWR | O_NOCTTY | O_NONBLOCK, 0));
	EXPECT(pty_set_raw(slave, 1, 0), 0);
	rt_fill(block, 'x', sizeof(block));
	while ((n = S3(SYS_write, slave, block, sizeof(block))) > 0 &&
	       total < 1 << 20)
		total += n;
	EXPECT(n, -EAGAIN);
	EXPECT(pty_events(slave, POLLOUT), 0);
	EXPECT(S3(SYS_ioctl, master, FIONREAD, &queued), 0);
	EXPECT(queued > 0, 1);
	EXPECT(S3(SYS_ioctl, master, TCFLSH, 9), -EINVAL);
	EXPECT(S3(SYS_ioctl, slave, TCFLSH, TCOFLUSH), 0);
	EXPECT(pty_events(slave, POLLOUT), POLLOUT);
	EXPECT(S3(SYS_write, slave, "y", 1), 1);
	EXPECT(S1(SYS_close, slave), 0);
	EXPECT(S1(SYS_close, master), 0);
	return CONF_PASS;
}

/* The slave's name lives as long as its master, and a locked one waits. */
int fd_pty_slave_name(void)
{
	char name[32];
	int lock = 1;
	long master;
	long slave;
	char c;

	EXPECT(pty_master(&master, name), 0);
	EXPECT(S3(SYS_ioctl, master, TIOCSPTLCK, &lock), 0);
	EXPECT(S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0), -EIO);
	lock = 0;
	EXPECT(S3(SYS_ioctl, master, TIOCSPTLCK, &lock), 0);
	OK(slave, S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0));
	EXPECT(S1(SYS_close, master), 0);
	EXPECT(S3(SYS_read, slave, &c, 1), 0);
	EXPECT(S3(SYS_write, slave, "x", 1), -EIO);
	EXPECT(pty_events(slave, POLLIN) & POLLHUP, POLLHUP);
	EXPECT(S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0), -ENOENT);
	EXPECT(S1(SYS_close, slave), 0);
	return CONF_PASS;
}

/* In a session of its own, which @name's terminal comes to control. */
static int ctty_session(long master, const char *name)
{
	int self = (int)S0(SYS_getpid);
	int pgrp = 0;
	long other;
	long slave;
	long tty;

	EXPECT(S0(SYS_setsid), self);
	EXPECT(S4(SYS_openat, AT_FDCWD, "/dev/tty", O_RDWR, 0), -ENXIO);
	OK(slave, S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0));
	EXPECT(S4(SYS_openat, AT_FDCWD, "/dev/tty", O_RDWR, 0), -ENXIO);
	EXPECT(S3(SYS_ioctl, slave, TIOCGPGRP, &pgrp), -ENOTTY);
	EXPECT(S3(SYS_ioctl, slave, TIOCSPGRP, &self), -ENOTTY);

	/* Without O_NOCTTY the open is enough. */
	OK(other, S4(SYS_openat, AT_FDCWD, name, O_RDWR, 0));
	OK(tty, S4(SYS_openat, AT_FDCWD, "/dev/tty", O_RDWR, 0));
	EXPECT(S3(SYS_ioctl, tty, TIOCGPGRP, &pgrp), 0);
	EXPECT(pgrp, self);
	EXPECT(S3(SYS_ioctl, tty, TIOCGSID, &pgrp), 0);
	EXPECT(pgrp, self);
	EXPECT(S3(SYS_ioctl, master, TIOCGPGRP, &pgrp), 0);
	EXPECT(pgrp, self);
	EXPECT(S3(SYS_ioctl, slave, TIOCSCTTY, 0), 0);

	/* Only a group of this session goes to the foreground. */
	pgrp = -1;
	EXPECT(S3(SYS_ioctl, tty, TIOCSPGRP, &pgrp), -EINVAL);
	pgrp = 0x3ffffff;
	EXPECT(S3(SYS_ioctl, tty, TIOCSPGRP, &pgrp), -ESRCH);
	pgrp = (int)S1(SYS_getpgid, S0(SYS_getppid));
	EXPECT(S3(SYS_ioctl, tty, TIOCSPGRP, &pgrp), -EPERM);
	return 0;
}

/* tty_ioctl(4): who may take a terminal, and whose signals it sends. */
int fd_pty_controlling(void)
{
	char name[32];
	int status = 0;
	int pgrp = -1;
	long master;
	long keep;
	long pid;

	EXPECT(pty_master(&master, name), 0);
	OK(keep, S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0));
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(ctty_session(master, name) ? 1 : 0);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	EXPECT(status, 0);
	/* The leader is gone, and the terminal is nobody's again. */
	EXPECT(S3(SYS_ioctl, master, TIOCGPGRP, &pgrp), 0);
	EXPECT(pgrp, 0);
	EXPECT(S1(SYS_close, keep), 0);
	EXPECT(S1(SYS_close, master), 0);
	return CONF_PASS;
}

/* A session whose terminal goes away gets SIGHUP. */
int fd_pty_master_close_hangs_up(void)
{
	char name[32];
	int ready[2];
	int status = 0;
	long master;
	long pid;
	char c;

	EXPECT(pty_master(&master, name), 0);
	EXPECT(S2(SYS_pipe2, ready, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S1(SYS_close, master);
		if (S0(SYS_setsid) < 0 ||
		    S4(SYS_openat, AT_FDCWD, name, O_RDWR, 0) < 0)
			rt_exit(1);
		S3(SYS_write, ready[1], "r", 1);
		for (;;)
			rt_sleep_ms(1000);
	}
	EXPECT(S1(SYS_close, ready[1]), 0);
	EXPECT(S3(SYS_read, ready[0], &c, 1), 1);
	EXPECT(S1(SYS_close, master), 0);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	EXPECT(status & 0x7f, SIGHUP);
	EXPECT(S1(SYS_close, ready[0]), 0);
	return CONF_PASS;
}

/* The master hangs up when the last of two slave opens is closed. */
int fd_pty_slave_hangup(void)
{
	const struct timespec now = {0, 0};
	struct pollfd pfd;
	char name[32] = "/dev/pts/";
	int unlock = 0;
	unsigned int n;
	long master;
	long a;
	long b;
	char c;

	OK(master, S4(SYS_openat, AT_FDCWD, "/dev/ptmx", O_RDWR | O_NOCTTY, 0));
	EXPECT(S3(SYS_ioctl, master, TIOCGPTN, &n), 0);
	EXPECT(S3(SYS_ioctl, master, TIOCSPTLCK, &unlock), 0);
	if (n >= 10)
		name[9] = (char)('0' + n / 10 % 10);
	name[n >= 10 ? 10 : 9] = (char)('0' + n % 10);
	OK(a, S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0));
	OK(b, S4(SYS_openat, AT_FDCWD, name, O_RDWR | O_NOCTTY, 0));
	pfd.fd = (int)master;
	pfd.events = POLLIN;
	EXPECT(S1(SYS_close, a), 0);
	pfd.revents = 0;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &now, 0, 8), 0);
	EXPECT(S1(SYS_close, b), 0);
	EXPECT(S5(SYS_ppoll, &pfd, 1, &now, 0, 8), 1);
	EXPECT(pfd.revents & POLLHUP, POLLHUP);
	EXPECT(S3(SYS_read, master, &c, 1), -EIO);
	EXPECT(S1(SYS_close, master), 0);
	return CONF_PASS;
}

/*
 * The HCI node takes addresses from the caller: one it may not write is
 * EFAULT, and what it answers goes where it was asked.
 */
int fs_dev_hci_user_addresses(void)
{
	int count = -1;
	char text[128];
	char byte;
	long fd;
	long n;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/bluetooth/hci0", O_RDWR, 0);
	if (fd == -ENOENT || fd == -ENXIO || fd == -ENOSYS)
		return CONF_TCONF;
	EXPECT(fd >= 0, 1);
	EXPECT(S3(SYS_ioctl, fd, 0x1005, &count), 0);
	EXPECT(count, 0);
	EXPECT(S3(SYS_ioctl, fd, 0x1005, -4096L), -EFAULT);
	EXPECT(S3(SYS_ioctl, fd, 0x1002, 8), -EFAULT);
	EXPECT(S3(SYS_ioctl, fd, 0x1fff, 0), -ENOTTY);
	OK(n, S3(SYS_read, fd, text, sizeof(text)));
	EXPECT(n > 0, 1);
	EXPECT(S3(SYS_read, fd, &byte, 1), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Owner of @path itself (no symlink followed), as "uid:gid" packed. */
static long lowner(const char *path)
{
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return -1;
	return (long)st.st_uid << 16 | st.st_gid;
}

/* Owner of what @path names, symlinks followed. */
static long owner(const char *path)
{
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0)
		return -1;
	return (long)st.st_uid << 16 | st.st_gid;
}

/*
 * fchownat(AT_SYMLINK_NOFOLLOW) changes the owner of a symlink itself and
 * leaves its target alone; without the flag the target changes.
 */
int fs_fchownat_nofollow(void)
{
	long fd;

	(void)S3(SYS_unlinkat, AT_FDCWD, "lcl", 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "lcf", O_CREAT | O_WRONLY, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "lcf", AT_FDCWD, "lcl"), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "lcf", 0, 0, 0), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "lcl", 7, 8, AT_SYMLINK_NOFOLLOW), 0);
	EXPECT(lowner("lcl"), 7L << 16 | 8);
	EXPECT(owner("lcl"), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "lcl", 3, 4, 0), 0);
	EXPECT(owner("lcf"), 3L << 16 | 4);
	EXPECT(lowner("lcl"), 7L << 16 | 8);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "lcl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "lcf", 0), 0);
	return CONF_PASS;
}

/*
 * lchown(2), x86_64 only (the generic table has fchownat alone): the
 * owner of a symlink itself. apt chowns its downloads with it.
 */
int fs_lchown(void)
{
#ifdef SYS_lchown
	long fd;

	(void)S3(SYS_unlinkat, AT_FDCWD, "lcl", 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "lcf", O_CREAT | O_WRONLY, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "lcf", AT_FDCWD, "lcl"), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "lcf", 0, 0, 0), 0);
	EXPECT(S3(SYS_lchown, "lcl", 5, 6), 0);
	EXPECT(lowner("lcl"), 5L << 16 | 6);
	EXPECT(owner("lcl"), 0);
	/* -1 keeps a field; a plain file changes as with chown. */
	EXPECT(S3(SYS_lchown, "lcf", -1, 9), 0);
	EXPECT(owner("lcf"), 9);
	EXPECT_ERR(S3(SYS_lchown, "nosuch", 1, 1), ENOENT);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "lcl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "lcf", 0), 0);
	return CONF_PASS;
#else
	return CONF_TCONF;
#endif
}

/* chmod(2) and fchmodat(2) change the target of a symlink, as on Linux. */
int fs_chmod_follows_symlink(void)
{
	struct stat st;
	long fd;

	(void)S3(SYS_unlinkat, AT_FDCWD, "cml", 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "cmf", O_CREAT | O_WRONLY, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "cmf", AT_FDCWD, "cml"), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "cml", 0600), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "cmf", &st, 0), 0);
	EXPECT(st.st_mode & 07777, 0600);
#ifdef SYS_chmod
	EXPECT(S2(SYS_chmod, "cml", 0640), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "cmf", &st, 0), 0);
	EXPECT(st.st_mode & 07777, 0640);
#endif
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "cml", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "cmf", 0), 0);
	return CONF_PASS;
}

/*
 * open(2) on a 64-bit kernel always sets O_LARGEFILE, which F_GETFL then
 * reports (Linux force_o_largefile()); O_PATH keeps it out, and a pipe
 * never had it.
 */
int fs_open_reports_largefile(void)
{
	long fd, pfd;
	int p[2];

	OK(fd, S4(SYS_openat, AT_FDCWD, "/", O_RDONLY | O_DIRECTORY, 0));
	CHECK(S2(SYS_fcntl, fd, F_GETFL) & O_LARGEFILE);
	OK(pfd, S4(SYS_openat, AT_FDCWD, "/", O_PATH, 0));
	CHECK(!(S2(SYS_fcntl, pfd, F_GETFL) & O_LARGEFILE));
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	CHECK(!(S2(SYS_fcntl, p[0], F_GETFL) & O_LARGEFILE));
	EXPECT(S3(SYS_fcntl, fd, F_SETFL, O_NONBLOCK), 0);
	CHECK(S2(SYS_fcntl, fd, F_GETFL) & O_LARGEFILE);
	S1(SYS_close, p[0]);
	S1(SYS_close, p[1]);
	S1(SYS_close, pfd);
	S1(SYS_close, fd);
	return CONF_PASS;
}

/*
 * O_PATH names a file without opening it (Linux do_o_path()): a directory
 * opens without O_DIRECTORY and, with O_NOFOLLOW, a symlink opens itself,
 * which fstat(2) describes and readlinkat(fd, "") reads. Without O_PATH,
 * O_NOFOLLOW on a symlink stays ELOOP.
 */
int fs_opath_names_symlink(void)
{
	struct stat st;
	char buf[32];
	long dfd, fd;

	(void)S3(SYS_unlinkat, AT_FDCWD, "opl", 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "opd", AT_REMOVEDIR);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "opd", 0755), 0);
	EXPECT(S3(SYS_symlinkat, "opd", AT_FDCWD, "opl"), 0);
	OK(dfd, S4(SYS_openat, AT_FDCWD, "opd", O_PATH, 0));
	EXPECT(S2(SYS_fstat, dfd, &st), 0);
	CHECK(S_ISDIR(st.st_mode));
	OK(fd, S4(SYS_openat, AT_FDCWD, "opl", O_PATH | O_NOFOLLOW, 0));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(S4(SYS_readlinkat, fd, "", buf, sizeof(buf)), 3);
	CHECK(rt_memeq(buf, "opd", 3));
	/* A file that is not a link has no target to read. */
	EXPECT_ERR(S4(SYS_readlinkat, dfd, "", buf, sizeof(buf)), ENOENT);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "opl", O_RDONLY | O_NOFOLLOW, 0), ELOOP);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, dfd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "opl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "opd", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/*
 * symlinkat(2) with a directory descriptor makes the link in that
 * directory (Linux do_symlinkat()): a bad descriptor is EBADF, a file's
 * ENOTDIR, an existing name EEXIST.
 */
int fs_symlinkat_dirfd(void)
{
	struct stat st;
	char buf[32];
	long dfd, fd;

	(void)S3(SYS_unlinkat, AT_FDCWD, "sld/l", 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "sld/f", 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "sld", AT_REMOVEDIR);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "sld", 0755), 0);
	OK(dfd, S4(SYS_openat, AT_FDCWD, "sld", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S3(SYS_symlinkat, "target", dfd, "l"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "sld/l", &st, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(S4(SYS_readlinkat, dfd, "l", buf, sizeof(buf)), 6);
	CHECK(rt_memeq(buf, "target", 6));
	EXPECT_ERR(S3(SYS_symlinkat, "other", dfd, "l"), EEXIST);
	EXPECT_ERR(S3(SYS_symlinkat, "t", 9999, "x"), EBADF);
	OK(fd, S4(SYS_openat, dfd, "f", O_CREAT | O_WRONLY, 0644));
	EXPECT_ERR(S3(SYS_symlinkat, "t", fd, "x"), ENOTDIR);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, dfd, "l", 0), 0);
	EXPECT(S3(SYS_unlinkat, dfd, "f", 0), 0);
	EXPECT(S1(SYS_close, dfd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "sld", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* The mtime of @path, -1 on error. */
static long mtime_of(const char *path)
{
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0)
		return -1;
	return (long)st.st_mtim.tv_sec;
}

/*
 * utimensat(2) follows a symlink at the end of the path, /proc/self/fd/N
 * among them, and with AT_EMPTY_PATH and "" changes the file of dirfd,
 * an O_PATH one too (Linux do_utimes()), as systemd's touch_file() and
 * futimens_opath() do it.
 */
int fs_utimensat_follows_and_empty_path(void)
{
	struct timespec ts[2] = { { 1000, 0 }, { 2000, 0 } };
	char proc[64];
	struct stat st;
	long fd;

	if (S4(SYS_newfstatat, AT_FDCWD, "/proc/self", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	}
	(void)S3(SYS_unlinkat, AT_FDCWD, "utl", 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "utf", O_CREAT | O_WRONLY, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "utf", AT_FDCWD, "utl"), 0);
	EXPECT(S4(SYS_utimensat, AT_FDCWD, "utl", ts, 0), 0);
	EXPECT(mtime_of("utf"), 2000);
	OK(fd, S4(SYS_openat, AT_FDCWD, "utf", O_PATH, 0));
	ts[1].tv_sec = 3000;
	EXPECT(S4(SYS_utimensat, fd, "", ts, AT_EMPTY_PATH), 0);
	EXPECT(mtime_of("utf"), 3000);
	ts[1].tv_sec = 4000;
	EXPECT(S4(SYS_utimensat, AT_FDCWD, self_fd_path(proc, sizeof(proc), fd), ts, 0), 0);
	EXPECT(mtime_of("utf"), 4000);
	/* Without AT_EMPTY_PATH an empty name is no file. */
	EXPECT_ERR(S4(SYS_utimensat, fd, "", ts, 0), ENOENT);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "utl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "utf", 0), 0);
	return CONF_PASS;
}

/*
 * FIONBIO, FIOASYNC, FIOCLEX and FIONCLEX mean the same on every file
 * (Linux do_vfs_ioctl()): Python's socket.settimeout() and Java set
 * O_NONBLOCK with FIONBIO, and IR0 answered ENOTTY on a socket.
 */
int fs_ioctl_generic_flags(void)
{
	int fds[2];
	int on = 1, off = 0;
	char c;
	long s;
	int i;

	s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	CHECK(s >= 0);
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	for (i = 0; i < 2; i++)
	{
		long fd = i ? fds[0] : s;

		EXPECT(S3(SYS_ioctl, fd, FIONBIO, &on), 0);
		CHECK(S3(SYS_fcntl, fd, F_GETFL, 0) & O_NONBLOCK);
		EXPECT_ERR(S3(SYS_read, fd, &c, 1), EAGAIN);
		EXPECT(S3(SYS_ioctl, fd, FIONBIO, &off), 0);
		CHECK(!(S3(SYS_fcntl, fd, F_GETFL, 0) & O_NONBLOCK));
		EXPECT(S3(SYS_ioctl, fd, FIOASYNC, &on), 0);
		CHECK(S3(SYS_fcntl, fd, F_GETFL, 0) & O_ASYNC);
		EXPECT(S3(SYS_ioctl, fd, FIOASYNC, &off), 0);
		EXPECT(S3(SYS_ioctl, fd, FIOCLEX, 0), 0);
		EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), FD_CLOEXEC);
		EXPECT(S3(SYS_ioctl, fd, FIONCLEX, 0), 0);
		EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), 0);
	}
	EXPECT_ERR(S3(SYS_ioctl, s, FIONBIO, (void *)1), EFAULT);
	S1(SYS_close, s);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	return CONF_PASS;
}

/*
 * The entries of @dir whose d_ino is not the st_ino of lstat(2), or -errno.
 * Skipped: a mount point (d_ino is that of the directory below) and an entry
 * that went meanwhile.
 */
static long ino_mismatches(const char *dir)
{
	static char buf[4096];
	struct stat top;
	struct stat st;
	long fd = S4(SYS_openat, AT_FDCWD, dir, O_RDONLY | O_DIRECTORY, 0);
	long bad = 0;
	long seen = 0;
	long n;

	if (fd < 0)
		return fd;
	if (S4(SYS_newfstatat, fd, "", &top, AT_EMPTY_PATH) != 0)
		return -EIO;
	while ((n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		for (long off = 0; off < n; off += *(unsigned short *)(buf + off + 16))
		{
			const char *name = buf + off + 19;

			if (name[0] == '.' ||
			    S4(SYS_newfstatat, fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
			    st.st_dev != top.st_dev)
				continue;
			seen++;
			bad += *(unsigned long *)(buf + off) != (unsigned long)st.st_ino;
		}
	}
	S1(SYS_close, fd);
	return seen ? bad : -ENOENT;
}

/* getdents64(2): d_ino is the st_ino of the entry, in every filesystem. */
int dir_d_ino(void)
{
	long fd;

	EXPECT(ino_mismatches("/proc"), 0);
	EXPECT(ino_mismatches("/proc/self"), 0);
	EXPECT(ino_mismatches("/proc/sys/kernel"), 0);
	EXPECT(ino_mismatches("/sys"), 0);
	EXPECT(ino_mismatches("/sys/class/net/lo"), 0);
	EXPECT(ino_mismatches("/dev"), 0);
	EXPECT(ino_mismatches("/"), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	OK(fd, conf_creat("d/f", hello));
	S1(SYS_close, fd);
	EXPECT(S5(SYS_linkat, AT_FDCWD, "d/f", AT_FDCWD, "d/g", 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d/h", 0755), 0);
	EXPECT(ino_mismatches("d"), 0);
	return CONF_PASS;
}

/* path_resolution(7): a link gives no way into a directory one may not search. */
int fs_stat_link_needs_search(void)
{
	struct stat st;
	int status = 0;
	long pid;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "shut", 0700), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "shut/f", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "shut/f", AT_FDCWD, "way"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "way", &st, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		long ret;

		if (S3(SYS_setresuid, 1000, 1000, 1000) != 0)
			rt_exit(1);
		if (S4(SYS_newfstatat, AT_FDCWD, "way", &st, AT_SYMLINK_NOFOLLOW) != 0)
			rt_exit(2);
		ret = S4(SYS_newfstatat, AT_FDCWD, "way", &st, 0);
		rt_exit(ret == -EACCES ? 0 : 3);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* A mount point is in use, and "." and ".." are no names (Linux do_rmdir()). */
int fs_rmdir_what_is_no_name(void)
{
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d/e", 0755), 0);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "d/e/.", AT_REMOVEDIR), EINVAL);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "d/e/..", AT_REMOVEDIR), ENOTEMPTY);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "/", AT_REMOVEDIR), EBUSY);
	EXPECT_ERR(S3(SYS_mkdirat, AT_FDCWD, "d/e/.", 0755), EEXIST);
	EXPECT_ERR(S4(SYS_mknodat, AT_FDCWD, "d/f/", S_IFREG | 0644, 0), ENOENT);
	if (S5(SYS_mount, "none", "d/e", "tmpfs", 0, 0) == 0)
	{
		EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "d/e", AT_REMOVEDIR), EBUSY);
		EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, "d/e", AT_FDCWD, "d/g"), EBUSY);
		EXPECT(S2(SYS_umount2, "d/e", 0), 0);
	}
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d/e/", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "d", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/*
 * rename(2) over an open file, in one directory and from another, and over an
 * empty directory, in the directory "t": what was there keeps its data for
 * who has it open and then goes, and "t" loses the link of the directory.
 */
static int rename_replaces_in(int links)
{
	struct stat before;
	struct stat st;
	char buf[8];
	long old;
	long fd;
	int i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/qd", 0755), 0);
	for (i = 0; i < 2; i++)
	{
		const char *from = i ? "t/qd/a" : "t/qa";

		OK(fd, conf_creat(from, "new"));
		OK(old, conf_creat("t/qb", "old"));
		EXPECT(S4(SYS_renameat, AT_FDCWD, from, AT_FDCWD, "t/qb"), 0);
		EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, from, &st, 0), ENOENT);
		CHECK(fat_holds("t/qb", "new", 3));
		EXPECT(S4(SYS_pread64, old, buf, sizeof(buf), 0), 3);
		CHECK(rt_memeq(buf, "old", 3));
		EXPECT(S2(SYS_fstat, old, &st), 0);
		EXPECT(st.st_nlink, 0);
		/* Still the same open file, under its new name. */
		EXPECT(S4(SYS_pwrite64, fd, "NEW", 3, 0), 3);
		EXPECT(S1(SYS_close, old), 0);
		CHECK(fat_holds("t/qb", "NEW", 3));
		EXPECT(S1(SYS_close, fd), 0);
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/qb", 0), 0);
	}
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/qe", 0755), 0);
	EXPECT(S1(SYS_close, conf_creat("t/qd/f", "in")), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t", &before, 0), 0);
	EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, "t/qe", AT_FDCWD, "t/qd"), ENOTEMPTY);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/qd", AT_FDCWD, "t/qe"), 0);
	CHECK(fat_holds("t/qe/f", "in", 2));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t", &st, 0), 0);
	if (links)
		EXPECT(st.st_nlink, before.st_nlink - 1);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/qe/f", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/qe", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* On the root, tmpfs, and the ext2 and FAT disks when they are there. */
int fs_rename_replaces(void)
{
	int r;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	r = rename_replaces_in(1);
	if (r != CONF_PASS)
		return r;
	if (S5(SYS_mount, "none", "t", "tmpfs", 0, 0) == 0)
	{
		r = rename_replaces_in(1);
		if (r != CONF_PASS)
			return r;
		EXPECT(S2(SYS_umount2, "t", 0), 0);
	}
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t", AT_REMOVEDIR), 0);
	if (conf_mount_scratch(ext2_scratch, "ext2", "ext2") == 0)
	{
		r = rename_replaces_in(1);
		if (r != CONF_PASS)
			return r;
		EXPECT(S2(SYS_umount2, "t", 0), 0);
	}
	(void)S3(SYS_unlinkat, AT_FDCWD, "t", AT_REMOVEDIR);
	if (conf_mount_scratch(fat_scratch, "fat16", "vfat") == 0)
	{
		r = rename_replaces_in(0);
		if (r != CONF_PASS)
			return r;
		EXPECT(S2(SYS_umount2, "t", 0), 0);
	}
	return CONF_PASS;
}

/* The name of the current directory ends with @want. */
static int cwd_ends(const char *want)
{
	char cwd[256];
	long n = S2(SYS_getcwd, cwd, sizeof(cwd));
	long len = (long)rt_strlen(want);

	return n > len && rt_streq(cwd + n - 1 - len, want);
}

/* A name longer than any kept inside a dentry, and one that MINIX takes. */
#define CWD_LONG "a-name-that-is-longer-than-forty-characters-for-sure"
#define CWD_SHORT "of-the-root"
#define RENAME_CWD_IN(name) \
	rename_cwd_in("a/" name, "b/moved/" name, "b/moved/" name "/sub")

static int rename_cwd_in(const char *in_a, const char *moved, const char *sub)
{
	char home[256];
	struct stat st;
	long fd;

	OK(fd, S2(SYS_getcwd, home, sizeof(home)));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/a", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/b", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/a/in", 0755), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_chdir, "t/a/in"), 0);
	/* The directory itself. */
	EXPECT(S4(SYS_renameat, fd, "a/in", fd, in_a), 0);
	CHECK(cwd_ends(in_a));
	/* One above it, to another parent. */
	EXPECT(S4(SYS_renameat, fd, "a", fd, "b/moved"), 0);
	CHECK(cwd_ends(moved));
	/* Relative names go on from there. */
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "sub", 0755), 0);
	EXPECT(S4(SYS_newfstatat, fd, sub, &st, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "../../../b", &st, 0), 0);
	EXPECT(S4(SYS_newfstatat, fd, "a", &st, 0), -ENOENT);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "sub", AT_REMOVEDIR), 0);
	EXPECT(S4(SYS_renameat, fd, moved, fd, "short"), 0);
	CHECK(cwd_ends("/t/short"));
	EXPECT(S1(SYS_chdir, home), 0);
	EXPECT(S3(SYS_unlinkat, fd, "short", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, fd, "b/moved", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, fd, "b", AT_REMOVEDIR), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * The current directory of a process, or one above it, is renamed: getcwd(2)
 * gives the new name and relative names still work. On the root and tmpfs.
 */
int fs_rename_cwd(void)
{
	int r;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	r = RENAME_CWD_IN(CWD_SHORT);
	if (r == CONF_PASS && S5(SYS_mount, "none", "t", "tmpfs", 0, 0) == 0)
	{
		r = RENAME_CWD_IN(CWD_LONG);
		if (r == CONF_PASS)
			EXPECT(S2(SYS_umount2, "t", 0), 0);
	}
	if (r == CONF_PASS)
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t", AT_REMOVEDIR), 0);
	return r;
}
