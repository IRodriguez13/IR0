/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vt_ioctl.c
 * Description: console_ioctl(2) (Linux drivers/tty/vt/vt_ioctl.c) for
 *              the virtual consoles: which one is on the screen and how it
 *              is switched, each one's mode and its keyboard's, the keymap.
 */

#include "../tty_internal.h"
#include <linux/kd.h>
#include <linux/keyboard.h>
#include <linux/vt.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kbd.h>
#include <ir0/keymap.h>
#include <ir0/paging.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <ir0/vt.h>
#include <ir0/wait.h>

/* How a console is switched (Linux vc_data vt_mode, vt_pid, vt_newvt). */
struct vt_switch_state
{
	struct vt_mode mode;
	pid_t pid;	/* the VT_PROCESS owner, who did VT_SETMODE */
	int newvt;	/* the console asked for while it releases, or -1 */
};

/* Guards vt_switching. Safe from interrupt context (the keyboard). */
static ir0_spinlock_t vt_switch_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
/* VT_WAITACTIVE sleepers (Linux vt_event_waitqueue). */
static wait_queue_head_t vt_activate_wait = WAIT_QUEUE_HEAD_INIT;
static struct vt_switch_state vt_switching[VT_NR_CONSOLES] = {
	[0 ... VT_NR_CONSOLES - 1] = { .mode = { .mode = VT_AUTO },
				       .newvt = -1 },
};
/* Read by every write to a console, changed whole. */
static volatile int vt_kd_mode[VT_NR_CONSOLES];

int vt_is_graphics(unsigned int console)
{
	return console < VT_NR_CONSOLES && vt_kd_mode[console] == KD_GRAPHICS;
}

static unsigned int vt_of(const struct tty_struct *tty)
{
	return IR0_MINOR(tty->dev) - 1U;
}

/* Linux reset_vc(): VT_AUTO, text and a translating keyboard. */
static void reset_vc(unsigned int console)
{
	unsigned long flags = ir0_spin_lock_irqsave(&vt_switch_lock);

	vt_switching[console].mode = (struct vt_mode){ .mode = VT_AUTO };
	vt_switching[console].pid = 0;
	vt_switching[console].newvt = -1;
	vt_kd_mode[console] = KD_TEXT;
	ir0_spin_unlock_irqrestore(&vt_switch_lock, flags);
	(void)kbd_set_mode(console, K_XLATE);
}

/*
 * Linux complete_change_console(): @console comes to the screen; its
 * VT_PROCESS owner is told, and one that is gone gives it back to VT_AUTO.
 */
static void complete_change_console(unsigned int console)
{
	unsigned long flags;
	pid_t pid = 0;
	int sig = 0;

	vt_switch(console);
	flags = ir0_spin_lock_irqsave(&vt_switch_lock);
	if (vt_switching[console].mode.mode == VT_PROCESS)
	{
		pid = vt_switching[console].pid;
		sig = vt_switching[console].mode.acqsig;
	}
	ir0_spin_unlock_irqrestore(&vt_switch_lock, flags);
	if (pid && send_signal(pid, sig) != 0)
		reset_vc(console);
	wake_up(&vt_activate_wait);
}

void set_console(unsigned int console)
{
	unsigned int fg = vt_foreground();
	unsigned long flags;
	pid_t pid = 0;
	int sig = 0;

	if (console == fg || !vt_allocated(console))
		return;
	flags = ir0_spin_lock_irqsave(&vt_switch_lock);
	if (vt_switching[fg].mode.mode == VT_PROCESS)
	{
		vt_switching[fg].newvt = (int)console;
		pid = vt_switching[fg].pid;
		sig = vt_switching[fg].mode.relsig;
	}
	ir0_spin_unlock_irqrestore(&vt_switch_lock, flags);
	if (pid)
	{
		/* Its owner answers with VT_RELDISP. */
		if (send_signal(pid, sig) == 0)
			return;
		reset_vc(fg);
	}
	if (vt_kd_mode[fg] == KD_GRAPHICS)
		return;
	complete_change_console(console);
}

/* Linux vt_reldisp(): the VT_PROCESS owner of @console answers. */
static int64_t vt_reldisp(unsigned int console, unsigned long swtch)
{
	struct vt_switch_state *vs = &vt_switching[console];
	unsigned long flags = ir0_spin_lock_irqsave(&vt_switch_lock);
	int64_t ret = 0;
	int next = -1;

	if (vs->mode.mode != VT_PROCESS)
		ret = -EINVAL;
	else if (vs->newvt < 0)
		ret = swtch == VT_ACKACQ ? 0 : -EINVAL;	/* switched to */
	else if (swtch != 0)
		next = vs->newvt;			/* released */
	if (ret == 0)
		vs->newvt = -1;				/* or refused */
	ir0_spin_unlock_irqrestore(&vt_switch_lock, flags);
	if (next >= 0)
		complete_change_console((unsigned int)next);
	return ret;
}

static int vt_active_ready(void *arg, poll_table *pt)
{
	poll_wait(NULL, &vt_activate_wait, pt);
	return vt_foreground() == *(const unsigned int *)arg;
}

static int64_t vt_put(void *arg, const void *value, size_t size)
{
	return copy_to_user(arg, value, size) ? -EFAULT : 0;
}

static int64_t vt_get_state(void *arg)
{
	struct vt_stat st = { .v_active = (unsigned short)(vt_foreground() + 1U) };
	unsigned short mask;
	unsigned int i;

	/* Bit n is /dev/tty<n>, for the consoles a short has a bit for. */
	for (i = 0, mask = 2; i < VT_NR_CONSOLES && mask; i++, mask <<= 1)
	{
		if (vt_in_use(i))
			st.v_state |= mask;
	}
	return vt_put(arg, &st, sizeof(st));
}

