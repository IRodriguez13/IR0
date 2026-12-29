/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/atomic.h>
#include <ir0/process.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/mm.h>
#include <ir0/mm_alloc.h>
#include <ir0/paging.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/tlb_sync.h>
#include <ir0/spinlock.h>
#include <config.h>
#include <string.h>

/* The stack, and a page above it. */
#define KSTACK_MAPPED ((size_t)IR0_PROC_KSTACK_SIZE + PAGE_SIZE_4KB)
#define KSTACK_CACHED 2U

/*
 * One bit per kernel stack slot. A freed slot goes back to the map, so a
 * long-running system does not run out of slots (or of the page tables
 * that back fresh ones) after IR0_KSTACK_MAX_SLOTS forks.
 */
static uint64_t kstack_slot_map[(IR0_KSTACK_MAX_SLOTS + 63U) / 64U];
/*
 * Slots used before: a CPU may still hold translations of the old stack
 * there, so the next user flushes them everywhere first (Linux vmap's lazy
 * TLB flush). Freeing a stack cannot: it runs under the rq lock.
 */
static uint64_t kstack_slot_stale[IR0_KSTACK_MAX_SLOTS / 64U];
static ir0_spinlock_t kstack_slot_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
/*
 * Two CPUs that map a stack may both miss the same page table: one at a time
 * adds it. Unmapping only clears the slot's own entries and needs no lock.
 */
static ir0_spinlock_t kstack_map_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
/*
 * Mapped stacks that nobody runs on, for the next task each CPU makes (Linux
 * cached_stacks): mapping one afresh interrupts every CPU. 0: none.
 */
static atomic64_t kstack_cache[NR_CPUS][KSTACK_CACHED];

static uintptr_t kstack_cache_take(void)
{
	atomic64_t *cache = kstack_cache[cpu_id()];
	unsigned int i;

	for (i = 0; i < KSTACK_CACHED; i++)
	{
		const int64_t va = atomic64_read(&cache[i]);

		if (va != 0 && atomic64_cmpxchg(&cache[i], va, 0) == va)
			return (uintptr_t)va;
	}
	return 0;
}

/* Under the rq lock: it takes no other. */
static int kstack_cache_put(uintptr_t va)
{
	atomic64_t *cache = kstack_cache[cpu_id()];
	unsigned int i;

	for (i = 0; i < KSTACK_CACHED; i++)
	{
		if (atomic64_read(&cache[i]) == 0 &&
		    atomic64_cmpxchg(&cache[i], 0, (int64_t)va) == 0)
			return 1;
	}
	return 0;
}

static int kstack_slot_take(uint32_t *out)
{
	int stale;
	unsigned long flags;
	uint32_t slot;

	flags = ir0_spin_lock_irqsave(&kstack_slot_lock);
	for (slot = 0; slot < IR0_KSTACK_MAX_SLOTS; slot++)
	{
		uint64_t bit = 1ULL << (slot % 64U);

		if (kstack_slot_map[slot / 64U] & bit)
			continue;
		kstack_slot_map[slot / 64U] |= bit;
		stale = (kstack_slot_stale[slot / 64U] & bit) != 0;
		kstack_slot_stale[slot / 64U] &= ~bit;
		ir0_spin_unlock_irqrestore(&kstack_slot_lock, flags);
		if (stale)
			mm_tlb_sync_kernel();
		*out = slot;
		return 0;
	}
	ir0_spin_unlock_irqrestore(&kstack_slot_lock, flags);
	return -ENOMEM;
}

static void kstack_slot_release(uint32_t slot)
{
	unsigned long flags;

	if (slot >= IR0_KSTACK_MAX_SLOTS)
		return;
	flags = ir0_spin_lock_irqsave(&kstack_slot_lock);
	kstack_slot_map[slot / 64U] &= ~(1ULL << (slot % 64U));
	kstack_slot_stale[slot / 64U] |= 1ULL << (slot % 64U);
	ir0_spin_unlock_irqrestore(&kstack_slot_lock, flags);
}

static uint32_t kstack_slot_of(uintptr_t va)
{
	return (uint32_t)((va - (uintptr_t)IR0_KSTACK_VA_BASE) /
			  (uintptr_t)IR0_KSTACK_SLOT_SIZE);
}

static uint64_t *kernel_page_root(void)
{
	uintptr_t root = paging_kernel_address_space();

	if (!root)
		root = paging_current_address_space();
	return root ? phys_to_virt(root) : NULL;
}

/*
 * Every slot sits under one entry of the kernel root, there since the first
 * stack; new roots copy it, so no other address space needs an update.
 */
int process_kernel_stack_alloc(process_t *p)
{
	uint64_t *pml4;
	uint32_t slot;
	uintptr_t va;
	size_t off;
	size_t mapped = 0;
	unsigned long flags;
	int ret;

	if (!p)
		return -EINVAL;
	if (p->kstack_base)
		return 0;
	va = kstack_cache_take();
	if (va)
	{
		memset((void *)va, IR0_KSTACK_POISON, KSTACK_MAPPED);
		p->kstack_base = (void *)va;
		p->kstack_top = va + (uint64_t)IR0_PROC_KSTACK_SIZE;
		return 0;
	}
	pml4 = kernel_page_root();
	if (!pml4)
		return -ENOMEM;

	if (kstack_slot_take(&slot) != 0)
		return -ENOMEM;
	va = (uintptr_t)IR0_KSTACK_VA_BASE +
	     (uintptr_t)slot * (uintptr_t)IR0_KSTACK_SLOT_SIZE + PAGE_SIZE_4KB;

	for (off = 0; off < KSTACK_MAPPED; off += PAGE_SIZE_4KB)
	{
		/* Process context, no lock held: it may reclaim (fork, clone). */
		uintptr_t phys = mm_alloc_frame(GFP_KERNEL);

		if (!phys)
			goto rollback;
		paging_poison_phys_page(phys, IR0_KSTACK_POISON);
		flags = ir0_spin_lock_irqsave(&kstack_map_lock);
		ret = map_page_in_directory(pml4, va + off, phys, PAGE_RW);
		ir0_spin_unlock_irqrestore(&kstack_map_lock, flags);
		if (ret != 0)
		{
			pmm_free_frame(phys);
			goto rollback;
		}
		mapped = off + PAGE_SIZE_4KB;
	}

	p->kstack_base = (void *)va;
	p->kstack_top = va + (uint64_t)IR0_PROC_KSTACK_SIZE;
	return 0;

rollback:
	for (off = 0; off < mapped; off += PAGE_SIZE_4KB)
		(void)unmap_page_in_directory(pml4, va + off);
	kstack_slot_release(slot);
	return -ENOMEM;
}

void process_kernel_stack_free(process_t *p)
{
	uint64_t *pml4;
	uintptr_t va;
	size_t off;

	if (!p || !p->kstack_base)
		return;
	va = (uintptr_t)p->kstack_base;
	p->kstack_base = NULL;
	p->kstack_top = 0;
	if (kstack_cache_put(va))
		return;
	pml4 = kernel_page_root();
	if (pml4)
	{
		for (off = 0; off < KSTACK_MAPPED; off += PAGE_SIZE_4KB)
			(void)unmap_page_in_directory(pml4, va + off);
	}
	kstack_slot_release(kstack_slot_of(va));
}
