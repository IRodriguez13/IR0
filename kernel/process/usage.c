/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - What tasks, groups and children used
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: usage.c
 * Description: Sums behind getrusage(2), times(2), wait4(2), the process
 *              CPU clocks and /proc/<pid>/stat.
 */

#include <ir0/clock.h>
#include <ir0/process.h>
#include <linux/resource.h>
#include <string.h>

void task_usage_add(struct task_usage *sum, const struct task_usage *more)
{
	sum->utime += more->utime;
	sum->stime += more->stime;
	sum->nvcsw += more->nvcsw;
	sum->nivcsw += more->nivcsw;
	sum->min_flt += more->min_flt;
	sum->maj_flt += more->maj_flt;
	sum->rchar += more->rchar;
	sum->wchar += more->wchar;
	sum->syscr += more->syscr;
	sum->syscw += more->syscw;
}

int64_t task_io_account(int64_t ret, int write)
{
	process_t *p = process_get_current();

	if (!p)
		return ret;
	if (write)
	{
		p->used.syscw++;
		if (ret > 0)
			p->used.wchar += (uint64_t)ret;
	}
	else
	{
		p->used.syscr++;
		if (ret > 0)
			p->used.rchar += (uint64_t)ret;
	}
	return ret;
}

static void ticks_to_timeval(uint64_t ticks, struct __kernel_old_timeval *tv)
{
	uint64_t us = jiffies_to_usecs(ticks);

	tv->tv_sec = (long)(us / 1000000ULL);
	tv->tv_usec = (long)(us % 1000000ULL);
}

/* The memory and block I/O fields are not tracked and read 0. */
void task_usage_to_rusage(const struct task_usage *usage, struct rusage *ru)
{
	memset(ru, 0, sizeof(*ru));
	ticks_to_timeval(usage->utime, &ru->ru_utime);
	ticks_to_timeval(usage->stime, &ru->ru_stime);
	ru->ru_nvcsw = (long)usage->nvcsw;
	ru->ru_nivcsw = (long)usage->nivcsw;
	ru->ru_minflt = (long)usage->min_flt;
	ru->ru_majflt = (long)usage->maj_flt;
}

void process_group_usage(const process_t *p, struct task_usage *self,
			 struct task_usage *children)
{
	const process_t *leader = find_task_by_vpid(p->tgid);
	const process_t *t;

	if (!leader)
		leader = p;
	if (children)
		*children = leader->children_usage;
	if (!self)
		return;
	*self = leader->ended_usage;
	for (t = process_list; t; t = t->next)
		if (t->tgid == p->tgid)
			task_usage_add(self, &t->used);
}

void process_thread_usage_keep(const process_t *dying)
{
	process_t *leader = find_task_by_vpid(dying->tgid);

	if (leader && leader != dying)
		task_usage_add(&leader->ended_usage, &dying->used);
}
