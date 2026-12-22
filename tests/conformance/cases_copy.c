/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_copy.c
 * Description: Vectored positional I/O and the in-kernel copies:
 *              preadv(2), pwritev(2), their v2 forms, sendfile(2),
 *              copy_file_range(2), splice(2), tee(2) and vmsplice(2).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/socket.h>
#include <sys/uio.h>

#define COPY_LEN 10000L
#define RWF_HIPRI_ 0x1
#define RWF_SYNC_ 0x4
#define RWF_UNKNOWN_ 0x40000000
#define SPLICE_F_NONBLOCK_ 0x2

static char g_src[COPY_LEN];
static char g_got[COPY_LEN];

/* A file of COPY_LEN patterned bytes; its descriptor, at offset 0. */
static long patterned(const char *path)
{
	long fd;
	long i;

	for (i = 0; i < COPY_LEN; i++)
		g_src[i] = (char)('a' + (i * 7) % 26);
	fd = conf_creat(path, 0);
	if (fd < 0)
		return fd;
	if (S3(SYS_write, fd, g_src, COPY_LEN) != COPY_LEN)
		return -1;
	return S3(SYS_lseek, fd, 0, SEEK_SET) == 0 ? fd : -1;
}

/*
 * preadv(2) and pwritev(2) work at the offset given and leave the file
 * position alone; the v2 forms take -1 for the position, and refuse flags
 * they do not know (EOPNOTSUPP).
 */
int copy_preadv_pwritev(void)
{
	char a[4] = "abcd";
	char b[3] = "xyz";
	char ra[5];
	char rb[2];
	struct iovec wv[2] = { { a, sizeof(a) }, { b, sizeof(b) } };
	struct iovec rv[2] = { { ra, sizeof(ra) }, { rb, sizeof(rb) } };
	int p[2];
	long fd;

	OK(fd, conf_creat("v", "0123456789"));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	EXPECT(S5(SYS_pwritev, fd, wv, 2, 2, 0), 7);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), 0);
	EXPECT(S5(SYS_preadv, fd, rv, 2, 1, 0), 7);
	CHECK(rt_memeq(ra, "1abcd", 5) && rt_memeq(rb, "xy", 2));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), 0);
	/* At the end: short, then nothing. */
	EXPECT(S5(SYS_preadv, fd, rv, 2, 6, 0), 4);
	EXPECT(S5(SYS_preadv, fd, rv, 2, 10, 0), 0);
	/* -1: the file position, which moves. */
	EXPECT(S6(SYS_preadv2, fd, rv, 2, -1, -1, 0), 7);
	CHECK(rt_memeq(ra, "01abc", 5));
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), 7);
	EXPECT(S6(SYS_pwritev2, fd, wv, 1, 0, 0, RWF_SYNC_ | RWF_HIPRI_), 4);
	EXPECT(S6(SYS_preadv2, fd, rv, 1, 0, 0, 0), 5);
	CHECK(rt_memeq(ra, "abcdc", 5));
	EXPECT_ERR(S6(SYS_preadv2, fd, rv, 1, 0, 0, RWF_UNKNOWN_), EOPNOTSUPP);
	EXPECT_ERR(S5(SYS_preadv, fd, rv, 1, -1, 0), EINVAL);
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT_ERR(S5(SYS_preadv, p[0], rv, 1, 0, 0), ESPIPE);
	EXPECT_ERR(S5(SYS_pwritev, p[1], wv, 1, 0, 0), ESPIPE);
	(void)S1(SYS_close, p[0]);
	(void)S1(SYS_close, p[1]);
	(void)S1(SYS_close, fd);
	return CONF_PASS;
}

/*
 * sendfile(2) from a file into a pipe, a socket or another file: with an
 * offset it reads there and moves that offset, not the file position;
 * without one it reads at and moves the position.
 */
