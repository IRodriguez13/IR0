/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: seccomp.h
 * Description: Secure computing: which system calls a task may make (Linux
 *              kernel/seccomp.c).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct process;
struct seccomp_filter;

/*
 * What a task has of it (Linux struct seccomp). Written by the task itself,
 * or by a thread of its process that synchronizes them (SECCOMP_FILTER_FLAG_
 * TSYNC), with the registry lock held. The task reads @mode and @filter
 * without it, once it saw SYSCALL_WORK_SECCOMP.
 */
struct seccomp
{
	int mode;			/* SECCOMP_MODE_* */
	int filter_count;
	bool released;			/* it exits: no filter any more */
	struct seccomp_filter *filter;	/* the last one installed */
};

/* seccomp(2), and prctl(2) with PR_GET_SECCOMP and PR_SET_SECCOMP. */
int64_t sys_seccomp(unsigned int op, unsigned int flags, void *uargs);
int64_t prctl_get_seccomp(void);
int64_t prctl_set_seccomp(unsigned long mode, void *filter);

/*
 * The system call in the frame of current @p, before it runs (Linux
 * __secure_computing()). Nonzero: it must not run, and the frame has its
 * result. Does not return when the call ends the task.
 */
int seccomp_syscall_enter(struct process *p);

/*
 * PTRACE_SECCOMP_GET_FILTER and _GET_METADATA, of stopped @t: the filter @off,
 * of which 0 is the first installed. The number of its instructions, which go
 * to @uinsns unless that is NULL; the bytes of the struct seccomp_metadata at
 * @umeta, of @size bytes, that were written.
 */
int64_t seccomp_get_filter(struct process *t, uint64_t off, void *uinsns);
int64_t seccomp_get_metadata(struct process *t, uint64_t size, void *umeta);

/* The seccomp state of @parent for its new @child. Registry lock held. */
void copy_seccomp(struct process *child, const struct process *parent);
/* @p, which ends or never ran, lets go of its filters. */
void seccomp_filter_release(struct process *p);

/*
 * The classic BPF programs of the filters (kernel/process/seccomp_bpf.rs).
 * Make one from the @len instructions at user address @insns: 0, -EINVAL,
 * -EFAULT or -ENOMEM.
 */
struct seccomp_prog;
int seccomp_prog_create(uint64_t insns, size_t len, struct seccomp_prog **out);
/* What it returns for the struct seccomp_data @data: SECCOMP_RET_*. */
uint32_t seccomp_prog_run(const struct seccomp_prog *prog, const void *data);
/* Its instructions to user address @insns: 0 or -EFAULT. */
int seccomp_prog_to_user(const struct seccomp_prog *prog, uint64_t insns);
void seccomp_prog_free(struct seccomp_prog *prog);
