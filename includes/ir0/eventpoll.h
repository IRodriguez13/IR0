/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: eventpoll.h
 * Description: What the file core tells epoll (Linux <linux/eventpoll.h>).
 */

#pragma once

#include <ir0/file.h>

/* The last reference to @f is gone: end every epoll watch of it. May sleep. */
void eventpoll_release_file(struct file *f);

/* Linux eventpoll_release(): __fput() calls it before ->release(). */
static inline void eventpoll_release(struct file *f)
{
	if (f->f_ep)
		eventpoll_release_file(f);
}