int copy_sendfile(void)
{
	long off = 100;
	long in;
	long out;
	int sv[2];
	int p[2];

	OK(in, patterned("src"));
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(S4(SYS_sendfile, p[1], in, &off, 5000), 5000);
	EXPECT(off, 5100);
	EXPECT(S3(SYS_lseek, in, 0, SEEK_CUR), 0);
	EXPECT(S3(SYS_read, p[0], g_got, COPY_LEN), 5000);
	CHECK(rt_memeq(g_got, g_src + 100, 5000));
	EXPECT(S3(SYS_lseek, in, 9000, SEEK_SET), 9000);
	EXPECT(S4(SYS_sendfile, p[1], in, 0, 5000), 1000);
	EXPECT(S3(SYS_lseek, in, 0, SEEK_CUR), COPY_LEN);
	EXPECT(S4(SYS_sendfile, p[1], in, 0, 5000), 0);
	EXPECT(S3(SYS_read, p[0], g_got, COPY_LEN), 1000);
	CHECK(rt_memeq(g_got, g_src + 9000, 1000));
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	off = 0;
	EXPECT(S4(SYS_sendfile, sv[0], in, &off, 300), 300);
	EXPECT(S3(SYS_read, sv[1], g_got, COPY_LEN), 300);
	CHECK(rt_memeq(g_got, g_src, 300));
	OK(out, conf_creat("dst", 0));
	off = 0;
	EXPECT(S4(SYS_sendfile, out, in, &off, COPY_LEN), COPY_LEN);
	EXPECT(S3(SYS_lseek, out, 0, SEEK_CUR), COPY_LEN);
	EXPECT(S4(SYS_pread64, out, g_got, COPY_LEN, 0), COPY_LEN);
	CHECK(rt_memeq(g_got, g_src, COPY_LEN));
	/* The access modes of each end. */
	EXPECT_ERR(S4(SYS_sendfile, in, p[1], 0, 10), EBADF);
	EXPECT_ERR(S4(SYS_sendfile, p[0], in, 0, 10), EBADF);
	(void)S1(SYS_close, sv[0]);
	(void)S1(SYS_close, sv[1]);
	(void)S1(SYS_close, p[0]);
	(void)S1(SYS_close, p[1]);
	(void)S1(SYS_close, out);
	(void)S1(SYS_close, in);
	return CONF_PASS;
}

/*
 * copy_file_range(2) between regular files: offsets as sendfile(2) does
 * them, a short copy at the end of the source, and its errors (flags,
 * a pipe, an O_APPEND destination, overlap within one file).
 */
int copy_file_range_files(void)
{
	long off_in = 10;
	long off_out = 0;
	long in;
	long out;
	long app;
	int p[2];

	OK(in, patterned("src"));
	OK(out, conf_creat("dst", 0));
	EXPECT(S6(SYS_copy_file_range, in, &off_in, out, 0, 4000, 0), 4000);
	EXPECT(off_in, 4010);
	EXPECT(S3(SYS_lseek, in, 0, SEEK_CUR), 0);
	EXPECT(S3(SYS_lseek, out, 0, SEEK_CUR), 4000);
	EXPECT(S6(SYS_copy_file_range, in, &off_in, out, 0, COPY_LEN, 0),
	       COPY_LEN - 4010);
	EXPECT(S6(SYS_copy_file_range, in, &off_in, out, 0, COPY_LEN, 0), 0);
	EXPECT(S4(SYS_pread64, out, g_got, COPY_LEN, 0), COPY_LEN - 10);
	CHECK(rt_memeq(g_got, g_src + 10, COPY_LEN - 10));
	off_in = 0;
	off_out = 20000;
	EXPECT(S6(SYS_copy_file_range, in, &off_in, out, &off_out, 10, 0), 10);
	EXPECT(off_out, 20010);
	EXPECT_ERR(S6(SYS_copy_file_range, in, 0, out, 0, 10, 1), EINVAL);
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT_ERR(S6(SYS_copy_file_range, in, 0, p[1], 0, 10, 0), EINVAL);
	OK(app, S4(SYS_openat, AT_FDCWD, "dst", O_WRONLY | O_APPEND, 0));
	EXPECT_ERR(S6(SYS_copy_file_range, in, 0, app, 0, 10, 0), EBADF);
	off_in = 0;
	off_out = 100;
	EXPECT_ERR(S6(SYS_copy_file_range, in, &off_in, in, &off_out, 200, 0),
		   EINVAL);
	(void)S1(SYS_close, app);
	(void)S1(SYS_close, p[0]);
	(void)S1(SYS_close, p[1]);
	(void)S1(SYS_close, out);
	(void)S1(SYS_close, in);
	return CONF_PASS;
}

/*
 * splice(2) moves bytes between a pipe and a file, a socket or another
 * pipe. An offset is for the end that is not a pipe (ESPIPE on a pipe);
 * neither end a pipe is EINVAL; an empty pipe is EAGAIN with
 * SPLICE_F_NONBLOCK and end of file once its writers are gone.
 */
