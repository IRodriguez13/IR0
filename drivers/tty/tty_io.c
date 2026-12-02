/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty_io.c
 * Description: tty class core: driver registry.
 *
 * Adding a tty driver: implement struct tty_operations, export one
 * struct tty_driver (declared in tty_drivers.h) and list it in the
 * platform's table (tty_drivers_<platform>.c).
 */

#include <ir0/tty.h>
#include <ir0/errno.h>
#include <stddef.h>
#include "tty_drivers.h"

#include <ir0/clock.h>
#include <ir0/console.h>
#include <ir0/kbd.h>

static struct tty_driver *tty_drivers_list;

int tty_register_driver(struct tty_driver *drv)
{
	struct tty_driver **link;

	if (!drv || !drv->name || !drv->ops || !drv->ops->write)
		return -EINVAL;
	for (link = &tty_drivers_list; *link; link = &(*link)->next)
	{
		if (*link == drv)
			return 0;
	}
	drv->next = NULL;
	*link = drv;
	return 0;
}

struct tty_driver *tty_find_driver(short type)
{
	struct tty_driver *drv;

	for (drv = tty_drivers_list; drv; drv = drv->next)
	{
		if (drv->type == type)
			return drv;
	}
	return NULL;
}

int tty_register_drivers(void)
{
	struct tty_driver *const *drv;
	int ret = 0;

	for (drv = tty_drivers; *drv; drv++)
	{
		int rc = tty_register_driver(*drv);

		if (rc != 0 && ret == 0)
			ret = rc;
	}
	return ret;
}

int tty_driver_write(struct tty_driver *drv, int index, const char *buf,
		     size_t len, uint8_t attr)
{
	if (!drv)
		return 0;
	return drv->ops->write(drv, index, buf, len, attr);
}

size_t tty_receive_buf(struct tty_driver *drv, int index, const char *buf,
		       size_t len)
{
	struct n_tty_data *ldata;
	size_t i;

	if (!drv || !buf || len == 0)
		return 0;
	if (drv->ops->ldisc)
	{
		ldata = drv->ops->ldisc(drv, index);
		if (!ldata)
			return 0;
		for (i = 0; i < len; i++)
		{
			if (n_tty_receive_char(ldata, buf[i]) != 0)
				break;
		}
		return i;
	}
	if (drv->type != TTY_DRIVER_TYPE_CONSOLE &&
	    drv->type != TTY_DRIVER_TYPE_SERIAL)
		return 0;
	/* The keyboard ring feeds the console line discipline. */
	for (i = 0; i < len; i++)
		kbd_receive(buf[i]);
	/*
	 * Producer side of the tty wait, as for a key: wake the readers and
	 * let the interrupt return reschedule; never schedule from here.
	 */
	if (ir0_console_wake_readers())
		clock_request_sched_resched();
	return len;
}
