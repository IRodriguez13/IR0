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
 * Description: console_ioctl(2) (Linux drivers/tty/vt/vt_ioctl.c) for the
 *              one virtual terminal there is: its mode, the keyboard's and
 *              the keymap.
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
#include <ir0/mutex.h>
#include <ir0/paging.h>
#include <ir0/process.h>

#define VT_ACTIVE 1U

static DEFINE_MUTEX(vt_mode_lock);
static struct vt_mode vt_mode = { .mode = VT_AUTO };
/* Read by every write to the console, changed whole. */
static volatile int vt_kd_mode = KD_TEXT;

int vt_is_graphics(void)
{
	return vt_kd_mode == KD_GRAPHICS;
}

static int64_t vt_put(void *arg, const void *value, size_t size)
{
	return copy_to_user(arg, value, size) ? -EFAULT : 0;
}

static int64_t vt_get_state(void *arg)
{
	struct vt_stat st = {
		.v_active = VT_ACTIVE, .v_state = 1U << VT_ACTIVE,
	};

	return vt_put(arg, &st, sizeof(st));
}

static int64_t vt_get_mode(void *arg)
{
	struct vt_mode mode;

	mutex_lock(&vt_mode_lock);
	mode = vt_mode;
	mutex_unlock(&vt_mode_lock);
	return vt_put(arg, &mode, sizeof(mode));
}

static int64_t vt_set_mode(const void *arg)
{
	struct vt_mode mode;

	if (copy_from_user(&mode, arg, sizeof(mode)) != 0)
		return -EFAULT;
	if (mode.mode != VT_AUTO && mode.mode != VT_PROCESS)
		return -EINVAL;
	mutex_lock(&vt_mode_lock);
	vt_mode = mode;
	mutex_unlock(&vt_mode_lock);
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
	unsigned char kbtype = KB_101;
	int n;

	if (vt_changes(request) && !capable(CAP_SYS_TTY_CONFIG) &&
	    tty_of_session(process_get_current()->sid) != tty)
		return -EPERM;
	switch (request)
	{
	case VT_OPENQRY:
		n = VT_ACTIVE;
		return vt_put(arg, &n, sizeof(n));
	case VT_GETSTATE:
		return vt_get_state(arg);
	case VT_GETMODE:
		return vt_get_mode(arg);
	case VT_SETMODE:
		return vt_set_mode(arg);
	case VT_ACTIVATE:
	case VT_WAITACTIVE:
		return value == VT_ACTIVE ? 0 : -ENXIO;
	case VT_DISALLOCATE:
	case VT_RELDISP:
	case KDSETLED:
	case KDMKTONE:
		return 0;
	case KDGKBTYPE:
		return vt_put(arg, &kbtype, sizeof(kbtype));
	case KDGKBMODE:
		n = kbd_get_mode();
		return vt_put(arg, &n, sizeof(n));
	case KDSKBMODE:
		return kbd_set_mode((int)value);
	case KDSKBENT:
		if (!capable(CAP_SYS_TTY_CONFIG))
			return -EPERM;
		return vt_keymap_entry(1, arg);
	case KDGKBENT:
		return vt_keymap_entry(0, arg);
	case KDGETMODE:
		n = vt_kd_mode;
		return vt_put(arg, &n, sizeof(n));
	case KDSETMODE:
		if (value != KD_TEXT && value != KD_GRAPHICS)
			return -EINVAL;
		vt_kd_mode = (int)value;
		return 0;
	default:
		return -ENOTTY;
	}
}
