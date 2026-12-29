/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: domains.c
 * Description: Explicit clone/init for process credential/signal/MM domains.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_internal.h"
#include <ir0/process_domains.h>
#include <ir0/clone.h>
#include <ir0/errno.h>
#include <ir0/ktm/fault.h>
#include <ir0/user_namespace.h>
#include <string.h>

static struct sighand_struct *sighand_alloc_default(void)
{
	struct sighand_struct *hand;

	hand = kmalloc(sizeof(*hand));
	if (!hand)
		return NULL;
	memset(hand, 0, sizeof(*hand));
	refcount_set(&hand->refcount, 1);
	init_waitqueue_head(&hand->signalfd_wqh);
	return hand;
}

static struct sighand_struct *sighand_alloc_copy(const struct sighand_struct *src)
{
	struct sighand_struct *hand;

	if (!src)
		return NULL;
	hand = kmalloc(sizeof(*hand));
	if (!hand)
		return NULL;
	memcpy(hand, src, sizeof(*hand));
	refcount_set(&hand->refcount, 1);
	init_waitqueue_head(&hand->signalfd_wqh);
	return hand;
}

static struct sighand_struct *sighand_get(struct sighand_struct *hand)
{
	if (!hand)
		return NULL;
	refcount_inc(&hand->refcount);
	return hand;
}

static void sighand_put(struct sighand_struct *hand)
{
	if (!hand)
		return;
	if (refcount_dec_and_test(&hand->refcount))
		kfree(hand);
}

static int sighand_users(const struct sighand_struct *hand)
{
	if (!hand)
		return 0;
	return refcount_read(&hand->refcount);
}

int process_signals_init(process_t *p)
{
	if (!p)
		return -EINVAL;
	p->signal_mask = 0;
	p->signal_mask_saved = 0;
	p->signal_mask_saved_valid = 0;
	p->saved_sigmask = 0;
	p->restore_sigmask = 0;
	p->signal_frame_sp = 0;
	p->sighand = NULL;
	if (signals_task_init(p, NULL, 0) < 0)
		return -ENOMEM;
	p->sighand = sighand_alloc_default();
	if (!p->sighand)
		return -ENOMEM;
	return 0;
}

void process_signals_drop(process_t *p)
{
	struct sighand_struct *hand;
	struct signal_struct *sig;
	uint64_t flags;

	if (!p)
		return;
	/* Senders look at both under this lock: they find them whole or gone. */
	flags = process_registry_lock();
	signal_retarget_shared(p);
	sig = signals_task_release(p);
	hand = p->sighand;
	p->sighand = NULL;
	process_registry_unlock(flags);
	signal_struct_free(sig);
	sighand_put(hand);
}

int process_signals_unshare(process_t *p)
{
	struct sighand_struct *old;
	struct sighand_struct *copy;
	uint64_t flags;

	if (!p || !p->sighand)
		return -EINVAL;
	if (sighand_users(p->sighand) <= 1)
		return 0;
	copy = sighand_alloc_copy(p->sighand);
	if (!copy)
		return -ENOMEM;
	/* A sender on another CPU looks at it with this lock held. */
	flags = process_registry_lock();
	old = p->sighand;
	p->sighand = copy;
	process_registry_unlock(flags);
	sighand_put(old);
	return 0;
}

int process_unshare_check(process_t *p, unsigned long flags)
{
	if ((flags & (CLONE_THREAD | CLONE_SIGHAND | CLONE_VM)) &&
	    p->signal && p->signal->refcount > 1)
		return -EINVAL;
	if ((flags & (CLONE_SIGHAND | CLONE_VM)) && sighand_users(p->sighand) > 1)
		return -EINVAL;
	if ((flags & CLONE_VM) && p->mm && mm_users(p->mm) > 1)
		return -EINVAL;
	return 0;
}

int process_cred_clone(process_t *dst, const process_t *src)
{
	if (!dst || !src)
		return -EINVAL;

	dst->user_ns = get_user_ns(src->user_ns);
	dst->uid = src->uid;
	dst->gid = src->gid;
	dst->euid = src->euid;
	dst->egid = src->egid;
	dst->suid = src->suid;
	dst->sgid = src->sgid;
	dst->umask = src->umask;
	dst->ngroups = src->ngroups;
	memcpy(dst->groups, src->groups, sizeof(dst->groups));
	dst->no_new_privs = src->no_new_privs;
	dst->dumpable = src->dumpable;
	dst->cap_inheritable = src->cap_inheritable;
	dst->cap_permitted = src->cap_permitted;
	dst->cap_effective = src->cap_effective;
	dst->cap_bset = src->cap_bset;
	dst->cap_ambient = src->cap_ambient;
	dst->securebits = src->securebits;
	dst->at_secure = src->at_secure;
	return 0;
}

