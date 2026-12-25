/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: utsname.c
 * Description: Runtime uname(2) version/nodename from live kernel state.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/utsname.h>
#include <ir0/version.h>
#include <ir0/sched.h>
#include <ir0/errno.h>
#include <ir0/spinlock.h>
#include <config.h>
#include <string.h>

/*
 * Absolute value supplied by the linker for every concrete kernel image.
 * It is read through a data word: a PC-relative reference cannot reach a
 * small absolute value from a kernel linked in the upper half.
 */
extern char ir0_build_number[];
static char *const volatile ir0_build_number_ref = ir0_build_number;

void ir0_utsname_fill_version(char *dst, size_t n)
{
	const char *cpu_mode;
	const char *sched_name;
	const char *sched_label;

	if (!dst || n == 0)
		return;

	/*
	 * Linux UTS_VERSION: "SMP" says how the kernel was built, whatever
	 * number of CPUs this boot found.
	 */
	cpu_mode = CONFIG_SMP ? "SMP" : "UP";

	/*
	 * Label the scheduler that is actually linked. Unknown names pass
	 * through; only a missing name stays RR.
	 */
	sched_name = sched_policy_name();
	if (!sched_name)
		sched_label = "RR";
	else if (strcmp(sched_name, "priority") == 0)
		sched_label = "Priority";
	else if (strcmp(sched_name, "round_robin") == 0)
		sched_label = "RR";
	else if (strcmp(sched_name, "cfs") == 0)
		sched_label = "CFS";
	else
		sched_label = sched_name;

	/*
	 * Linux exposes the build identity in the uname version field; the
	 * IR0 version lives here, the release is IR0_UTS_RELEASE.
	 */
	snprintf(dst, n, "#%lu IR0 %s %s %s %s",
		 (unsigned long)(uintptr_t)ir0_build_number_ref,
		 IR0_VERSION_STRING, cpu_mode, sched_label, IR0_BUILD_DATE);
	dst[n - 1] = '\0';
}

/*
 * Linux init_uts_ns: the names sethostname(2), setdomainname(2) and
 * /proc/sys/kernel set, under one lock.
 */
static char uts_nodename[_UTSNAME_LENGTH] = "unix";
static char uts_domainname[_UTSNAME_LENGTH] = "(none)";
static ir0_spinlock_t uts_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static char *uts_field_store(enum uts_field field)
{
	return field == UTS_DOMAINNAME ? uts_domainname : uts_nodename;
}

void uts_get(enum uts_field field, char *dst, size_t n)
{
	unsigned long flags;

	if (!dst || n == 0)
		return;
	flags = ir0_spin_lock_irqsave(&uts_lock);
	snprintf(dst, n, "%s", uts_field_store(field));
	ir0_spin_unlock_irqrestore(&uts_lock, flags);
}

int uts_set(enum uts_field field, const char *name, size_t len)
{
	char *store = uts_field_store(field);
	unsigned long flags;

	if (len >= _UTSNAME_LENGTH)
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&uts_lock);
	memcpy(store, name, len);
	memset(store + len, 0, _UTSNAME_LENGTH - len);
	ir0_spin_unlock_irqrestore(&uts_lock, flags);
	return 0;
}

int uts_proc_read(enum uts_field field, char *buf, size_t count)
{
	char name[_UTSNAME_LENGTH];
	int len;

	if (!buf || count == 0)
		return -EINVAL;
	uts_get(field, name, sizeof(name));
	len = snprintf(buf, count, "%s\n", name);
	if (len < 0)
		return -EIO;
	return len >= (int)count ? (int)count - 1 : len;
}

int uts_proc_write(enum uts_field field, const char *buf, size_t count)
{
	size_t len = 0;
	int ret;

	if (!buf)
		return -EINVAL;
	while (len < count && buf[len] != '\n' && buf[len] != '\0')
		len++;
	if (len >= _UTSNAME_LENGTH)
		len = _UTSNAME_LENGTH - 1;
	ret = uts_set(field, buf, len);
	return ret < 0 ? ret : (int)count;
}
