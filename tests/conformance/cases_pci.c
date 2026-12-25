/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_pci.c
 * Description: PCI interfaces userspace drives directly: the VGA arbiter,
 *              /dev/vga_arbiter, as libpciaccess (Xorg) uses it.
 */

#include "conf.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>

#define VGA_ARB_STATE_MAX 128

static long arb_write(long fd, const char *cmd)
{
	return S3(SYS_write, fd, cmd, rt_strlen(cmd));
}

/* The arbiter's state line for @fd's target, NUL-terminated. */
static long arb_read(long fd, char *buf)
{
	long n = S3(SYS_read, fd, buf, VGA_ARB_STATE_MAX - 1);

	buf[n > 0 ? n : 0] = '\0';
	return n;
}

static int has(const char *s, const char *needle)
{
	size_t n = rt_strlen(needle);

	for (; *s; s++)
	{
		if (rt_memeq(s, needle, n))
			return 1;
	}
	return 0;
}

/*
 * Linux drivers/pci/vgaarb.c: a misc device (10:63 here) whose read gives
 * "count:N,PCI:<name>,decodes=..,owns=..,locks=..(io:mem)" for the open
 * file's target, the default VGA card, or "invalid" without one; writes
 * are commands: lock, trylock, unlock (or "unlock all"), target, decodes.
 * "io" and "mem" lock both, and a file's locks go back when it is closed.
 */
int pci_vga_arbiter(void)
{
	char s[VGA_ARB_STATE_MAX];
	char big[80];
	struct timespec now = { 0, 0 };
	struct stat st;
	struct pollfd p;
	long a;
	long b;

	for (a = 0; a < (long)sizeof(big) - 1; a++)
		big[a] = 'x';
	big[sizeof(big) - 1] = '\0';
	OK(a, S4(SYS_openat, AT_FDCWD, "/dev/vga_arbiter", O_RDWR | O_CLOEXEC, 0));
	EXPECT(S2(SYS_fstat, a, &st), 0);
	CHECK(S_ISCHR(st.st_mode) && major(st.st_rdev) == 10 && minor(st.st_rdev) == 63);
	CHECK(arb_read(a, s) > 0);
	EXPECT_ERR(arb_write(a, "bogus"), EPROTO);
	EXPECT_ERR(arb_write(a, "lock none"), EPROTO);
	EXPECT_ERR(arb_write(a, big), EINVAL);
	if (rt_streq(s, "invalid\n"))
	{
		/* No VGA card: no target to lock. */
		EXPECT_ERR(arb_write(a, "lock io+mem"), ENODEV);
		EXPECT_ERR(arb_write(a, "target default"), ENODEV);
		EXPECT(S1(SYS_close, a), 0);
		return CONF_PASS;
	}
	CHECK(has(s, "count:1,PCI:0000:"));
	CHECK(has(s, ",decodes=io+mem,owns=io+mem,locks=none(0:0)\n"));

	EXPECT(arb_write(a, "lock io+mem"), 11);
	arb_read(a, s);
	CHECK(has(s, "locks=io+mem(1:1)\n"));
	EXPECT(arb_write(a, "trylock io"), 10);
	arb_read(a, s);
	CHECK(has(s, "locks=io+mem(2:2)\n"));
	EXPECT(arb_write(a, "unlock mem"), 10);
	arb_read(a, s);
	CHECK(has(s, "locks=io+mem(1:1)\n"));
	EXPECT(arb_write(a, "unlock all"), 10);
	arb_read(a, s);
	CHECK(has(s, "locks=none(0:0)\n"));
	EXPECT_ERR(arb_write(a, "unlock all"), EINVAL);
	EXPECT_ERR(arb_write(a, "unlock bogus"), EPROTO);

	EXPECT_ERR(arb_write(a, "target PCI:zz"), EPROTO);
	EXPECT_ERR(arb_write(a, "target PCI:0000:00:1f.7"), ENODEV);
	EXPECT(arb_write(a, "target default"), 14);

	/* A card that stops decoding stops owning, and leaves the count. */
	EXPECT(arb_write(a, "decodes none"), 12);
	arb_read(a, s);
	CHECK(has(s, "count:0,") && has(s, ",decodes=none,owns=none,"));
	EXPECT(arb_write(a, "decodes io+mem"), 14);
	arb_read(a, s);
	CHECK(has(s, "count:1,") && has(s, ",decodes=io+mem,owns=none,"));
	EXPECT(arb_write(a, "lock io+mem"), 11);
	arb_read(a, s);
	CHECK(has(s, ",owns=io+mem,locks=io+mem(1:1)\n"));

	/* The locks are the card's: another file sees them, and close drops them. */
	OK(b, S4(SYS_openat, AT_FDCWD, "/dev/vga_arbiter", O_RDWR | O_CLOEXEC, 0));
	arb_read(b, s);
	CHECK(has(s, "locks=io+mem(1:1)\n"));
	EXPECT(S1(SYS_close, a), 0);
	arb_read(b, s);
	CHECK(has(s, "locks=none(0:0)\n"));
	p.fd = (int)b;
	p.events = POLLIN;
	p.revents = 0;
	EXPECT(S5(SYS_ppoll, &p, 1, &now, 0, 8), 1);
	CHECK(p.revents & POLLIN);
	EXPECT(S1(SYS_close, b), 0);
	return CONF_PASS;
}
