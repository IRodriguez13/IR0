/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_fork_rollback.c
 * Description: ktest — fork_with_stack() fault injection after each
 * acquisition; every failed fork must leave the kernel exactly as it was.
 *
 * The parent is the ktest holder, given what a real fork must copy: two
 * private user pages around a swap PTE, an open file, environ and cmdline.
 * Each case arms one fault point, forks, and compares the global state
 * (free frames, heap bytes and blocks, swap slots and the exact slot
 * reference count, frame and file reference counts, registry size, the
 * parent's PTEs and pending child) before and after.
 */

#include <tests/ktest/ktest_harness.h>
#include <tests/ktest/ktest_decl.h>
#include <kernel/entry/syscalls.h>

#include <asm/pgtable.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/files_struct.h>
#include <ir0/kmem.h>
#include <ir0/ktm/fault.h>
#include <ir0/mm_port.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/swap.h>
#include <ir0/vfs_file.h>
#include <string.h>

#define FRB_PAGE		4096UL
#define FRB_SWAP_PATH		"/ktest-fork-swap"
#define FRB_BACKSTOP		"process.fork_published"
#define FRB_SWEEP_MAX		64U
#define FRB_SWAP_REF_LIMIT	0xffffU

/* Parent resources: data page, swap PTE, data page, in that VA order. */
struct frb_world
{
	process_t *parent;
	uintptr_t va;
	unsigned swap_type;
	uint64_t swap_offset;
	int fd;
	struct vfs_file *file;
	int saved_mode;
	int own_environ;
	int own_cmdline;
};

struct frb_state
{
	size_t free_frames;
	size_t heap_used;
	size_t heap_allocs;
	uint64_t freeswap;
	unsigned frame_refs[2];
	int file_refs;
	unsigned processes;
	uint64_t pte[3];
	process_t *pending;
};

static int frb_primed;

static int frb_fork_with_fault(const struct frb_world *w, const char *point,
			       ktm_fault_mode_t mode, uint32_t value,
			       struct frb_state *before, struct frb_state *after);

static uint64_t frb_pte(const struct frb_world *w, unsigned page)
{
	uint64_t *e = paging_get_pte(process_pgd(w->parent),
				     w->va + page * FRB_PAGE);

	return e ? *e : 0;
}

static unsigned frb_registry_size(void)
{
	process_t *p;
	unsigned n = 0;

	for (p = process_list; p; p = p->next)
		n++;
	return n;
}

static void frb_state_take(const struct frb_world *w, struct frb_state *s)
{
	struct ir0_swap_stats swap;
	size_t total;
	size_t used;
	unsigned i;

	memset(s, 0, sizeof(*s));
	pmm_stats(&total, &used, &s->free_frames);
	ir0_mm_alloc_stats(&total, &s->heap_used, &s->heap_allocs);
	ir0_swap_get_stats(&swap);
	s->freeswap = swap.freeswap_pages;
	for (i = 0; i < 3; i++)
		s->pte[i] = frb_pte(w, i);
	s->frame_refs[0] = pmm_frame_refcount(mm_pte_phys(s->pte[0]));
	s->frame_refs[1] = pmm_frame_refcount(mm_pte_phys(s->pte[2]));
	s->file_refs = w->file ? refcount_read(&w->file->ref_count) : -1;
	s->processes = frb_registry_size();
	s->pending = w->parent->fork_pending_child;
}

static void frb_state_assert_same(const struct frb_state *b,
				  const struct frb_state *a)
{
	KASSERT_EQ(a->free_frames, b->free_frames);
	KASSERT_EQ(a->heap_used, b->heap_used);
	KASSERT_EQ(a->heap_allocs, b->heap_allocs);
	KASSERT_EQ(a->freeswap, b->freeswap);
	KASSERT_EQ(a->frame_refs[0], b->frame_refs[0]);
	KASSERT_EQ(a->frame_refs[1], b->frame_refs[1]);
	KASSERT_EQ(a->file_refs, b->file_refs);
	KASSERT_EQ(a->processes, b->processes);
	/*
	 * Like Linux, a fork that failed after the copy may leave the parent's
	 * private pages write-protected for COW; the frames must not move.
	 */
	KASSERT(mm_pte_present(a->pte[0]));
	KASSERT_EQ(mm_pte_phys(a->pte[0]), mm_pte_phys(b->pte[0]));
	KASSERT_EQ(a->pte[1], b->pte[1]);
	KASSERT(mm_pte_present(a->pte[2]));
	KASSERT_EQ(mm_pte_phys(a->pte[2]), mm_pte_phys(b->pte[2]));
	KASSERT(a->pending == NULL);
}

static char *frb_blob(const char *s, size_t len)
{
	char *b = kmalloc(len);

	if (b)
		memcpy(b, s, len);
	return b;
}

static int frb_world_setup(struct frb_world *w)
{
	struct ir0_swap_extent ext;
	address_space_root_t root;
	fd_entry_t *e;

	memset(w, 0, sizeof(*w));
	w->fd = -1;
	w->parent = process_get_current();
	if (!w->parent || !process_pgd(w->parent) || !w->parent->files)
		return -1;
	root = process_pgd(w->parent);
	w->va = mm_user_va_start() + 0x10000000UL;
	w->saved_mode = w->parent->mode;

	ext.file_page = 0;
	ext.phys_lba = 16;
	ext.nr_pages = 9;
	if (ir0_swap_area_install(FRB_SWAP_PATH, IR0_SWAP_KIND_BLOCK, 0, 2,
				  &ext, 1, 8) != 0)
		return -1;
	if (ir0_swap_slot_alloc(&w->swap_type, &w->swap_offset) != 0)
		return -1;
	if (map_user_region_in_directory(root, w->va, FRB_PAGE, PAGE_RW) != 0 ||
	    map_user_region_in_directory(root, w->va + 2 * FRB_PAGE, FRB_PAGE,
					 PAGE_RW) != 0)
		return -1;

	/*
	 * The first user root and the first COW copy build shared kernel
	 * tables that outlive the fork. Build them once, unmeasured and
	 * before the swap entry exists, so a case counts only its own leaks.
	 */
	if (!frb_primed)
	{
		struct frb_state a;
		struct frb_state b;

		frb_primed = 1;
		w->parent->mode = USER_MODE;
		(void)frb_fork_with_fault(w, FRB_BACKSTOP, KTM_FAULT_ONCE, 0,
					  &a, &b);
		w->parent->mode = w->saved_mode;
	}
	if (paging_install_pte(root, w->va + FRB_PAGE,
			       mm_make_swap_pte(w->swap_type,
						w->swap_offset)) != 0)
		return -1;

	if (!w->parent->saved_environ)
	{
		w->parent->saved_environ = frb_blob("FRB=1", 6);
		w->parent->saved_environ_len = 6;
		w->own_environ = 1;
	}
	if (!w->parent->saved_cmdline)
	{
		w->parent->saved_cmdline = frb_blob("ktest", 6);
		w->parent->saved_cmdline_len = 6;
		w->own_cmdline = 1;
	}
	if (!w->parent->saved_environ || !w->parent->saved_cmdline)
		return -1;

	w->fd = (int)sys_open("/proc/uptime", 0, 0);
	if (w->fd < 0)
		return -1;
	e = &w->parent->files->fd_table[w->fd];
	w->file = (struct vfs_file *)e->vfs_file;
	if (!w->file)
		return -1;

	/* A user parent takes the arch child-return path of a real fork. */
	w->parent->mode = USER_MODE;

	return 0;
}

/* Undo the setup; the swap slot must hold exactly the parent's reference. */
static void frb_world_teardown(struct frb_world *w)
{
	address_space_root_t root;

	if (!w->parent)
		return;
	root = process_pgd(w->parent);
	w->parent->mode = w->saved_mode;
	if (w->fd >= 0)
		(void)sys_close(w->fd);
	if (w->own_environ)
		process_saved_environ_clear(w->parent);
	if (w->own_cmdline)
		process_saved_cmdline_clear(w->parent);
	if (root && w->swap_offset)
	{
		unsigned refs = 0;

		(void)paging_install_pte(root, w->va + FRB_PAGE, 0);
		while (refs < 8 &&
		       ir0_swap_slot_put(w->swap_type, w->swap_offset) == 0)
			refs++;
		/* Only the parent's PTE held the slot. */
		KASSERT_EQ(refs, 1U);
	}
	if (root)
		unmap_user_region_in_directory(root, w->va,
					       w->va + 3 * FRB_PAGE);
	KASSERT_EQ(ir0_swap_area_remove(FRB_SWAP_PATH), 0);
}

/*
 * Fork with @point armed. The backstop fails the fork right after it is
 * published, so a point that never fires cannot leave a live child.
 * Returns 1 when the fork reached the backstop.
 */
static int frb_fork_with_fault(const struct frb_world *w, const char *point,
			       ktm_fault_mode_t mode, uint32_t value,
			       struct frb_state *before, struct frb_state *after)
{
	unsigned long irq_flags;
	pid_t pid;
	int reached_backstop;

	/*
	 * Interrupts off from snapshot to snapshot: an IRQ-side allocation
	 * must not be counted as a fork leak (the fork path never sleeps).
	 */
	irq_flags = irq_save();
	frb_state_take(w, before);
	if (point)
		KASSERT_EQ(ktm_fault_configure(point, mode, value), 0);
	KASSERT_EQ(ktm_fault_configure(FRB_BACKSTOP, KTM_FAULT_ONCE, 0), 0);

	pid = fork_with_stack(NULL, 0);

	if (point && mode == KTM_FAULT_EVERY_N)
		(void)ktm_fault_configure(point, KTM_FAULT_EVERY_N, 0);
	/* A ONCE point that fired is disarmed; one still armed fires here. */
	reached_backstop = !ktm_fault_should_fail(FRB_BACKSTOP);
	frb_state_take(w, after);
	irq_restore(irq_flags);
	KASSERT(pid < 0);
	return reached_backstop;
}

static void frb_case(const char *name, const char *point,
		     ktm_fault_mode_t mode, uint32_t value)
{
	struct frb_world w;
	struct frb_state before;
	struct frb_state after;
	int reached_backstop;

	KTEST_BEGIN(name);
	if (frb_world_setup(&w) != 0)
	{
		KASSERT(0);
		frb_world_teardown(&w);
		KTEST_END();
		return;
	}
	reached_backstop = frb_fork_with_fault(&w, point, mode, value,
					       &before, &after);
	if (mode == KTM_FAULT_ONCE)
		KASSERT(!ktm_fault_should_fail(point));
	if (strcmp(point, FRB_BACKSTOP) == 0)
		KASSERT(reached_backstop);
	else
		KASSERT(!reached_backstop);
	frb_state_assert_same(&before, &after);
	frb_world_teardown(&w);
	KTEST_END();
}

/* One case per fault point: fork_with_stack@<point>, all invariants. */
static void frb_once(const char *name, const char *point)
{
	frb_case(name, point, KTM_FAULT_ONCE, 0);
}

void ktest_fork_rollback_alloc(void)
{
	frb_once("fork_with_stack@process.fork_alloc: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_alloc");
}

void ktest_fork_rollback_cred(void)
{
	frb_once("fork_with_stack@process.fork_cred: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_cred");
}

void ktest_fork_rollback_cmdline(void)
{
	frb_once("fork_with_stack@process.fork_cmdline: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_cmdline");
}

void ktest_fork_rollback_session_attrs(void)
{
	frb_once("fork_with_stack@process.fork_session_attrs: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_session_attrs");
}

void ktest_fork_rollback_signals(void)
{
	frb_once("fork_with_stack@process.fork_signals: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_signals");
}

void ktest_fork_rollback_mm_cursor(void)
{
	frb_once("fork_with_stack@process.fork_mm_cursor: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_mm_cursor");
}

void ktest_fork_rollback_mm(void)
{
	frb_once("fork_with_stack@process.fork_mm: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_mm");
}

void ktest_fork_rollback_page_directory(void)
{
	frb_once("fork_with_stack@process.fork_page_directory: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_page_directory");
}

void ktest_fork_rollback_kstack(void)
{
	frb_once("fork_with_stack@process.fork_kstack: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_kstack");
}

void ktest_fork_rollback_cow(void)
{
	frb_once("fork_with_stack@process.fork_cow: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_cow");
}

void ktest_fork_rollback_mmap_clone(void)
{
	frb_once("fork_with_stack@process.fork_mmap_clone: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_mmap_clone");
}

void ktest_fork_rollback_files(void)
{
	frb_once("fork_with_stack@process.fork_files: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_files");
}

void ktest_fork_rollback_arch_child(void)
{
	frb_once("fork_with_stack@process.fork_arch_child: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_arch_child");
}

void ktest_fork_rollback_enqueue(void)
{
	frb_once("fork_with_stack@process.fork_enqueue: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_enqueue");
}

void ktest_fork_rollback_published(void)
{
	frb_once("fork_with_stack@process.fork_published: frames,heap,swap,refs,registry "
		 "unchanged", "process.fork_published");
}

/* Second PTE: the swap entry fails before its slot is duplicated. */
void ktest_fork_rollback_copy_pte_at_swap(void)
{
	frb_case("fork_with_stack@mm.fork_copy_pte#2 (swap PTE): "
		 "swap refs and frame refs unchanged",
		 "mm.fork_copy_pte", KTM_FAULT_EVERY_N, 2);
}

/* Third PTE: the child already holds a frame ref and a swap ref. */
void ktest_fork_rollback_copy_pte_after_swap(void)
{
	frb_case("fork_with_stack@mm.fork_copy_pte#3 (after swap dup): "
		 "swap refs and frame refs unchanged",
		 "mm.fork_copy_pte", KTM_FAULT_EVERY_N, 3);
}

/* Fail the Nth kmalloc of the transaction, for every N until it publishes. */
void ktest_fork_rollback_kmem_alloc_sweep(void)
{
	struct frb_world w;
	struct frb_state before;
	struct frb_state after;
	uint32_t n;
	int reached_backstop = 0;

	KTEST_BEGIN("fork_with_stack@kmem.alloc#N for each N: "
		    "frames,heap,swap,refs,registry unchanged");
	for (n = 1; n <= FRB_SWEEP_MAX && !reached_backstop; n++)
	{
		if (frb_world_setup(&w) != 0)
		{
			KASSERT(0);
			frb_world_teardown(&w);
			break;
		}
		reached_backstop = frb_fork_with_fault(&w, "kmem.alloc",
						       KTM_FAULT_EVERY_N, n,
						       &before, &after);
		frb_state_assert_same(&before, &after);
		frb_world_teardown(&w);
		if (_ktest_failed)
		{
			klog_info_fmt("KTEST", "[KTEST] kmem.alloc sweep failed at N=%u",
				      (unsigned)n);
			break;
		}
	}
	/* environ, cmdline, sighand, mm, files and the VMA list allocate. */
	KASSERT(reached_backstop);
	KASSERT_GT(n, 4U);
	KTEST_END();
}

/*
 * A swap slot at its reference limit cannot be duplicated. The failed fork
 * must not release the parent's reference: the counter stays at the limit,
 * the slot stays allocated, and the parent keeps its swap PTE.
 */
void ktest_fork_swap_dup_at_ref_limit_keeps_parent_ref(void)
{
	struct frb_world w;
	struct frb_state before;
	struct frb_state after;
	unsigned i;

	KTEST_BEGIN("fork_with_stack swap dup at ref limit: "
		    "parent swap ref, slot and PTE unchanged");
	if (frb_world_setup(&w) != 0)
	{
		KASSERT(0);
		frb_world_teardown(&w);
		KTEST_END();
		return;
	}
	for (i = 1; i < FRB_SWAP_REF_LIMIT; i++)
		(void)ir0_swap_slot_get(w.swap_type, w.swap_offset);
	KASSERT_EQ(ir0_swap_slot_get(w.swap_type, w.swap_offset), -ENOMEM);

	(void)frb_fork_with_fault(&w, NULL, KTM_FAULT_ONCE, 0, &before, &after);

	/* Still at the limit: no reference was released. */
	KASSERT_EQ(ir0_swap_slot_get(w.swap_type, w.swap_offset), -ENOMEM);
	frb_state_assert_same(&before, &after);
	KASSERT(mm_pte_is_swap(after.pte[1]));
	for (i = 1; i < FRB_SWAP_REF_LIMIT; i++)
		KASSERT_EQ(ir0_swap_slot_put(w.swap_type, w.swap_offset), 0);
	frb_world_teardown(&w);
	KTEST_END();
}

/*
 * Every fork takes a kernel stack and every exit or rolled-back fork frees
 * it. The freed slot must come back, or the system stops forking (and keeps
 * fresh page tables) after a fixed number of processes.
 */
void ktest_kernel_stack_slot_reused_after_free(void)
{
	process_t *p;
	void *first;

	KTEST_BEGIN("process_kernel_stack_free: slot reused by the next alloc");
	p = kmalloc(sizeof(*p));
	KASSERT(p != NULL);
	if (!p)
	{
		KTEST_END();
		return;
	}
	memset(p, 0, sizeof(*p));
	KASSERT_EQ(process_kernel_stack_alloc(p), 0);
	first = p->kstack_base;
	process_kernel_stack_free(p);
	KASSERT(p->kstack_base == NULL);
	KASSERT_EQ(process_kernel_stack_alloc(p), 0);
	KASSERT(p->kstack_base == first);
	process_kernel_stack_free(p);
	kfree(p);
	KTEST_END();
}
