/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: compat.c
 * Description: Structures in the memory of a program of either ABI (Linux kernel/compat.c).
 */

#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <string.h>

/* Longs copied at once: struct rusage has 18. */
#define LONGS_MAX 18U

int copy_longs_to_user(void *to, const void *from, unsigned int n)
{
	const long *longs = from;
	int32_t narrow[LONGS_MAX];
	unsigned int i;

	if (!in_compat_syscall())
		return copy_to_user(to, from, n * sizeof(long)) != 0 ? -EFAULT : 0;
	if (n > LONGS_MAX)
		return -EFAULT;
	for (i = 0; i < n; i++)
		narrow[i] = (int32_t)longs[i];
	return copy_to_user(to, narrow, n * sizeof(narrow[0])) != 0 ? -EFAULT : 0;
}

int copy_longs_from_user(void *to, const void *from, unsigned int n)
{
	long *longs = to;
	int32_t narrow[LONGS_MAX];
	unsigned int i;

	if (!in_compat_syscall())
		return copy_from_user(to, from, n * sizeof(long)) != 0 ? -EFAULT : 0;
	if (n > LONGS_MAX ||
	    copy_from_user(narrow, from, n * sizeof(narrow[0])) != 0)
		return -EFAULT;
	for (i = 0; i < n; i++)
		longs[i] = narrow[i];
	return 0;
}

int get_sigevent(struct ksigevent *ev, const void *uev)
{
	struct compat_sigevent cev;

	if (!in_compat_syscall())
		return copy_from_user(ev, uev, sizeof(*ev)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&cev, uev, sizeof(cev)) != 0)
		return -EFAULT;
	memset(ev, 0, sizeof(*ev));
	ev->value = cev.value;
	ev->signo = cev.signo;
	ev->notify = cev.notify;
	ev->tid = cev.tid;
	return 0;
}
