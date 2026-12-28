/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ldt.c
 * Description: The local descriptor table of an address space and
 *              modify_ldt(2) (Linux arch/x86/kernel/ldt.c).
 */

#include <ir0/copy_user.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mm_struct.h>
#include <ir0/process.h>
#include <ir0/smp.h>
#include <ir0/atomic.h>
#include <asm/ldt.h>
#include <asm/mmu.h>
#include <asm/segment.h>
#include <string.h>
#include "gdt.h"
#include "segment.h"

#define MODIFY_LDT_READ		0
#define MODIFY_LDT_WRITE_OLD	1
#define MODIFY_LDT_READ_DEFAULT	2
#define MODIFY_LDT_WRITE	0x11

/* contents == 3: conforming code. */
#define LDT_CONTENTS_CONFORMING	3U
/* What Linux x86-64 says its default LDT takes: all zeros. */
#define DEFAULT_LDT_BYTES	128U

struct ldt_struct
{
	unsigned int nr_entries;
	uint64_t entries[];
};

/*
 * The address space whose LDT each CPU has loaded. A CPU that installs a new
 * table interrupts the others, and those that follow @mm load it.
 */
static const struct mm_struct *cpu_ldt_mm[NR_CPUS];

static void ldt_load(const struct ldt_struct *ldt)
{
	if (ldt)
		gdt_load_ldt(ldt->entries,
			     ldt->nr_entries * LDT_ENTRY_SIZE - 1U);
	else
		gdt_load_ldt(NULL, 0);
}

void ldt_switch(struct mm_struct *mm)
{
	const struct mm_struct **here = &cpu_ldt_mm[cpu_id()];
	const struct ldt_struct *ldt = mm ? mm->context.ldt : NULL;

	/*
	 * Loaded again even when it looks the same: a table freed and another
	 * one made may have the same address and another size.
	 */
	if (ldt || gdt_ldt_loaded())
		ldt_load(ldt);
	*here = mm;
}

uint64_t ldt_descriptor(const struct mm_struct *mm, uint16_t sel)
{
	const struct ldt_struct *ldt = mm ? mm->context.ldt : NULL;

	if (!ldt || (sel >> 3) >= ldt->nr_entries)
		return 0;
	return ldt->entries[sel >> 3];
}

/* On a CPU that may run in @info: use the table it has now. IRQs off. */
static void ldt_flush(void *info)
{
	struct mm_struct *mm = info;

	if (cpu_ldt_mm[cpu_id()] != mm)
		return;
	ldt_load(mm->context.ldt);
	segments_refresh_ldt();
}

static struct ldt_struct *ldt_alloc(unsigned int nr_entries)
{
	struct ldt_struct *ldt;
	size_t size = sizeof(*ldt) + (size_t)nr_entries * LDT_ENTRY_SIZE;

	if (nr_entries > LDT_ENTRIES)
		return NULL;
	ldt = kmalloc(size);
	if (!ldt)
		return NULL;
	memset(ldt, 0, size);
	ldt->nr_entries = nr_entries;
	return ldt;
}

/*
 * Every CPU leaves the old table before it is freed. mm->context.ldt_lock
 * held.
 */
static void ldt_install(struct mm_struct *mm, struct ldt_struct *ldt)
{
	struct ldt_struct *old = mm->context.ldt;
	unsigned long flags;

	/* Its entries first: another CPU may load it from now on. */
	smp_wmb();
	mm->context.ldt = ldt;
	flags = irq_save();
	ldt_flush(mm);
	irq_restore(flags);
	smp_call_function_many(cpu_online_mask(), ldt_flush, mm, 1);
	kfree(old);
}

void mm_context_init(struct mm_struct *mm)
{
	mm->context.ldt = NULL;
	mutex_init(&mm->context.ldt_lock);
}

int mm_context_dup(struct mm_struct *mm, struct mm_struct *old)
{
	struct ldt_struct *ldt;
	int ret = 0;

	mutex_lock(&old->context.ldt_lock);
	if (old->context.ldt)
	{
		ldt = ldt_alloc(old->context.ldt->nr_entries);
		if (ldt)
		{
			memcpy(ldt->entries, old->context.ldt->entries,
			       (size_t)ldt->nr_entries * LDT_ENTRY_SIZE);
			mm->context.ldt = ldt;
		}
		else
		{
			ret = -ENOMEM;
		}
	}
	mutex_unlock(&old->context.ldt_lock);
	return ret;
}

void mm_context_destroy(struct mm_struct *mm)
{
	if (mm->context.ldt)
		ldt_install(mm, NULL);
}

