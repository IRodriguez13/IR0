/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: segment.c
 * Description: The user's DS, ES, FS and GS and the bases of the last two.
 *
 * The kernel uses none of the four selectors, so they stay the program's
 * from its entry to its return and change with the task (Linux
 * __switch_to()). FS and GS have a base of their own too, which
 * arch_prctl(2) sets and a program cannot (CR4.FSGSBASE is off): it counts
 * while the selector is null, and a selector that is not brings its
 * descriptor's. The base of FS is process_t's TLS pointer.
 */

#include <ir0/copy_user.h>
#include <ir0/elf_core.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/mm_struct.h>
#include <ir0/process.h>
#include <ir0/tls.h>
#include <string.h>
#include <asm/mmu.h>
#include <asm/msr.h>
#include <asm/prctl.h>
#include <asm/segment.h>
#include "gdt.h"
#include "segment.h"

#define MSR_IA32_FS_BASE	0xC0000100U
/* In the kernel, after SWAPGS: the user GS base. */
#define MSR_IA32_KERNEL_GS_BASE	0xC0000102U

/* Fields of a descriptor. */
#define DESC_TYPE_WRITABLE	(1ULL << 41)	/* data: write, code: read */
#define DESC_TYPE_CONFORMING	(1ULL << 42)
#define DESC_TYPE_CODE		(1ULL << 43)
#define DESC_S			(1ULL << 44)
#define DESC_DPL3		(3ULL << 45)
#define DESC_P			(1ULL << 47)

static inline int selector_is_null(uint16_t sel)
{
	return (sel & ~SEGMENT_RPL_MASK) == 0;
}

static uint64_t descriptor_base(uint64_t desc)
{
	return (desc >> 16 & 0xffffff) | (desc >> 56) << 24;
}

/*
 * What @sel selects for @t (NULL: a kernel context without a task), that may
 * not be the running one; 0 where there is nothing.
 */
static uint64_t user_descriptor(const struct task *t, uint16_t sel)
{
	unsigned int entry = sel >> 3;

	if (sel & SEGMENT_TI_MASK)
		return t ? ldt_descriptor(task_to_process_const(t)->mm, sel) : 0;
	if (entry >= GDT_ENTRY_TLS_MIN && entry <= GDT_ENTRY_TLS_MAX)
		return t ? t->arch.tls_array[entry - GDT_ENTRY_TLS_MIN] : 0;
	return entry == 0 ? 0 : gdt_descriptor(sel);
}

/*
 * @sel as MOV to DS, ES, FS or GS takes it without a fault for a program of
 * @t, or the null selector. The tables only change with interrupts on, so
 * the answer holds until the caller has loaded it: the kernel needs no
 * fixup for these loads (Linux loadsegment() has one, with this result).
 */
static uint16_t loadable_selector(const struct task *t, uint16_t sel)
{
	const uint64_t need = DESC_S | DESC_DPL3 | DESC_P;
	uint64_t desc = user_descriptor(t, sel);

	if ((desc & need) != need)
		return selector_is_null(sel) ? sel : 0;
	if ((desc & DESC_TYPE_CODE) && !(desc & DESC_TYPE_WRITABLE))
		return 0;	/* execute only */
	return sel;
}

int user_ss_valid(uint16_t sel)
{
	const uint64_t need = DESC_S | DESC_DPL3 | DESC_P | DESC_TYPE_WRITABLE;
	const process_t *p = process_get_current();
	/* Masked, this CPU keeps the table: see ldt_install(). */
	unsigned long flags = irq_save();
	uint64_t desc = user_descriptor(p ? &p->task : NULL, sel);

	irq_restore(flags);
	return (desc & need) == need && !(desc & DESC_TYPE_CODE);
}

