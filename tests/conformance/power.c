/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: power.c
 * Description: PID 1 that ends a system as shutdown scripts do: it writes,
 *              remounts the root read-only and powers off or restarts, as
 *              /power-action says. tests/smoke/smoke_power.py runs it.
 */

#include "rt.h"

#define MS_RDONLY 1
#define MS_REMOUNT 32
#define REBOOT_MAGIC1 0xfee1deadL
#define REBOOT_MAGIC2 672274793L
#define REBOOT_RESTART 0x01234567L
#define REBOOT_POWER_OFF 0x4321fedcL
#define BLOCKS 64

static char block[4096];

static void say(const char *what)
{
	(void)S3(SYS_write, 1, what, rt_strlen(what));
}

int rt_main(int argc, char **argv)
{
	char action = 0;
	long fd;
	int i;

	(void)argc;
	(void)argv;
	fd = S4(SYS_openat, AT_FDCWD, "/power-action", O_RDONLY, 0);
	if (fd < 0 || S3(SYS_read, fd, &action, 1) != 1)
		say("POWER no action\n");
	(void)S1(SYS_close, fd);

	rt_fill(block, 'x', sizeof(block));
	fd = S4(SYS_openat, AT_FDCWD, "/written", O_CREAT | O_RDWR, 0644);
	for (i = 0; i < BLOCKS; i++)
	{
		if (S3(SYS_write, fd, block, sizeof(block)) != (long)sizeof(block))
			say("POWER write failed\n");
	}
	(void)S1(SYS_close, fd);

	if (S5(SYS_mount, "", "/", "", MS_REMOUNT | MS_RDONLY, 0) != 0)
		say("POWER remount failed\n");
	say("POWER going\n");
	(void)S4(SYS_reboot, REBOOT_MAGIC1, REBOOT_MAGIC2,
		 action == 'r' ? REBOOT_RESTART : REBOOT_POWER_OFF, 0);
	say("POWER came back\n");
	for (;;)
		(void)S5(SYS_ppoll, 0, 0, 0, 0, 0);
}
