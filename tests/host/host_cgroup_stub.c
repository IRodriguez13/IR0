/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: host_cgroup_stub.c
 * Description: The cgroup task hooks for host-linked registry.c; the
 *              hierarchy itself is Rust and not linked here.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <sys/types.h>

void cgroup_fork(pid_t pid, pid_t tgid, pid_t parent)
{
	(void)pid;
	(void)tgid;
	(void)parent;
}

void cgroup_exit(pid_t pid)
{
	(void)pid;
}
