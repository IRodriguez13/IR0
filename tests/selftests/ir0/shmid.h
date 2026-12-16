/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: shmid.h
 * Description: What shmctl(IPC_STAT) fills (Linux struct shmid64_ds), for
 *              tests built with and without a libc.
 */

#pragma once

struct shmid
{
	int key;
	unsigned int uid;
	unsigned int gid;
	unsigned int cuid;
	unsigned int cgid;
	unsigned int mode;
	unsigned short seq;
	unsigned short pad;
	unsigned long unused_perm[2];
	unsigned long segsz;
	long atime;
	long dtime;
	long ctime;
	int cpid;
	int lpid;
	unsigned long nattch;
	unsigned long unused[2];
};
