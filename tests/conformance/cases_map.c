/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_map.c
 * Description: Conformance cases of mappings whose pages come when touched:
 *              files, shared memory and System V segments.
 */

#include "conf.h"

#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>

#define WAIT_MS 5000L
#define PG RT_PAGE
#define RW (PROT_READ | PROT_WRITE)
#define BIG (64L << 20)
#define MANY_SEGS 20
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

/* How a child ends that reads, or writes, the byte at @addr. */
static long child_touch(volatile char *addr, int write)
{
	int status = 0;
	long pid = rt_fork();

	if (pid == 0)
	{
		if (write)
			*addr = 1;
		else
			(void)*addr;
		rt_exit(0);
	}
	if (pid < 0 || conf_child_status(pid, &status, WAIT_MS) != pid)
		return -1;
	return RT_SIGNALED(status) ? RT_TERMSIG(status) : 0;
}

static long map_shared(long fd, long len)
{
	return S6(SYS_mmap, 0, len, RW, MAP_SHARED, fd, 0);
}

/* A large object takes memory, and time, only for what is touched. */
int map_memfd_large(void)
{
	volatile char *p;
	char c = 0;
	long fd;
	long a;

	OK(fd, S2(SYS_memfd_create, "big", 0));
	EXPECT(S2(SYS_ftruncate, fd, BIG), 0);
	OK(a, map_shared(fd, BIG));
	p = (volatile char *)a;
	CHECK(p[BIG / 2] == 0);
	p[BIG - 1] = 'z';
	EXPECT(S4(SYS_pread64, fd, &c, 1, BIG - 1), 1);
	CHECK(c == 'z');
	EXPECT(S4(SYS_pwrite64, fd, "w", 1, 5 * PG), 1);
	CHECK(p[5 * PG] == 'w');
	EXPECT(S2(SYS_munmap, a, BIG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Pages a truncation drops are SIGBUS in mappings that had them. */
static int truncated_map(long fd)
{
	volatile char *p;
	long a;

	EXPECT(S2(SYS_ftruncate, fd, 2 * PG), 0);
	OK(a, map_shared(fd, 2 * PG));
	p = (volatile char *)a;
	p[0] = 'a';
	p[PG] = 'b';
	EXPECT(S2(SYS_ftruncate, fd, PG), 0);
	EXPECT(child_touch(p + PG, 0), SIGBUS);
	CHECK(p[0] == 'a');
	EXPECT(S2(SYS_ftruncate, fd, 2 * PG), 0);
	CHECK(p[PG] == 0);
	EXPECT(S2(SYS_munmap, a, 2 * PG), 0);
	return CONF_PASS;
}

int map_truncate_sigbus(void)
{
	long fd;

	OK(fd, S2(SYS_memfd_create, "t", 0));
	if (truncated_map(fd) != CONF_PASS)
		return CONF_FAIL;
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, conf_creat("f", "x"));
	if (truncated_map(fd) != CONF_PASS)
		return CONF_FAIL;
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The length of the file counts when a page is touched, not at mmap(2). */
int map_past_eof(void)
{
	volatile char *p;
	long fd;
	long a;

	OK(fd, conf_creat("f", "data"));
	OK(a, map_shared(fd, 3 * PG));
	p = (volatile char *)a;
	CHECK(p[0] == 'd' && p[PG - 1] == 0);
	EXPECT(child_touch(p + 2 * PG, 0), SIGBUS);
	EXPECT(S4(SYS_pwrite64, fd, "late", 4, 2 * PG), 4);
	CHECK(p[2 * PG] == 'l' && p[PG] == 0);
	EXPECT(S2(SYS_munmap, a, 3 * PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Parent and child meet on a page neither had touched before fork(2). */
int map_shared_anon_after_fork(void)
{
	int status = 0;
	volatile int *p;
	long pid;
	long a;

	OK(a, S6(SYS_mmap, 0, BIG, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	p = (volatile int *)(a + BIG / 2);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		/* Waits on a page that is not there yet either. */
		while (*p == 0)
			(void)S6(SYS_futex, p, FUTEX_WAIT, 0, 0, 0, 0);
		p[1] = 7;
		rt_exit(0);
	}
	rt_sleep_ms(50);
	*p = 1;
	EXPECT(S6(SYS_futex, p, FUTEX_WAKE, 1, 0, 0, 0), 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	CHECK(p[1] == 7);
	EXPECT(S2(SYS_munmap, a, BIG), 0);
	return CONF_PASS;
}

/* System calls take buffers in file pages nobody has touched. */
int map_untouched_buffers(void)
{
	char back[8];
	long in;
	long out;
	long src;
	long dst;

	OK(in, conf_creat("in", "contents"));
	OK(out, conf_creat("out", "........"));
	OK(src, S6(SYS_mmap, 0, PG, PROT_READ, MAP_PRIVATE, in, 0));
	EXPECT(S4(SYS_pwrite64, out, src, 8, 0), 8);
	EXPECT(S4(SYS_pread64, out, back, 8, 0), 8);
	CHECK(rt_memeq(back, "contents", 8));

	OK(dst, map_shared(out, PG));
	EXPECT(S4(SYS_pwrite64, in, "replaced", 8, 0), 8);
	EXPECT(S4(SYS_pread64, in, dst, 8, 0), 8);
	EXPECT(S4(SYS_pread64, out, back, 8, 0), 8);
	CHECK(rt_memeq(back, "replaced", 8));
	EXPECT_ERR(S4(SYS_pread64, in, src, 8, 0), EFAULT);
	EXPECT(S2(SYS_munmap, src, PG), 0);
	EXPECT(S2(SYS_munmap, dst, PG), 0);
	EXPECT(S1(SYS_close, in), 0);
	EXPECT(S1(SYS_close, out), 0);
	return CONF_PASS;
}

int map_fixed_noreplace(void)
{
	long a;

	OK(a, S6(SYS_mmap, 0, 2 * PG, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	EXPECT(S2(SYS_munmap, a + PG, PG), 0);
	EXPECT_ERR(S6(SYS_mmap, a, PG, RW, MAP_PRIVATE | MAP_ANONYMOUS |
		      MAP_FIXED_NOREPLACE, -1, 0), EEXIST);
	EXPECT(S6(SYS_mmap, a + PG, PG, RW, MAP_PRIVATE | MAP_ANONYMOUS |
		  MAP_FIXED_NOREPLACE, -1, 0), a + PG);
	EXPECT(S2(SYS_munmap, a, 2 * PG), 0);
	return CONF_PASS;
}

/* An O_APPEND file may be mapped shared and writable. */
int map_shared_append_fd(void)
{
	char c = 0;
	long fd;
	long a;

	OK(fd, conf_creat("f", "data"));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_RDWR | O_APPEND, 0));
	OK(a, map_shared(fd, PG));
	*(volatile char *)a = 'D';
	EXPECT(S3(SYS_msync, a, PG, MS_SYNC), 0);
	EXPECT(S4(SYS_pread64, fd, &c, 1, 0), 1);
	CHECK(c == 'D');
	EXPECT(S2(SYS_munmap, a, PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

static long shm_stat(long id, struct shmid_ds *ds)
{
	return S3(SYS_shmctl, id, IPC_STAT, ds);
}

int shm_many_segments(void)
{
	long id[MANY_SEGS];
	long at[MANY_SEGS];
	long again;
	int i;

	for (i = 0; i < MANY_SEGS; i++)
	{
		OK(id[i], S3(SYS_shmget, IPC_PRIVATE, 8L << 20, IPC_CREAT | 0600));
		OK(at[i], S3(SYS_shmat, id[i], 0, 0));
		EXPECT(S3(SYS_shmctl, id[i], IPC_RMID, 0), 0);
		*(volatile int *)(at[i] + (7L << 20)) = i + 1;
	}
	OK(again, S3(SYS_shmat, id[3], 0, 0));
	CHECK(*(volatile int *)(again + (7L << 20)) == 4);
	EXPECT(S1(SYS_shmdt, again), 0);
	for (i = 0; i < MANY_SEGS; i++)
	{
		CHECK(*(volatile int *)(at[i] + (7L << 20)) == i + 1);
		EXPECT(S1(SYS_shmdt, at[i]), 0);
		EXPECT_ERR(S3(SYS_shmat, id[i], 0, 0), EINVAL);
	}
	EXPECT_ERR(S1(SYS_shmdt, at[0]), EINVAL);
	return CONF_PASS;
}

int shm_chosen_address(void)
{
	long hole;
	long id;
	long at;

	OK(hole, S6(SYS_mmap, 0, 4 * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
		    -1, 0));
	OK(id, S3(SYS_shmget, IPC_PRIVATE, 2 * PG, IPC_CREAT | 0600));
	EXPECT_ERR(S3(SYS_shmat, id, hole, 0), EINVAL);
	EXPECT(S3(SYS_shmat, id, hole, SHM_REMAP), hole);
	EXPECT(S1(SYS_shmdt, hole), 0);
	EXPECT_ERR(S3(SYS_shmat, id, hole + 8, 0), EINVAL);
	OK(at, S3(SYS_shmat, id, hole + 8, SHM_RND));
	EXPECT(at, hole);
	*(volatile char *)at = 'x';
	EXPECT(S3(SYS_mprotect, at, PG, PROT_READ), 0);
	EXPECT(S1(SYS_shmdt, at), 0);
	EXPECT(child_touch((volatile char *)at + PG, 0), SIGSEGV);

	OK(at, S3(SYS_shmat, id, 0, SHM_RDONLY));
	CHECK(*(volatile char *)at == 'x');
	EXPECT(child_touch((volatile char *)at, 1), SIGSEGV);
	EXPECT_ERR(S3(SYS_mprotect, at, PG, RW), EACCES);
	EXPECT(S1(SYS_shmdt, at), 0);
	EXPECT(S3(SYS_shmctl, id, IPC_RMID, 0), 0);
	EXPECT(S2(SYS_munmap, hole, 4 * PG), 0);
	return CONF_PASS;
}

int shm_stat_counts(void)
{
	struct shmid_ds ds;
	int status = 0;
	long pid;
	long id;
	long at;

	OK(id, S3(SYS_shmget, IPC_PRIVATE, 100, IPC_CREAT | 0640));
	EXPECT(shm_stat(id, &ds), 0);
	CHECK(ds.shm_segsz == 100 && ds.shm_nattch == 0);
	CHECK((ds.shm_perm.mode & 0777) == 0640 && ds.shm_cpid == S0(SYS_getpid));
	CHECK(ds.shm_atime == 0 && ds.shm_ctime != 0 && ds.shm_lpid == 0);
	OK(at, S3(SYS_shmat, id, 0, 0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (shm_stat(id, &ds) != 0 || ds.shm_nattch != 2)
			rt_exit(1);
		rt_exit(S1(SYS_shmdt, at) == 0 ? 0 : 2);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(shm_stat(id, &ds), 0);
	CHECK(ds.shm_nattch == 1 && ds.shm_lpid == pid && ds.shm_dtime != 0);

	ds.shm_perm.mode = 0600;
	EXPECT(S3(SYS_shmctl, id, IPC_SET, &ds), 0);
	EXPECT(S3(SYS_shmctl, id, IPC_RMID, 0), 0);
	EXPECT(shm_stat(id, &ds), 0);
	CHECK(ds.shm_perm.mode == (0600 | 01000) && ds.shm_perm.__key == 0);
	EXPECT(S1(SYS_shmdt, at), 0);
	EXPECT_ERR(shm_stat(id, &ds), EINVAL);
	return CONF_PASS;
}

int shm_get_by_key(void)
{
	const long key = 0x49523043;
	long id;

	OK(id, S3(SYS_shmget, key, PG, IPC_CREAT | IPC_EXCL | 0600));
	EXPECT(S3(SYS_shmget, key, 0, 0), id);
	EXPECT_ERR(S3(SYS_shmget, key, PG, IPC_CREAT | IPC_EXCL), EEXIST);
	EXPECT_ERR(S3(SYS_shmget, key, 2 * PG, 0), EINVAL);
	EXPECT(S3(SYS_shmctl, id, IPC_RMID, 0), 0);
	EXPECT_ERR(S3(SYS_shmget, key, PG, 0), ENOENT);
	EXPECT_ERR(S3(SYS_shmget, IPC_PRIVATE, 0, IPC_CREAT), EINVAL);
	EXPECT_ERR(S3(SYS_shmctl, id, 99, 0), EINVAL);
	return CONF_PASS;
}

/*
 * Address space munmap(2) gave back is used again: a program may map and
 * unmap far more than it has over time.
 */
int map_holes_are_reused(void)
{
	long step = 1L << 30;
	long len = 64L << 20;
	long a;
	long i;

	/* Twice the whole user address space of the smallest ISA. */
	for (i = 0; i < 4 * step / len; i++)
	{
		OK(a, S6(SYS_mmap, 0, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
			 -1, 0));
		EXPECT(S2(SYS_munmap, a, len), 0);
	}
	return CONF_PASS;
}

/* The program itself is a mapping of its file: read, unmap, protect it. */
static int own_text(void)
{
	unsigned long page = (unsigned long)&own_text & ~(PG - 1UL);
	volatile unsigned char *text = (volatile unsigned char *)page;
	unsigned char first = text[0];

	EXPECT(S3(SYS_mprotect, page, PG, RW | PROT_EXEC), 0);
	text[0] = (unsigned char)(first + 1);
	CHECK(text[0] == (unsigned char)(first + 1));
	/* Its own copy goes, the page of the file comes back. */
	EXPECT(S3(SYS_madvise, page, PG, MADV_DONTNEED), 0);
	CHECK(text[0] == first);
	EXPECT(S3(SYS_mprotect, page, PG, PROT_READ | PROT_EXEC), 0);
	EXPECT(child_touch((volatile char *)page, 1), SIGSEGV);
	return CONF_PASS;
}

int map_program_text(void)
{
	return own_text();
}