/* Linux VT_OPENQRY: the first console nobody has open, or -1. */
static int64_t vt_open_query(void *arg)
{
	unsigned int i;
	int n = -1;

	for (i = 0; i < VT_NR_CONSOLES; i++)
	{
		if (!vt_in_use(i))
		{
			n = (int)i + 1;
			break;
		}
	}
	return vt_put(arg, &n, sizeof(n));
}

static int64_t vt_get_mode(unsigned int console, void *arg)
{
	unsigned long flags = ir0_spin_lock_irqsave(&vt_switch_lock);
	struct vt_mode mode = vt_switching[console].mode;

	ir0_spin_unlock_irqrestore(&vt_switch_lock, flags);
	return vt_put(arg, &mode, sizeof(mode));
}

static int64_t vt_set_mode(unsigned int console, const void *arg)
{
	struct vt_mode mode;
	unsigned long flags;

	if (copy_from_user(&mode, arg, sizeof(mode)) != 0)
		return -EFAULT;
	if (mode.mode != VT_AUTO && mode.mode != VT_PROCESS)
		return -EINVAL;
	/* Linux ignores frsig; no switch is pending any more. */
	mode.frsig = 0;
	flags = ir0_spin_lock_irqsave(&vt_switch_lock);
	vt_switching[console].mode = mode;
	vt_switching[console].pid = process_get_current()->tgid;
	vt_switching[console].newvt = -1;
	ir0_spin_unlock_irqrestore(&vt_switch_lock, flags);
	return 0;
}

/* /dev/tty<value> exists: 0 is not one, and there are VT_NR_CONSOLES. */
static int vt_number(unsigned long value, unsigned int *console)
{
	if (value == 0 || value > VT_NR_CONSOLES)
		return 0;
	*console = (unsigned int)value - 1U;
	return 1;
}

static int64_t vt_activate(unsigned long value)
{
	unsigned int console;
	int ret;

	if (!vt_number(value, &console))
		return -ENXIO;
	ret = vt_allocate(console);
	if (ret != 0)
		return ret;
	set_console(console);
	return 0;
}

static int64_t vt_wait_active(unsigned long value)
{
	unsigned int console;

	if (!vt_number(value, &console))
		return -ENXIO;
	if (poll_wait_until(vt_active_ready, &console, (uint64_t)-1) < 0)
		return -ERESTARTSYS;
	return 0;
}

/* Linux VT_DISALLOCATE: the memory stays, nobody can tell. */
static int64_t vt_disallocate(unsigned long value)
{
	unsigned int console;

	if (value == 0)
		return 0;
	if (value > MAX_NR_CONSOLES)
		return -ENXIO;
	if (vt_number(value, &console) &&
	    (vt_in_use(console) || console == vt_foreground()))
		return -EBUSY;
	return 0;
}

static int64_t vt_keymap_entry(int set, void *arg)
{
	struct kbentry ent;
	struct kbentry *user = arg;

	if (copy_from_user(&ent, arg, sizeof(ent)) != 0)
		return -EFAULT;
	if (set)
		return keymap_set_entry(ent.kb_table, ent.kb_index,
					ent.kb_value);
	ent.kb_value = keymap_get_entry(ent.kb_table, ent.kb_index);
	return vt_put(&user->kb_value, &ent.kb_value, sizeof(ent.kb_value));
}

/* Requests that change the terminal: its own session, or the capability. */
static int vt_changes(uint32_t request)
{
	switch (request)
	{
	case KDSETMODE:
	case KDSKBMODE:
	case KDMKTONE:
	case VT_SETMODE:
	case VT_ACTIVATE:
	case VT_WAITACTIVE:
	case VT_RELDISP:
		return 1;
	default:
		return 0;
	}
}

int64_t vt_ioctl(struct tty_struct *tty, uint32_t request, void *arg)
{
	unsigned long value = (unsigned long)(uintptr_t)arg;
	unsigned int console = vt_of(tty);
	unsigned char kbtype = KB_101;
	int n;

	if (vt_changes(request) && !capable(CAP_SYS_TTY_CONFIG) &&
	    tty_of_session(process_get_current()->sid) != tty)
		return -EPERM;
	switch (request)
	{
	case VT_OPENQRY:
		return vt_open_query(arg);
	case VT_GETSTATE:
		return vt_get_state(arg);
	case VT_GETMODE:
		return vt_get_mode(console, arg);
	case VT_SETMODE:
		return vt_set_mode(console, arg);
	case VT_ACTIVATE:
		return vt_activate(value);
	case VT_WAITACTIVE:
		return vt_wait_active(value);
	case VT_RELDISP:
		return vt_reldisp(console, value);
	case VT_DISALLOCATE:
		return vt_disallocate(value);
	case KDSETLED:
	case KDMKTONE:
		return 0;
	case KDGKBTYPE:
		return vt_put(arg, &kbtype, sizeof(kbtype));
	case KDGKBMODE:
		n = kbd_get_mode(console);
		return vt_put(arg, &n, sizeof(n));
	case KDSKBMODE:
		return kbd_set_mode(console, (int)value);
	case KDSKBENT:
		if (!capable(CAP_SYS_TTY_CONFIG))
			return -EPERM;
		return vt_keymap_entry(1, arg);
	case KDGKBENT:
		return vt_keymap_entry(0, arg);
	case KDGETMODE:
		n = vt_kd_mode[console];
		return vt_put(arg, &n, sizeof(n));
	case KDSETMODE:
		if (value != KD_TEXT && value != KD_GRAPHICS)
			return -EINVAL;
		vt_kd_mode[console] = (int)value;
		return 0;
	default:
		return -ENOTTY;
	}
}
