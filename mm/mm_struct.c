/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mm_struct.c
 * Description: mm_struct refcount and process bind/share helpers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/compat.h>
#include <ir0/file.h>
#include <ir0/process.h>
#include <asm/pgtable.h>
#include <ir0/vma.h>
#include <mm/mmap.h>
#include <ir0/kmem.h>
#include <ir0/oops.h>
#include <ir0/mm_struct.h>
#include <ir0/oom.h>
#include <ir0/tlb.h>
#include <string.h>

mm_struct_t *mm_create(void)
{
	mm_struct_t *mm;

	mm = kmalloc(sizeof(*mm));
	if (!mm)
		return NULL;

	memset(mm, 0, sizeof(*mm));
	refcount_set(&mm->refcount, 1);
	init_rwsem(&mm->mmap_lock);
	mutex_init(&mm->page_table_lock);
	mm_context_init(mm);
	mm->task_size = mm_user_va_end();
	return mm;
}

mm_struct_t *mm_get(mm_struct_t *mm)
{
	if (!mm)
		return NULL;

	refcount_inc(&mm->refcount);
	return mm;
}

mm_struct_t *get_task_mm(process_t *p)
{
	unsigned long flags = task_lock(p);
	mm_struct_t *mm = mm_get(p->mm);

	task_unlock(p, flags);
	return mm;
}

void mm_put(mm_struct_t *mm)
{
	if (!mm)
		return;

	if (!refcount_dec_and_test(&mm->refcount))
		return;

	mm_context_destroy(mm);
	if (mm->page_directory && mm->owns_tables)
	{
		(void)process_unmap_user_pages_all(mm->page_directory);
		mm_destroy_user_root(mm->page_directory);
		mm->page_directory = NULL;
	}
	if (mm->oom_victim)
		exit_oom_victim();
	/* After the pages: the last mapping of a file writes them back. */
	vma_free_list(mm->mmap_list);
	if (mm->exe_file)
		fput(mm->exe_file);
	kfree(mm);
}

int mm_users(const mm_struct_t *mm)
{
	if (!mm)
		return 0;

	return refcount_read(&mm->refcount);
}

void mm_init_root(mm_struct_t *mm, uint64_t *root, int owns_tables)
{
	if (!mm)
		return;
	mm->page_directory = root;
	mm->owns_tables = owns_tables ? 1 : 0;
}

void process_mm_bind(process_t *p, mm_struct_t *mm)
{
	unsigned long flags;

	if (!p)
		return;
	flags = task_lock(p);
	p->mm = mm;
	task_unlock(p, flags);
	if (mm && mm->page_directory)
		task_set_mm_root(&p->task,
				 (uint64_t)virt_to_phys(mm->page_directory));
}

int process_mm_share(process_t *child, process_t *parent)
{
	mm_struct_t *mm;

	if (!child || !parent)
		return -EINVAL;

	mm = parent->mm;
	if (!mm)
		return -EINVAL;

	(void)mm_get(mm);
	process_mm_bind(child, mm);
	return 0;
}

void process_mm_set_mmap_list(process_t *p, struct mmap_region *list)
{
	if (!p || !p->mm)
		return;
	p->mm->mmap_list = list;
	vma_tree_build(p->mm);
}

int process_mm_owns_tables(const process_t *p)
{
	mm_struct_t *mm;

	if (!p)
		return 0;
	mm = p->mm;
	if (!mm)
		return 0;
	return (mm->owns_tables && refcount_read(&mm->refcount) == 1) ? 1 : 0;
}

int process_mm_ok(const process_t *p)
{
	return (p && p->mm) ? 1 : 0;
}

int mm_is_compat(const mm_struct_t *mm)
{
	return mm->task_size == COMPAT_TASK_SIZE;
}

size_t mm_auxv(const mm_struct_t *mm, void *to)
{
	const size_t word = mm_is_compat(mm) ? sizeof(uint32_t) :
					       sizeof(uint64_t);
	uint8_t *out = to;
	size_t n = 0;
	size_t i;

	if (mm->saved_auxv[0] == 0)
		return 0;
	/* Little endian: the low half of a value is its first bytes. */
	do
	{
		for (i = 0; i < 2; i++)
			memcpy(out + (n + i) * word, &mm->saved_auxv[n + i],
			       word);
		n += 2;
	} while (mm->saved_auxv[n - 2] != 0 && n < 2 * MM_SAVED_AUXV_PAIRS);
	return n * word;
}
