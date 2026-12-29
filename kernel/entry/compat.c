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
#include <kernel/process/process_syscalls.h>
#include <string.h>

/* Longs copied at once: struct rusage has 18. */
#define LONGS_MAX 18U
/* RLIM_INFINITY of the 32-bit ABI, and of its first getrlimit(2). */
#define COMPAT_RLIM_INFINITY 0xffffffffU
#define COMPAT_RLIM_OLD_INFINITY 0x7fffffffU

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

/* A limit past @infinity is that one for the program. */
static int64_t compat_getrlimit(unsigned int resource, void *rlim,
				uint32_t infinity)
{
	uint64_t lim[2];
	uint32_t out[2];
	int64_t ret = do_prlimit(0, resource, NULL, lim);

	if (ret != 0)
		return ret;
	out[0] = lim[0] > infinity ? infinity : (uint32_t)lim[0];
	out[1] = lim[1] > infinity ? infinity : (uint32_t)lim[1];
	return copy_to_user(rlim, out, sizeof(out)) != 0 ? -EFAULT : 0;
}

int64_t compat_sys_old_getrlimit(unsigned int resource, void *rlim)
{
	return compat_getrlimit(resource, rlim, COMPAT_RLIM_OLD_INFINITY);
}

int64_t compat_sys_getrlimit(unsigned int resource, void *rlim)
{
	return compat_getrlimit(resource, rlim, COMPAT_RLIM_INFINITY);
}

int64_t compat_sys_setrlimit(unsigned int resource, const void *rlim)
{
	uint32_t in[2];
	uint64_t lim[2];
	int i;

	if (copy_from_user(in, rlim, sizeof(in)) != 0)
		return -EFAULT;
	for (i = 0; i < 2; i++)
		lim[i] = in[i] == COMPAT_RLIM_INFINITY ? UINT64_MAX : in[i];
	return do_prlimit(0, resource, lim, NULL);
}
