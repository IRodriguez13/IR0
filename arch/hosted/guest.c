/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: user mode
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: guest.c
 * Description: User code runs in the guest, a process of the host: the CPU
 *              is in user mode while host_guest_run() waits for it. What
 *              stops the guest comes back to the entries of the ISA, as its
 *              system calls, exceptions and interrupts would. The guest has
 *              the pages its tables map only once it touches them, like a
 *              TLB that is filled by faults.
 */

#include "hosted.h"

#include <asm-generic/pgtable.h>
#include <ir0/cpu.h>
#include <ir0/mm_struct.h>
#include <ir0/oops.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <stdint.h>

int hosted_guest_page_fault(uintptr_t addr, int write, int exec)
{
	process_t *p = process_get_current();
	uintptr_t page = addr & ~(uintptr_t)(PAGE_SIZE_4KB - 1);
	const uint64_t *pte;
	int prot = HOST_GUEST_READ;
	int mapped = 0;

	if (!p || !p->mm || !process_pgd(p) || addr > mm_user_va_end())
		return 0;
	/*
	 * As the ISAs, a fault of the guest waits with interrupts on: who has
	 * the lock may wait for this CPU to flush its TLB.
	 */
	enable_interrupts();
	mmap_write_lock(p->mm);
	disable_interrupts();
	pte = paging_get_pte(process_pgd(p), page);
	if (pte && pte_user(*pte) && !pte_protnone(*pte) &&
	    (!write || pte_write(*pte)) &&
	    (!exec || mm_pte_executable(*pte)))
	{
		if (pte_write(*pte))
			prot |= HOST_GUEST_WRITE;
		if (mm_pte_executable(*pte))
			prot |= HOST_GUEST_EXEC;
		host_guest_map(page, mm_pte_phys(*pte), prot);
		mapped = 1;
	}
	mmap_write_unlock(p->mm);
	return mapped;
}

void hosted_user_loop(void)
{
	process_t *p = process_get_current();
	struct host_guest_regs *regs = &hosted_task_area(p)->regs;
	struct host_guest_stop stop;

	hosted_guest_load_task(regs, &p->task);
	for (;;)
	{
		regs->tls = process_tls_get(p);
		hosted_guest_fpu_out(regs, &p->task);
		host_guest_run(regs, &stop, hosted_timer_pending());
		hosted_guest_fpu_in(regs, &p->task);
		switch (stop.why)
		{
		case HOST_GUEST_SYSCALL:
			hosted_guest_syscall(regs);
			break;
		case HOST_GUEST_FAULT:
			hosted_guest_exception(regs, &stop);
			break;
		case HOST_GUEST_INTERRUPT:
			hosted_guest_interrupted(regs);
			break;
		default:
			panic("hosted: the guest stopped for no reason");
		}
	}
}