int copy_splice(void)
{
	long off = 5;
	long in;
	long out;
	int sv[2];
	int p[2];

	OK(in, patterned("src"));
	OK(out, conf_creat("dst", 0));
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(S6(SYS_splice, in, &off, p[1], 0, 100, 0), 100);
	EXPECT(off, 105);
	EXPECT(S3(SYS_lseek, in, 0, SEEK_CUR), 0);
	EXPECT(S3(SYS_read, p[0], g_got, COPY_LEN), 100);
	CHECK(rt_memeq(g_got, g_src + 5, 100));
	/* Without an offset the file position moves. */
	EXPECT(S6(SYS_splice, in, 0, p[1], 0, 10, 0), 10);
	EXPECT(S3(SYS_lseek, in, 0, SEEK_CUR), 10);
	off = 0;
	EXPECT(S6(SYS_splice, p[0], 0, out, &off, 1000, 0), 10);
	EXPECT(off, 10);
	EXPECT(S4(SYS_pread64, out, g_got, 10, 0), 10);
	CHECK(rt_memeq(g_got, g_src, 10));
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S3(SYS_write, p[1], "socket", 6), 6);
	EXPECT(S6(SYS_splice, p[0], 0, sv[0], 0, 100, 0), 6);
	EXPECT(S3(SYS_read, sv[1], g_got, COPY_LEN), 6);
	CHECK(rt_memeq(g_got, "socket", 6));
	off = 0;
	EXPECT_ERR(S6(SYS_splice, p[0], &off, out, 0, 10, 0), ESPIPE);
	EXPECT_ERR(S6(SYS_splice, in, 0, out, 0, 10, 0), EINVAL);
	EXPECT_ERR(S6(SYS_splice, p[0], 0, out, 0, 10, SPLICE_F_NONBLOCK_),
		   EAGAIN);
	(void)S1(SYS_close, p[1]);
	EXPECT(S6(SYS_splice, p[0], 0, out, 0, 10, 0), 0);
	(void)S1(SYS_close, p[0]);
	(void)S1(SYS_close, sv[0]);
	(void)S1(SYS_close, sv[1]);
	(void)S1(SYS_close, out);
	(void)S1(SYS_close, in);
	return CONF_PASS;
}

/* tee(2) copies between two pipes and leaves the bytes in the first. */
int copy_tee(void)
{
	char buf[16];
	int a[2];
	int b[2];
	long fd;

	EXPECT(S2(SYS_pipe2, a, 0), 0);
	EXPECT(S2(SYS_pipe2, b, 0), 0);
	EXPECT(S3(SYS_write, a[1], "hello", 5), 5);
	EXPECT(S4(SYS_tee, a[0], b[1], 100, 0), 5);
	EXPECT(S3(SYS_read, b[0], buf, sizeof(buf)), 5);
	CHECK(rt_memeq(buf, "hello", 5));
	EXPECT(S3(SYS_read, a[0], buf, sizeof(buf)), 5);
	CHECK(rt_memeq(buf, "hello", 5));
	EXPECT_ERR(S4(SYS_tee, a[0], b[1], 10, SPLICE_F_NONBLOCK_), EAGAIN);
	EXPECT_ERR(S4(SYS_tee, a[0], a[1], 10, 0), EINVAL);
	OK(fd, conf_creat("f", "x"));
	EXPECT_ERR(S4(SYS_tee, fd, b[1], 10, 0), EINVAL);
	(void)S1(SYS_close, fd);
	(void)S1(SYS_close, a[0]);
	(void)S1(SYS_close, a[1]);
	(void)S1(SYS_close, b[0]);
	(void)S1(SYS_close, b[1]);
	return CONF_PASS;
}

/*
 * vmsplice(2): user buffers into a pipe's write end, or out of its read
 * end; a file that is not a pipe is EBADF.
 */
int copy_vmsplice(void)
{
	char in[3] = "abc";
	char out[3];
	struct iovec iv = { in, sizeof(in) };
	struct iovec ov = { out, sizeof(out) };
	int p[2];
	long fd;

	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(S4(SYS_vmsplice, p[1], &iv, 1, 0), 3);
	EXPECT(S3(SYS_read, p[0], out, sizeof(out)), 3);
	CHECK(rt_memeq(out, "abc", 3));
	EXPECT(S3(SYS_write, p[1], "xyz", 3), 3);
	EXPECT(S4(SYS_vmsplice, p[0], &ov, 1, 0), 3);
	CHECK(rt_memeq(out, "xyz", 3));
	OK(fd, conf_creat("f", "x"));
	EXPECT_ERR(S4(SYS_vmsplice, fd, &iv, 1, 0), EBADF);
	(void)S1(SYS_close, fd);
	(void)S1(SYS_close, p[0]);
	(void)S1(SYS_close, p[1]);
	return CONF_PASS;
}