int process_signals_clone(process_t *dst, const process_t *src,
			  unsigned long flags)
{
	if (!dst || !src)
		return -EINVAL;

	dst->signal_mask = src->signal_mask;
	dst->signal_mask_saved = 0;
	dst->signal_mask_saved_valid = 0;
	dst->signal_frame_sp = 0;
	/*
	 * Alternate signal stack is per task. fork copies it. A thread that
	 * shares the address space must not deliver onto the parent's stack.
	 */
	if ((flags & (CLONE_VM | CLONE_VFORK)) == CLONE_VM)
	{
		dst->sas_ss_sp = 0;
		dst->sas_ss_size = 0;
		dst->sas_ss_flags = SS_DISABLE;
	}
	else
	{
		dst->sas_ss_sp = src->sas_ss_sp;
		dst->sas_ss_size = src->sas_ss_size;
		dst->sas_ss_flags = src->sas_ss_flags;
	}
	dst->saved_sigmask = 0;
	dst->restore_sigmask = 0;
	/* The child waits on nothing yet: the parent's queued entries stay its own. */
	dst->wait_entries = NULL;
	dst->sighand = NULL;
	/*
	 * Nothing pending; a thread joins its creator's group (CLONE_THREAD).
	 * A new group has no interval timers: Linux does not inherit them.
	 */
	if (signals_task_init(dst, src, flags) < 0)
		return -ENOMEM;
	/*
	 * Linux CLONE_SIGHAND: one table, later sigaction in either task is
	 * visible to the other. Pending signals and both masks stay above,
	 * on the task. Without the flag the child gets a private copy.
	 */
	if (flags & CLONE_SIGHAND)
	{
		if (!sighand_get(src->sighand))
			return -EINVAL;
		dst->sighand = src->sighand;
		return 0;
	}
	dst->sighand = sighand_alloc_copy(src->sighand);
	if (!dst->sighand)
		return -ENOMEM;
	/* Linux copy_sighand(): clone3(CLONE_CLEAR_SIGHAND) starts at default. */
	if (flags & CLONE_CLEAR_SIGHAND)
		flush_signal_handlers(dst);
	return 0;
}

void process_sighand_flush(process_t *owner, int sig)
{
	process_t *p;

	for (p = process_list; p; p = p->next)
	{
		if (p->sighand == owner->sighand)
			signal_flush(p, SIGNAL_MASK(sig));
	}
}

int process_rel_init_child(process_t *child, const process_t *parent,
			   pid_t child_pid)
{
	if (!child || !parent)
		return -EINVAL;

	child->task.pid = child_pid;
	child->tgid = child_pid;
	child->ppid = parent->tgid;
	child->parent_tid = parent->task.pid;
	child->sid = parent->sid;
	child->pgid = parent->pgid;
	sched_fork(child, parent);
	child->mode = parent->mode;
	child->personality = parent->personality;
	return 0;
}

int process_mm_cursor_clone(process_t *dst, const process_t *src)
{
	/*
	 * Cursors live only in mm_struct. Child gets a fresh mm in
	 * fork_child_mm_create() which copies heap/stack/mmap_base from parent.
	 */
	if (!dst || !src)
		return -EINVAL;
	dst->mm = NULL;
	return 0;
}

int process_session_attrs_clone(process_t *dst, const process_t *src)
{
	if (!dst || !src)
		return -EINVAL;

	memcpy(dst->comm, src->comm, sizeof(dst->comm));
	/* A fork runs the parent's image until it execs. */
	if (process_set_exe_path(dst, src->exe_path) != 0)
		return -ENOMEM;
	memcpy(dst->rlimits, src->rlimits, sizeof(dst->rlimits));
	dst->robust_list = src->robust_list;
	if (process_saved_environ_clone(dst, src) != 0)
		return -ENOMEM;
	/* Leaves the environ copy behind: the caller's destructor owns it. */
	if (KTM_FAULT_HIT("process.fork_cmdline"))
		return -ENOMEM;
	return process_saved_cmdline_clone(dst, src);
}
