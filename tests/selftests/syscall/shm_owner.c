/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: shm_owner.c
 * Description: IPC_STAT reports the effective gid that created the segment.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#ifdef IR0_SELFTEST_NOLIBC
#include "ir0/nolibc.h"
#define SYS_shmget 194
#define SYS_shmctl 195
#define SYS_setgid 144
#else
#include <sys/syscall.h>
#endif

#include "ir0/ksft.h"
#include "ir0/shmid.h"

#define SHM_CREAT 01000
#define IPC_STAT 2
#define OWNER_GID 7

int main(void)
{
	struct shmid st;
	volatile unsigned char *zero;
	unsigned int i;
	long id;
	long rc;
	int pass;

	ksft_set_plan(1);
	zero = (volatile unsigned char *)&st;
	for (i = 0; i < sizeof(st); i++)
		zero[i] = 0;

	if (syscall(SYS_setgid, OWNER_GID) != 0)
	{
		ksft_test_result(0, "shm_owner");
		return ksft_exit();
	}
	id = syscall(SYS_shmget, 0, 4096, SHM_CREAT);
	if (id < 0)
	{
		ksft_test_result(0, "shm_owner");
		return ksft_exit();
	}
	rc = syscall(SYS_shmctl, id, IPC_STAT, (long)&st);
	pass = rc == 0 && st.gid == OWNER_GID;
	ksft_test_result(pass, "shm_owner");
	return ksft_exit();
}
