/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tty_jobctrl.c
 * Description: Controlling terminals (Linux drivers/tty/tty_jobctrl.c): the
 *              session a terminal belongs to, its foreground group, and
 *              what happens when either side leaves.
 */

#include "tty_internal.h"
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/open_flags.h>
#include <ir0/paging.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/pid_namespace.h>
#include <ir0/signals.h>

/* Every terminal; grows at boot only. */
static struct tty_struct *tty_list;

void tty_register(struct tty_struct *tty)
{
	tty->next = tty_list;
	tty_list = tty;
}

struct tty_struct *tty_of_session(pid_t sid)
{
	struct tty_struct *tty;
	unsigned long flags;
	int found;

	if (sid <= 0)
		return NULL;
	for (tty = tty_list; tty; tty = tty->next)
	{
		flags = ir0_spin_lock_irqsave(&tty->lock);
		found = tty->session == sid;
		ir0_spin_unlock_irqrestore(&tty->lock, flags);
		if (found)
			return tty;
	}
	return NULL;
}

void tty_session_info(pid_t sid, uint32_t *tty_nr, int32_t *tpgid)
{
	struct tty_struct *tty = tty_of_session(sid);

	*tty_nr = tty ? (uint32_t)tty->dev : 0;
	*tpgid = tty ? (int32_t)tty->pgrp : -1;
}

static int is_session_leader(const struct process *p)
{
	return p->sid == p->tgid;
}

/* Linux proc_set_tty(): @tty is the current session's, if it was nobody's. */
static int tty_claim(struct tty_struct *tty, int steal)
{
	const struct process *self = process_get_current();
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);
	int ret = -EPERM;

	if (!tty->hung_up && (tty->session == 0 || steal))
	{
		tty->session = self->sid;
		tty->pgrp = self->pgid;
		ret = 0;
	}
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return ret;
}

/*
 * Linux tty_open_proc_set_tty(): a session leader without a terminal gets
 * the first one it opens, unless O_NOCTTY or through the names that stand
 * for another terminal (/dev/console, /dev/tty0).
 */
void tty_open_session(const struct file *f, struct tty_struct *tty)
{
	const struct process *self = process_get_current();
	uint32_t dev = f->dev_node->entry.rdev;

	if ((f->flags & IR0_O_NOCTTY) || !file_readable(f) ||
	    dev == IR0_MKDEV(5, 1) || dev == IR0_MKDEV(4, 0) ||
	    !is_session_leader(self) || tty_of_session(self->sid))
		return;
	(void)tty_claim(tty, 0);
}

static int64_t tty_set_ctty(struct tty_struct *tty, unsigned long force)
{
	const struct process *self = process_get_current();
	struct tty_struct *now = tty_of_session(self->sid);

	if (is_session_leader(self) && now == tty)
		return 0;
	if (!is_session_leader(self) || now)
		return -EPERM;
	return tty_claim(tty, force == 1 && capable(CAP_SYS_ADMIN));
}

/* The session of process group @pgrp, or 0 when nobody is in it. */
static pid_t session_of_pgrp(pid_t pgrp)
{
	uint64_t flags = process_registry_lock();
	struct process *p;
	pid_t sid = 0;

	for (p = process_list; p && !sid; p = p->next)
	{
		if (p->pgid == pgrp)
			sid = p->sid;
	}
	process_registry_unlock(flags);
	return sid;
}

static int64_t tty_set_pgrp(struct tty_struct *tty, const void *arg)
{
	pid_t self = process_get_current()->sid;
	unsigned long flags;
	pid_t pgrp;
	pid_t sid;
	int ret = -ENOTTY;

	if (tty_of_session(self) != tty)
		return -ENOTTY;
	if (copy_from_user(&pgrp, arg, sizeof(pgrp)) != 0)
		return -EFAULT;
	if (pgrp < 0)
		return -EINVAL;
	/* The caller's number (its pid namespace) to the kernel's. */
	pgrp = pid_from_vnr(pgrp);
	sid = pgrp ? session_of_pgrp(pgrp) : 0;
	if (sid == 0)
		return -ESRCH;
	if (sid != self)
		return -EPERM;
	flags = ir0_spin_lock_irqsave(&tty->lock);
	if (tty->session == self)
	{
		tty->pgrp = pgrp;
		ret = 0;
	}
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return ret;
}

int64_t tty_session_ioctl(struct tty_struct *tty, uint32_t request, void *arg)
{
	pid_t id;

	switch (request)
	{
	case IR0_TIOCSCTTY:
		return tty_set_ctty(tty, (unsigned long)(uintptr_t)arg);
	case IR0_TIOCSPGRP:
		return tty_set_pgrp(tty, arg);
	case IR0_TIOCGPGRP:
	case IR0_TIOCGSID:
		if (tty_of_session(process_get_current()->sid) != tty)
			return -ENOTTY;
		id = pid_vnr(request == IR0_TIOCGSID ? tty->session : tty->pgrp);
		return copy_to_user(arg, &id, sizeof(id)) ? -EFAULT : 0;
	default:
		return -ENOTTY;
	}
}

/* Take @tty from its session; who hears of it are its leader and group. */
static void tty_disassociate(struct tty_struct *tty, int hang_up)
{
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);
	pid_t session = tty->session;
	pid_t pgrp = tty->pgrp;

	tty->session = 0;
	tty->pgrp = 0;
	if (hang_up)
		tty->hung_up = 1;
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	if (hang_up)
		wake_up(&tty->wait);
	if (hang_up && session > 0)
	{
		(void)send_signal(session, SIGHUP);
		(void)send_signal(session, SIGCONT);
	}
	if (pgrp > 0 && !(hang_up && pgrp == session))
	{
		(void)send_signal_pgrp(pgrp, SIGHUP);
		(void)send_signal_pgrp(pgrp, SIGCONT);
	}
}

void tty_hangup(struct tty_struct *tty)
{
	tty_disassociate(tty, 1);
}

/* Is a task other than @exiting left in process group @pgrp? */
static int pgrp_has_others(pid_t pgrp, const struct process *exiting)
{
	uint64_t flags = process_registry_lock();
	struct process *p;

	for (p = process_list; p; p = p->next)
	{
		if (p != exiting && p->pgid == pgrp)
			break;
	}
	process_registry_unlock(flags);
	return p != NULL;
}

/*
 * Linux disassociate_ctty(1) for a session leader. Any other task: a group
 * that ends is no longer in the foreground, so its number, once reused,
 * does not get this terminal's signals.
 */
void tty_task_exit(struct process *task)
{
	struct tty_struct *tty = tty_of_session(task->sid);
	pid_t pgrp = task->pgid;
	unsigned long flags;

	if (!tty)
		return;
	if (task->task.pid == task->sid)
	{
		tty_disassociate(tty, 0);
		if (tty->ops->session_ended)
			tty->ops->session_ended(tty);
		return;
	}
	if (tty->pgrp != pgrp || pgrp_has_others(pgrp, task))
		return;
	flags = ir0_spin_lock_irqsave(&tty->lock);
	if (tty->pgrp == pgrp)
		tty->pgrp = 0;
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
}
