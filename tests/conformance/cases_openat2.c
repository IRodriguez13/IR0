/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_openat2.c
 * Description: openat2(2): its sizes and flags, and each RESOLVE_*. What a
 *              scope keeps in must not get out of it by any name.
 */

#include "conf.h"
#include <linux/openat2.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

#ifndef SYS_openat2
#define SYS_openat2 437
#endif
#define PG 4096UL
#define HOW_SIZE 24UL
#define RACE_MS 1500
#define WAIT_MS 5000L

/* openat2(2) of @name with @flags and @resolve. */
static long open2(long dir, const char *name, unsigned long long flags,
		  unsigned long long resolve)
{
	struct open_how how = { .flags = flags, .resolve = resolve };

	return S4(SYS_openat2, dir, name, &how, HOW_SIZE);
}

/* The same, closed again: 0, or -errno. */
static long opens(long dir, const char *name, unsigned long long flags,
		  unsigned long long resolve)
{
	long fd = open2(dir, name, flags, resolve);

	return fd < 0 ? fd : S1(SYS_close, fd);
}

/* The first byte of the file @name, or -errno. */
static long first_byte(long dir, const char *name, unsigned long long resolve)
{
	long fd = open2(dir, name, O_RDONLY, resolve);
	unsigned char c = 0;
	long ret;

	if (fd < 0)
		return fd;
	ret = S3(SYS_read, fd, &c, 1);
	S1(SYS_close, fd);
	return ret == 1 ? c : -EIO;
}

static long make_file(const char *name, const char *data)
{
	long fd = conf_creat(name, data);

	return fd < 0 ? fd : S1(SYS_close, fd);
}

int openat2_sizes(void)
{
	struct open_how how = { .flags = O_RDONLY };
	unsigned long long *big;
	long page;

	OK(page, S6(SYS_mmap, 0, 2 * PG, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	EXPECT(S2(SYS_munmap, page + PG, PG), 0);
	big = (unsigned long long *)page;
	EXPECT(make_file("f", "x"), 0);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", &how, 0), EINVAL);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", &how, HOW_SIZE - 1), EINVAL);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", big, PG + 1), E2BIG);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", big, -1L), E2BIG);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", 0, HOW_SIZE), EFAULT);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", page + PG - 16, HOW_SIZE), EFAULT);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", -4096L, HOW_SIZE), EFAULT);
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, 0, &how, HOW_SIZE), EFAULT);
	/* A larger structure is fine while what is new in it is 0. */
	EXPECT(S1(SYS_close, S4(SYS_openat2, AT_FDCWD, "f", big, PG)), 0);
	big[PG / 8 - 1] = 1;
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", big, PG), E2BIG);
	EXPECT(S1(SYS_close, S4(SYS_openat2, AT_FDCWD, "f", big, PG - 8)), 0);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return CONF_PASS;
}

/* What open(2) ignores is an error here. */
int openat2_flags(void)
{
	struct open_how how = { .flags = O_CREAT | O_RDWR, .mode = 0640 };
	struct stat st;
	long fd;
	int bit;

	OK(fd, S4(SYS_openat2, AT_FDCWD, "f", &how, HOW_SIZE));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_mode & 07777, 0640);
	EXPECT(S1(SYS_close, fd), 0);
	for (bit = 33; bit < 64; bit++)
		EXPECT_ERR(opens(AT_FDCWD, "f", 1ULL << bit, 0), EINVAL);
	for (bit = 6; bit < 64; bit++)
		EXPECT_ERR(opens(AT_FDCWD, "f", O_RDONLY, 1ULL << bit), EINVAL);
	EXPECT_ERR(opens(AT_FDCWD, "f", 1ULL << 31, 0), EINVAL);
	EXPECT_ERR(opens(AT_FDCWD, "f", O_RDONLY, RESOLVE_BENEATH | RESOLVE_IN_ROOT),
		   EINVAL);
	how.mode = 010000;
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", &how, HOW_SIZE), EINVAL);
	how.mode = 1ULL << 32;
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", &how, HOW_SIZE), EINVAL);
	how.flags = O_RDONLY;
	how.mode = 0600;
	EXPECT_ERR(S4(SYS_openat2, AT_FDCWD, "f", &how, HOW_SIZE), EINVAL);
	EXPECT_ERR(opens(AT_FDCWD, "f", O_PATH | O_RDWR, 0), EINVAL);
	EXPECT_ERR(opens(AT_FDCWD, "f", O_PATH | O_TRUNC, 0), EINVAL);
	EXPECT(opens(AT_FDCWD, "f", O_PATH | O_CLOEXEC | O_NOFOLLOW, 0), 0);
	EXPECT_ERR(opens(AT_FDCWD, "new", O_CREAT | O_DIRECTORY, 0), EINVAL);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "new", O_CREAT | O_DIRECTORY, 0600),
		   EINVAL);
	EXPECT_ERR(opens(AT_FDCWD, "new", O_RDONLY, 0), ENOENT);
	EXPECT_ERR(opens(AT_FDCWD, "", O_RDONLY, 0), ENOENT);
	EXPECT_ERR(opens(-1, "f", O_RDONLY, 0), EBADF);
	OK(fd, open2(AT_FDCWD, "f", O_RDONLY | O_CLOEXEC, 0));
	EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), FD_CLOEXEC);
	EXPECT_ERR(opens(fd, "f", O_RDONLY, RESOLVE_IN_ROOT), ENOTDIR);
	EXPECT_ERR(opens(fd, "/f", O_RDONLY, RESOLVE_IN_ROOT), ENOTDIR);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

