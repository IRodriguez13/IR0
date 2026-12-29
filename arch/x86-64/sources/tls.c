/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tls.c
 * Description: Thread-local segment descriptors of the GDT, as Linux
 *              arch/x86/kernel/tls.c: set_thread_area(2) and its pair.
 */

#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/process.h>
#include <asm/ldt.h>
#include <asm/segment.h>
#include <string.h>
#include "segment.h"

/* The entry number that asks for a free one. */
#define TLS_ENTRY_ANY	0xffffffffU

static int user_desc_zero(const struct user_desc *info)
{
	static const struct user_desc zero;

	/* The number of the entry is not part of the descriptor. */
	return memcmp(&info->base_addr, &zero.base_addr,
		      sizeof(*info) - offsetof(struct user_desc, base_addr)) == 0;
}

/* Linux tls_desc_okay(): data of 32 bits, present; or what clears it. */
static int tls_desc_okay(const struct user_desc *info)
{
	if (user_desc_empty(info) || user_desc_zero(info))
		return 1;
	return info->seg_32bit && info->contents <= MODIFY_LDT_CONTENTS_STACK &&
	       !info->seg_not_present;
}

int set_new_tls_ia32(struct task *t, const struct user_desc *u_info)
{
	struct user_desc info;

	if (copy_from_user(&info, u_info, sizeof(info)) != 0)
		return -EFAULT;
	/* No free one is looked for: nobody would learn which. */
	if (!tls_desc_okay(&info) || info.entry_number < GDT_ENTRY_TLS_MIN ||
	    info.entry_number > GDT_ENTRY_TLS_MAX)
		return -EINVAL;
	t->arch.tls_array[info.entry_number - GDT_ENTRY_TLS_MIN] =
		user_desc_empty(&info) || user_desc_zero(&info) ?
			0 : user_desc_pack(&info, 0);
	return 0;
}

int64_t sys_set_thread_area(struct user_desc *u_info)
{
	struct task *t = &process_get_current()->task;
	struct user_desc info;
	unsigned int entry;
	uint64_t desc = 0;

	if (copy_from_user(&info, u_info, sizeof(info)) != 0)
		return -EFAULT;
	if (!tls_desc_okay(&info))
		return -EINVAL;
	entry = info.entry_number;
	if (entry == TLS_ENTRY_ANY)
	{
		entry = GDT_ENTRY_TLS_MIN;
		while (t->arch.tls_array[entry - GDT_ENTRY_TLS_MIN] != 0)
		{
			if (++entry > GDT_ENTRY_TLS_MAX)
				return -ESRCH;
		}
		if (copy_to_user(&u_info->entry_number, &entry,
				 sizeof(entry)) != 0)
			return -EFAULT;
	}
	if (entry < GDT_ENTRY_TLS_MIN || entry > GDT_ENTRY_TLS_MAX)
		return -EINVAL;
	if (!user_desc_empty(&info) && !user_desc_zero(&info))
		desc = user_desc_pack(&info, 0);
	segments_set_tls(t, entry, desc);
	return 0;
}

void tls_get_desc(const struct task *t, unsigned int entry,
		  struct user_desc *info)
{
	const uint64_t desc = t->arch.tls_array[entry - GDT_ENTRY_TLS_MIN];

	memset(info, 0, sizeof(*info));
	info->entry_number = entry;
	info->base_addr = (desc >> 16 & 0xffffff) | (desc >> 56) << 24;
	info->limit = (desc & 0xffff) | (desc >> 48 & 0xf) << 16;
	info->read_exec_only = !(desc >> 41 & 1);
	info->contents = desc >> 42 & 3;
	info->seg_not_present = !(desc >> 47 & 1);
	info->useable = desc >> 52 & 1;
	info->lm = desc >> 53 & 1;
	info->seg_32bit = desc >> 54 & 1;
	info->limit_in_pages = desc >> 55 & 1;
}

int64_t sys_get_thread_area(struct user_desc *u_info)
{
	struct user_desc info;
	unsigned int entry;

	if (copy_from_user(&entry, &u_info->entry_number, sizeof(entry)) != 0)
		return -EFAULT;
	if (entry < GDT_ENTRY_TLS_MIN || entry > GDT_ENTRY_TLS_MAX)
		return -EINVAL;
	tls_get_desc(&process_get_current()->task, entry, &info);
	return copy_to_user(u_info, &info, sizeof(info)) != 0 ? -EFAULT : 0;
}
