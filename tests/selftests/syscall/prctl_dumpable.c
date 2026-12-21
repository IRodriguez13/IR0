/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: prctl_dumpable.c
 * Description: PR_SET_DUMPABLE accepts 0 and 1 and rejects 2.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <sys/syscall.h>
#include <unistd.h>

#include "ir0/ksft.h"

#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4

int main(void)
{
	long set0;
	long get0;
	long set1;
	long get1;
	long set2;
	int pass;

	ksft_set_plan(1);
	set0 = syscall(SYS_prctl, PR_SET_DUMPABLE, 0, 0, 0, 0);
	get0 = syscall(SYS_prctl, PR_GET_DUMPABLE, 0, 0, 0, 0);
	set1 = syscall(SYS_prctl, PR_SET_DUMPABLE, 1, 0, 0, 0);
	get1 = syscall(SYS_prctl, PR_GET_DUMPABLE, 0, 0, 0, 0);
	set2 = syscall(SYS_prctl, PR_SET_DUMPABLE, 2, 0, 0, 0);
	pass = set0 == 0 && get0 == 0 && set1 == 0 && get1 == 1 && set2 < 0;
	ksft_test_result(pass, "prctl_dumpable");
	return ksft_exit();
}