int openat2_no_links(void)
{
	char number[16] = "";
	long fds;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT(make_file("d/f", "x"), 0);
	EXPECT(S3(SYS_symlinkat, "d", AT_FDCWD, "ld"), 0);
	EXPECT(S3(SYS_symlinkat, "d/f", AT_FDCWD, "lf"), 0);
	EXPECT(opens(AT_FDCWD, "ld/f", O_RDONLY, 0), 0);
	EXPECT(opens(AT_FDCWD, "d/f", O_RDONLY, RESOLVE_NO_SYMLINKS), 0);
	EXPECT_ERR(opens(AT_FDCWD, "ld/f", O_RDONLY, RESOLVE_NO_SYMLINKS), ELOOP);
	EXPECT_ERR(opens(AT_FDCWD, "ld/", O_RDONLY, RESOLVE_NO_SYMLINKS), ELOOP);
	EXPECT_ERR(opens(AT_FDCWD, "lf", O_RDONLY, RESOLVE_NO_SYMLINKS), ELOOP);
	EXPECT_ERR(opens(AT_FDCWD, "lf", O_CREAT | O_RDWR, RESOLVE_NO_SYMLINKS),
		   ELOOP);
	/* The link itself is not followed. */
	EXPECT(opens(AT_FDCWD, "lf", O_PATH | O_NOFOLLOW, RESOLVE_NO_SYMLINKS), 0);
	EXPECT(opens(AT_FDCWD, "lf", O_RDONLY, RESOLVE_NO_MAGICLINKS), 0);
	EXPECT_ERR(opens(AT_FDCWD, "ld", O_TMPFILE | O_RDWR, RESOLVE_NO_SYMLINKS),
		   ELOOP);

	OK(fd, S4(SYS_openat, AT_FDCWD, "d", O_RDONLY | O_DIRECTORY, 0));
	OK(fds, S4(SYS_openat, AT_FDCWD, "/proc/self/fd", O_RDONLY | O_DIRECTORY, 0));
	rt_catn(number, sizeof(number), fd);
	EXPECT(opens(fds, number, O_RDONLY, 0), 0);
	EXPECT_ERR(opens(fds, number, O_RDONLY, RESOLVE_NO_MAGICLINKS), ELOOP);
	EXPECT_ERR(opens(fds, number, O_RDONLY, RESOLVE_NO_SYMLINKS), ELOOP);
	EXPECT_ERR(opens(fds, number, O_RDONLY, RESOLVE_NO_XDEV), EXDEV);
	EXPECT_ERR(opens(fds, number, O_RDONLY, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(fds, number, O_RDONLY, RESOLVE_IN_ROOT), EXDEV);
	rt_cat(number, sizeof(number), "/f");
	EXPECT(opens(fds, number, O_RDONLY, 0), 0);
	EXPECT_ERR(opens(fds, number, O_RDONLY, RESOLVE_NO_MAGICLINKS), ELOOP);
	EXPECT_ERR(opens(fds, number, O_RDONLY, RESOLVE_IN_ROOT), EXDEV);
	/* /proc/self is a link as any other. */
	EXPECT(opens(AT_FDCWD, "/proc/self/status", O_RDONLY, RESOLVE_NO_MAGICLINKS), 0);
	EXPECT_ERR(opens(AT_FDCWD, "/proc/self/status", O_RDONLY,
			 RESOLVE_NO_SYMLINKS), ELOOP);
	EXPECT(S1(SYS_close, fds), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

int openat2_no_xdev(void)
{
	long dir;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "m", 0755), 0);
	EXPECT(make_file("f", "x"), 0);
	EXPECT(S5(SYS_mount, "none", "m", "tmpfs", 0, 0), 0);
	EXPECT(make_file("m/in", "x"), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "m/d", 0755), 0);
	EXPECT(S3(SYS_symlinkat, "/", AT_FDCWD, "m/top"), 0);
	EXPECT(opens(AT_FDCWD, "f", O_RDONLY, RESOLVE_NO_XDEV), 0);
	EXPECT_ERR(opens(AT_FDCWD, "m/in", O_RDONLY, RESOLVE_NO_XDEV), EXDEV);
	EXPECT_ERR(opens(AT_FDCWD, "m", O_RDONLY, RESOLVE_NO_XDEV), EXDEV);
	EXPECT_ERR(opens(AT_FDCWD, "m/", O_RDONLY, RESOLVE_NO_XDEV), EXDEV);
	EXPECT_ERR(opens(AT_FDCWD, "m", O_TMPFILE | O_RDWR, RESOLVE_NO_XDEV), EXDEV);
	OK(dir, S4(SYS_openat, AT_FDCWD, "m", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(opens(dir, "d/../in", O_RDONLY, RESOLVE_NO_XDEV), 0);
	EXPECT_ERR(opens(dir, "..", O_RDONLY, RESOLVE_NO_XDEV), EXDEV);
	EXPECT_ERR(opens(dir, "../f", O_RDONLY, RESOLVE_NO_XDEV), EXDEV);
	EXPECT_ERR(opens(dir, "top", O_RDONLY, RESOLVE_NO_XDEV), EXDEV);
	/* The name begins there: no mount is left. */
	EXPECT(opens(dir, "/", O_RDONLY, RESOLVE_NO_XDEV), 0);
	/* A scope alone lets the walk into what is mounted in it. */
	EXPECT(opens(AT_FDCWD, "m/in", O_RDONLY, RESOLVE_BENEATH), 0);
	EXPECT(opens(AT_FDCWD, "m/../f", O_RDONLY, RESOLVE_BENEATH), 0);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S2(SYS_umount2, "m", 0), 0);
	return CONF_PASS;
}

/* o/secret holds 'o', o/s/secret 'i', and o/s is the scope. */
static int scope_make(long *scope)
{
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "o", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "o/s", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "o/s/d", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "o/s/d/e", 0755), 0);
	EXPECT(make_file("o/secret", "o"), 0);
	EXPECT(make_file("o/s/secret", "i"), 0);
	OK(*scope, S4(SYS_openat, AT_FDCWD, "o/s", O_RDONLY | O_DIRECTORY, 0));
	return CONF_PASS;
}