static int64_t read_ldt(void *ptr, unsigned long bytecount)
{
	struct mm_context *ctx = &process_get_current()->mm->context;
	unsigned long size;
	int64_t ret;

	mutex_lock(&ctx->ldt_lock);
	if (!ctx->ldt)
	{
		mutex_unlock(&ctx->ldt_lock);
		return 0;
	}
	if (bytecount > LDT_ENTRY_SIZE * LDT_ENTRIES)
		bytecount = LDT_ENTRY_SIZE * LDT_ENTRIES;
	size = (unsigned long)ctx->ldt->nr_entries * LDT_ENTRY_SIZE;
	if (size > bytecount)
		size = bytecount;
	/* The rest reads as empty descriptors. */
	if (copy_to_user(ptr, ctx->ldt->entries, size) != 0 ||
	    clear_user((char *)ptr + size, bytecount - size) != 0)
		ret = -EFAULT;
	else
		ret = (int64_t)bytecount;
	mutex_unlock(&ctx->ldt_lock);
	return ret;
}

static int64_t read_default_ldt(void *ptr, unsigned long bytecount)
{
	if (bytecount > DEFAULT_LDT_BYTES)
		bytecount = DEFAULT_LDT_BYTES;
	return clear_user(ptr, bytecount) != 0 ? -EFAULT : (int64_t)bytecount;
}

/* The request that clears an entry (Linux LDT_empty()). */
static int user_desc_empty(const struct user_desc *info)
{
	return info->base_addr == 0 && info->limit == 0 &&
	       info->contents == 0 && info->read_exec_only == 1 &&
	       info->seg_32bit == 0 && info->limit_in_pages == 0 &&
	       info->seg_not_present == 1 && info->useable == 0;
}

/*
 * The descriptor of @info (Linux fill_ldt()). Whatever the program asks,
 * S = 1 and DPL = 3 make it a code or data segment of ring 3: no gate, no
 * TSS, nothing of the kernel. L stays 0, or CS would say 32-bit code and the
 * CPU run 64-bit. The accessed bit is set, so the CPU never writes here.
 */
static uint64_t user_desc_pack(const struct user_desc *info, int oldmode)
{
	uint64_t base = info->base_addr;
	uint64_t limit = info->limit;
	uint64_t type = ((info->read_exec_only ^ 1U) << 1) |
			((uint64_t)info->contents << 2) | 1U;

	return (limit & 0xffff) | (base & 0xffffff) << 16 | type << 40 |
	       1ULL << 44 | 3ULL << 45 |
	       (uint64_t)(info->seg_not_present ^ 1U) << 47 |
	       (limit >> 16 & 0xf) << 48 |
	       (uint64_t)(oldmode ? 0 : info->useable) << 52 |
	       (uint64_t)info->seg_32bit << 54 |
	       (uint64_t)info->limit_in_pages << 55 | (base >> 24) << 56;
}

static int64_t write_ldt(const void *ptr, unsigned long bytecount, int oldmode)
{
	struct mm_struct *mm = process_get_current()->mm;
	struct ldt_struct *old;
	struct ldt_struct *ldt;
	struct user_desc info;
	uint64_t desc = 0;
	unsigned int nr;

	if (bytecount != sizeof(info))
		return -EINVAL;
	if (copy_from_user(&info, ptr, sizeof(info)) != 0)
		return -EFAULT;
	if (info.entry_number >= LDT_ENTRIES)
		return -EINVAL;
	if (info.contents == LDT_CONTENTS_CONFORMING &&
	    (oldmode || !info.seg_not_present))
		return -EINVAL;
	if (!(oldmode && !info.base_addr && !info.limit) &&
	    !user_desc_empty(&info))
	{
		/*
		 * As a Linux without CONFIG_X86_16BIT: IRET to a 16-bit stack
		 * leaves bits 16 to 31 of the kernel's RSP in the program's,
		 * and IR0 has no espfix stack to hide them.
		 */
		if (!info.seg_32bit)
			return -EINVAL;
		desc = user_desc_pack(&info, oldmode);
	}

	mutex_lock(&mm->context.ldt_lock);
	old = mm->context.ldt;
	nr = info.entry_number + 1U;
	if (old && old->nr_entries > nr)
		nr = old->nr_entries;
	ldt = ldt_alloc(nr);
	if (!ldt)
	{
		mutex_unlock(&mm->context.ldt_lock);
		return -ENOMEM;
	}
	if (old)
		memcpy(ldt->entries, old->entries,
		       (size_t)old->nr_entries * LDT_ENTRY_SIZE);
	ldt->entries[info.entry_number] = desc;
	ldt_install(mm, ldt);
	mutex_unlock(&mm->context.ldt_lock);
	return 0;
}

/*
 * Linux returns an int here: a 64-bit program reads an error as the 32-bit
 * number, not as -errno in the whole register.
 */
int64_t sys_modify_ldt(int func, void *ptr, unsigned long bytecount)
{
	int64_t ret = -ENOSYS;

	switch (func)
	{
	case MODIFY_LDT_READ:
		ret = read_ldt(ptr, bytecount);
		break;
	case MODIFY_LDT_WRITE_OLD:
		ret = write_ldt(ptr, bytecount, 1);
		break;
	case MODIFY_LDT_READ_DEFAULT:
		ret = read_default_ldt(ptr, bytecount);
		break;
	case MODIFY_LDT_WRITE:
		ret = write_ldt(ptr, bytecount, 0);
		break;
	default:
		break;
	}
	return (int64_t)(uint32_t)ret;
}