#define SEGMENT_READ(seg)                                                     \
	({                                                                    \
		uint16_t sel_;                                                \
		__asm__ volatile("movw %%" #seg ", %0" : "=r"(sel_));          \
		sel_;                                                         \
	})
#define SEGMENT_LOAD(seg, sel)                                                \
	__asm__ volatile("movw %w0, %%" #seg : : "r"((uint32_t)(sel)) : "memory")

/*
 * A selector load writes the GS base in use, the kernel's: do it with the
 * user's in place, which is where the descriptor's base has to end.
 */
static void user_gs_load(uint16_t sel)
{
	__asm__ volatile("swapgs\n\t"
			 "movw %w0, %%gs\n\t"
			 "mfence\n\t"
			 "swapgs"
			 : : "r"((uint32_t)sel) : "memory");
}

void segments_save(struct task *t)
{
	arch_task_context_t *a = &t->arch;

	a->ds = SEGMENT_READ(ds);
	a->es = SEGMENT_READ(es);
	a->fs = SEGMENT_READ(fs);
	a->gs = SEGMENT_READ(gs);
	/* Loading a selector ended what arch_prctl(2) had set. */
	if (!selector_is_null(a->fs))
		process_tls_set(task_to_process(t), 0);
	if (!selector_is_null(a->gs))
		a->user_gs_base = 0;
}

/* The registers of @t, whose LDT is loaded, over whatever they hold. */
static void segments_load(struct task *t)
{
	const process_t *p = task_to_process(t);
	uint16_t sel;

	sel = loadable_selector(t, t->arch.ds);
	if (sel | SEGMENT_READ(ds))
		SEGMENT_LOAD(ds, sel);
	sel = loadable_selector(t, t->arch.es);
	if (sel | SEGMENT_READ(es))
		SEGMENT_LOAD(es, sel);

	/* The base after the selector: loading one may clear the other. */
	sel = loadable_selector(t, t->arch.fs);
	if (sel | SEGMENT_READ(fs))
		SEGMENT_LOAD(fs, sel);
	if (selector_is_null(sel))
		wrmsr(MSR_IA32_FS_BASE, process_tls_get(p));
	sel = loadable_selector(t, t->arch.gs);
	if (sel | SEGMENT_READ(gs))
		user_gs_load(sel);
	if (selector_is_null(sel))
		wrmsr(MSR_IA32_KERNEL_GS_BASE, t->arch.user_gs_base);
}

void segments_switch(struct task *prev, struct task *next)
{
	if (prev)
		segments_save(prev);
	gdt_load_tls(next->arch.tls_array);
	ldt_switch(task_to_process(next)->mm);
	segments_load(next);
	/*
	 * An interrupt from ring 3 leaves SS null. AMD's SYSRET takes SS's
	 * attributes from there, not from the GDT, so @next would get a stack
	 * segment its 32-bit code faults on (Linux X86_BUG_SYSRET_SS_ATTRS).
	 */
	if (SEGMENT_READ(ss) != KERNEL_DATA_SEL)
		SEGMENT_LOAD(ss, KERNEL_DATA_SEL);
}

/*
 * task_context_clone() copied what @parent had when it last switched out:
 * the selectors are the ones in the registers.
 */
void segments_fork(struct task *child, struct task *parent)
{
	unsigned long flags = irq_save();

	segments_save(parent);
	irq_restore(flags);
	child->arch.ds = parent->arch.ds;
	child->arch.es = parent->arch.es;
	child->arch.fs = parent->arch.fs;
	child->arch.gs = parent->arch.gs;
}

void segments_refresh_ldt(void)
{
	const process_t *p = process_get_current();
	uint16_t sel;

	if (!p)
		return;
	sel = SEGMENT_READ(ds);
	if (sel & SEGMENT_TI_MASK)
		SEGMENT_LOAD(ds, loadable_selector(&p->task, sel));
	sel = SEGMENT_READ(es);
	if (sel & SEGMENT_TI_MASK)
		SEGMENT_LOAD(es, loadable_selector(&p->task, sel));
}

/*
 * Current @t's TLS descriptor @entry of the GDT becomes @desc, in the
 * registers that select it too (Linux do_set_thread_area()).
 */
void segments_set_tls(struct task *t, unsigned int entry, uint64_t desc)
{
	const uint16_t modified = (uint16_t)(entry << 3 | SEGMENT_RPL_MASK);
	unsigned long flags = irq_save();

	/* FS and GS keep their bases, where they do not select it. */
	segments_save(t);
	t->arch.tls_array[entry - GDT_ENTRY_TLS_MIN] = desc;
	gdt_load_tls(t->arch.tls_array);
	if (t->arch.ds == modified || t->arch.es == modified ||
	    t->arch.fs == modified || t->arch.gs == modified)
		segments_load(t);
	irq_restore(flags);
}

/* What the program of @t would read there; its LDT cannot change now. */
static uint64_t segment_fs_base(const struct task *t)
{
	const process_t *p = task_to_process_const(t);

	return selector_is_null(t->arch.fs) ?
		       process_tls_get(p) :
		       descriptor_base(user_descriptor(t, t->arch.fs));
}

static uint64_t segment_gs_base(const struct task *t)
{
	return selector_is_null(t->arch.gs) ?
		       t->arch.user_gs_base :
		       descriptor_base(user_descriptor(t, t->arch.gs));
}

/* The caller keeps @base as the task's: Linux ARCH_SET_FS. */
void tls_set_base(uint64_t base)
{
	unsigned long flags = irq_save();

	if (SEGMENT_READ(fs))
		SEGMENT_LOAD(fs, 0);
	wrmsr(MSR_IA32_FS_BASE, base);
	irq_restore(flags);
}

/* Linux do_arch_prctl_64(), for the current task. */
int64_t tls_arch_prctl(struct task *t, int code, unsigned long addr)
{
	unsigned long flags;
	uint64_t base;

	switch (code)
	{
	case ARCH_SET_GS:
		if (addr >= mm_user_va_end())
			return -EPERM;
		flags = irq_save();
		if (SEGMENT_READ(gs))
			user_gs_load(0);
		t->arch.user_gs_base = addr;
		wrmsr(MSR_IA32_KERNEL_GS_BASE, addr);
		irq_restore(flags);
		return 0;
	case ARCH_GET_FS:
	case ARCH_GET_GS:
		flags = irq_save();
		segments_save(t);
		base = code == ARCH_GET_FS ? segment_fs_base(t) :
					     segment_gs_base(t);
		irq_restore(flags);
		return copy_to_user((void *)(uintptr_t)addr, &base,
				    sizeof(base)) ? -EFAULT : 0;
	default:
		return -EINVAL;
	}
}

/* Slots of user_regs_struct after the frame's (Linux asm/user_64.h). */
enum
{
	USER_REGS_CS = 17,
	USER_REGS_SS = 20,
	USER_REGS_FS_BASE = 21,
	USER_REGS_GS_BASE = 22,
	USER_REGS_DS = 23,
	USER_REGS_ES = 24,
	USER_REGS_FS = 25,
	USER_REGS_GS = 26,
};

void elf_core_thread_gregs(const struct task *t, void *out)
{
	process_t *p = task_to_process((struct task *)t);
	mm_struct_t *mm = get_task_mm(p);
	uint64_t *regs = out;

	/* What a running task has is in the registers. */
	if (p == process_get_current())
	{
		unsigned long flags = irq_save();

		segments_save(&p->task);
		irq_restore(flags);
	}
	if (mm)
		mutex_lock(&mm->context.ldt_lock);
	regs[USER_REGS_FS_BASE] = segment_fs_base(t);
	regs[USER_REGS_GS_BASE] = segment_gs_base(t);
	if (mm)
		mutex_unlock(&mm->context.ldt_lock);
	mm_put(mm);
	regs[USER_REGS_DS] = t->arch.ds;
	regs[USER_REGS_ES] = t->arch.es;
	regs[USER_REGS_FS] = t->arch.fs;
	regs[USER_REGS_GS] = t->arch.gs;
}

/* Linux invalid_selector(). */
static int selector_invalid(uint16_t sel)
{
	return sel != 0 && (sel & SEGMENT_RPL_MASK) != 3U;
}

int elf_core_set_thread_gregs(struct task *t, const void *in)
{
	const uint64_t *regs = in;
	unsigned int i;

	for (i = USER_REGS_DS; i <= USER_REGS_GS; i++)
	{
		if (selector_invalid((uint16_t)regs[i]))
			return -EIO;
	}
	if (selector_invalid((uint16_t)regs[USER_REGS_CS]) ||
	    selector_invalid((uint16_t)regs[USER_REGS_SS]) ||
	    (uint16_t)regs[USER_REGS_CS] == 0 ||
	    (uint16_t)regs[USER_REGS_SS] == 0 ||
	    regs[USER_REGS_FS_BASE] >= mm_user_va_end() ||
	    regs[USER_REGS_GS_BASE] >= mm_user_va_end())
		return -EIO;
	/* A selector that selects nothing loads as null when @t runs. */
	t->arch.ds = (uint16_t)regs[USER_REGS_DS];
	t->arch.es = (uint16_t)regs[USER_REGS_ES];
	t->arch.fs = (uint16_t)regs[USER_REGS_FS];
	t->arch.gs = (uint16_t)regs[USER_REGS_GS];
	t->arch.user_gs_base = regs[USER_REGS_GS_BASE];
	return 0;
}

/* 32-bit code addresses its memory through them (Linux compat_start_thread()). */
void segments_start_ia32(struct task *t)
{
	unsigned long flags = irq_save();

	t->arch.ds = USER_DATA_SEL;
	t->arch.es = USER_DATA_SEL;
	if (task_to_process(t) == process_get_current())
	{
		SEGMENT_LOAD(ds, USER_DATA_SEL);
		SEGMENT_LOAD(es, USER_DATA_SEL);
	}
	irq_restore(flags);
}

/* Linux fixup_rpl(): ring 3, but null as it is. */
static uint16_t selector_rpl3(uint16_t sel)
{
	return selector_is_null(sel) ? sel : sel | SEGMENT_RPL_MASK;
}

void segments_restore_ia32(struct task *t, uint16_t ds, uint16_t es,
			   uint16_t fs, uint16_t gs)
{
	unsigned long flags = irq_save();

	/* For the bases: one that was not in use does not come back. */
	segments_save(t);
	t->arch.ds = selector_rpl3(ds);
	t->arch.es = selector_rpl3(es);
	t->arch.fs = selector_rpl3(fs);
	t->arch.gs = selector_rpl3(gs);
	segments_load(t);
	irq_restore(flags);
}

/*
 * Linux start_thread(): a new image starts with null selectors, zero bases
 * and no LDT. The address space is its own by now: the one it had, emptied,
 * or a new one.
 */
void tls_flush_thread(struct task *t)
{
	process_t *p = task_to_process(t);
	unsigned long flags;

	if (p->mm)
		mm_context_destroy(p->mm);
	t->arch.ds = 0;
	t->arch.es = 0;
	t->arch.fs = 0;
	t->arch.gs = 0;
	t->arch.user_gs_base = 0;
	memset(t->arch.tls_array, 0, sizeof(t->arch.tls_array));
	if (p != process_get_current())
		return;
	flags = irq_save();
	gdt_load_tls(t->arch.tls_array);
	ldt_switch(p->mm);
	segments_load(t);
	irq_restore(flags);
}