int openat2_beneath(void)
{
	long s;

	EXPECT(scope_make(&s), CONF_PASS);
	EXPECT(S3(SYS_symlinkat, "../secret", s, "up"), 0);
	EXPECT(S3(SYS_symlinkat, "/", s, "top"), 0);
	EXPECT(S3(SYS_symlinkat, "../secret", s, "d/in"), 0);
	EXPECT(S3(SYS_symlinkat, "../new", s, "free"), 0);
	EXPECT(first_byte(s, "../secret", 0), 'o');
	EXPECT(first_byte(s, "secret", RESOLVE_BENEATH), 'i');
	EXPECT(first_byte(s, "d/../secret", RESOLVE_BENEATH), 'i');
	EXPECT(first_byte(s, "d/in", RESOLVE_BENEATH), 'i');
	EXPECT(opens(s, ".", O_RDONLY, RESOLVE_BENEATH), 0);
	EXPECT(opens(s, "d/..", O_RDONLY, RESOLVE_BENEATH), 0);
	EXPECT_ERR(first_byte(s, "../secret", RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(first_byte(s, "d/../../secret", RESOLVE_BENEATH), EXDEV);
	/* Out and in again is out. */
	EXPECT_ERR(first_byte(s, "../s/secret", RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(first_byte(s, "up", RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(s, "..", O_RDONLY, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(s, "..", O_PATH, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(s, "/", O_RDONLY, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(s, "top", O_RDONLY, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(s, "top/proc", O_RDONLY, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(AT_FDCWD, "/proc", O_RDONLY, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(s, "..", O_TMPFILE | O_RDWR, RESOLVE_BENEATH), EXDEV);
	/* Nothing is made out there. */
	EXPECT_ERR(opens(s, "../new", O_CREAT | O_RDWR, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(s, "free", O_CREAT | O_RDWR, RESOLVE_BENEATH), EXDEV);
	EXPECT_ERR(opens(AT_FDCWD, "o/new", O_RDONLY, 0), ENOENT);
	EXPECT(S1(SYS_close, s), 0);
	return CONF_PASS;
}

int openat2_in_root(void)
{
	long s;

	EXPECT(scope_make(&s), CONF_PASS);
	EXPECT(S3(SYS_symlinkat, "../../secret", s, "up"), 0);
	EXPECT(S3(SYS_symlinkat, "/secret", s, "d/top"), 0);
	EXPECT(S3(SYS_symlinkat, "/../new", s, "free"), 0);
	EXPECT(first_byte(s, "secret", RESOLVE_IN_ROOT), 'i');
	EXPECT(first_byte(s, "/secret", RESOLVE_IN_ROOT), 'i');
	EXPECT(first_byte(s, "../secret", RESOLVE_IN_ROOT), 'i');
	EXPECT(first_byte(s, "/../../secret", RESOLVE_IN_ROOT), 'i');
	EXPECT(first_byte(s, "d/e/../../../../secret", RESOLVE_IN_ROOT), 'i');
	EXPECT(first_byte(s, "up", RESOLVE_IN_ROOT), 'i');
	EXPECT(first_byte(s, "d/top", RESOLVE_IN_ROOT), 'i');
	EXPECT_ERR(opens(s, "/proc", O_RDONLY, RESOLVE_IN_ROOT), ENOENT);
	/* A file made by a link that says otherwise is in the scope. */
	EXPECT(opens(s, "free", O_CREAT | O_RDWR, RESOLVE_IN_ROOT), 0);
	EXPECT_ERR(opens(AT_FDCWD, "o/new", O_RDONLY, 0), ENOENT);
	EXPECT(opens(AT_FDCWD, "o/s/new", O_RDONLY, 0), 0);
	/* The working directory as the scope, for "/name" too. */
	EXPECT(first_byte(AT_FDCWD, "/o/secret", RESOLVE_IN_ROOT), 'o');
	EXPECT(S1(SYS_close, s), 0);
	return CONF_PASS;
}

int openat2_cached(void)
{
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT(make_file("d/f", "x"), 0);
	EXPECT(opens(AT_FDCWD, "d/f", O_RDONLY, 0), 0);
	EXPECT(opens(AT_FDCWD, "d/f", O_RDONLY, RESOLVE_CACHED), 0);
	/* Nobody asked for this name before. */
	EXPECT_ERR(opens(AT_FDCWD, "d/never", O_RDONLY, RESOLVE_CACHED), EAGAIN);
	EXPECT_ERR(opens(AT_FDCWD, "d/f", O_RDWR | O_TRUNC, RESOLVE_CACHED), EAGAIN);
	EXPECT_ERR(opens(AT_FDCWD, "d/f", O_CREAT | O_RDWR, RESOLVE_CACHED), EAGAIN);
	EXPECT_ERR(opens(AT_FDCWD, "d", O_TMPFILE | O_RDWR, RESOLVE_CACHED), EAGAIN);
	EXPECT(first_byte(AT_FDCWD, "d/f", 0), 'x');
	return CONF_PASS;
}

/*
 * A directory that the walk is in leaves the scope and comes back, all the
 * time: ".." from it may end in an error, never in the file above the scope.
 */
static int scope_race(unsigned long long resolve)
{
	long in = 0;
	long start;
	long pid;
	long s;
	long r;
	int status;

	EXPECT(scope_make(&s), CONF_PASS);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (;;)
		{
			if (S4(SYS_renameat, AT_FDCWD, "o/s/d", AT_FDCWD, "o/d") ||
			    S4(SYS_renameat, AT_FDCWD, "o/d", AT_FDCWD, "o/s/d"))
				rt_exit(1);
		}
	}
	start = rt_now_ms();
	while (rt_now_ms() - start < RACE_MS)
	{
		r = first_byte(s, "d/e/../../secret", resolve);
		in += r == 'i';
		if (r != 'i' && r != -EAGAIN && r != -EXDEV && r != -ENOENT)
		{
			S2(SYS_kill, pid, SIGKILL);
			S4(SYS_wait4, pid, &status, 0, 0);
			EXPECT(r, 'i');
		}
	}
	EXPECT(S4(SYS_wait4, pid, &status, WNOHANG, 0), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	rt_diag("opened", in);
	CHECK(in > 0);
	EXPECT(S1(SYS_close, s), 0);
	return CONF_PASS;
}

int openat2_beneath_rename_race(void)
{
	return scope_race(RESOLVE_BENEATH);
}

int openat2_in_root_rename_race(void)
{
	return scope_race(RESOLVE_IN_ROOT);
}
