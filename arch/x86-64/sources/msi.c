/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — x86 message-signalled interrupts.
 *
 * Each MSI IRQ owns one IDT vector of the MSI range and is delivered, fixed
 * and edge-triggered, to the boot CPU's local APIC (Linux
 * __irq_msi_compose_msg(), physical destination mode).
 */

#include <ir0/errno.h>
#include <ir0/msi.h>
#include <ir0/spinlock.h>
#include <asm/apic.h>
#include <asm/irq_vectors.h>
#include "msi.h"

#define MSI_ADDRESS_BASE	0xfee00000ULL
#define MSI_ADDRESS_DEST_SHIFT	12
/* The PIC's first vector: IRQ number = vector - 32. */
#define X86_IRQ_VECTOR_BASE	0x20

static uint32_t msi_used;
static ir0_spinlock_t msi_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

_Static_assert(X86_NR_MSI_VECTORS <= 32, "msi_used holds one bit per vector");

static int msi_index(uint32_t irq)
{
	uint32_t vector = irq + X86_IRQ_VECTOR_BASE;

	if (vector < X86_FIRST_MSI_VECTOR ||
	    vector >= X86_FIRST_MSI_VECTOR + X86_NR_MSI_VECTORS)
		return -1;
	return (int)(vector - X86_FIRST_MSI_VECTOR);
}

int x86_msi_irq_owned(uint32_t irq)
{
	int i = msi_index(irq);

	return i >= 0 && (__atomic_load_n(&msi_used, __ATOMIC_ACQUIRE) &
			  (1U << i)) != 0;
}

int msi_irq_alloc(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&msi_lock);
	int i;

	for (i = 0; i < X86_NR_MSI_VECTORS; i++)
	{
		if (msi_used & (1U << i))
			continue;
		__atomic_store_n(&msi_used, msi_used | (1U << i),
				 __ATOMIC_RELEASE);
		ir0_spin_unlock_irqrestore(&msi_lock, flags);
		return X86_FIRST_MSI_VECTOR + i - X86_IRQ_VECTOR_BASE;
	}
	ir0_spin_unlock_irqrestore(&msi_lock, flags);
	return -ENOSPC;
}

void msi_irq_free(uint32_t irq)
{
	int i = msi_index(irq);
	unsigned long flags;

	if (i < 0)
		return;
	flags = ir0_spin_lock_irqsave(&msi_lock);
	__atomic_store_n(&msi_used, msi_used & ~(1U << i), __ATOMIC_RELEASE);
	ir0_spin_unlock_irqrestore(&msi_lock, flags);
}

int msi_irq_message(uint32_t irq, uint64_t *address, uint32_t *data)
{
	if (!address || !data || !x86_msi_irq_owned(irq))
		return -EINVAL;
	*address = MSI_ADDRESS_BASE |
		   ((uint64_t)x86_cpu_to_apicid(0) << MSI_ADDRESS_DEST_SHIFT);
	*data = irq + X86_IRQ_VECTOR_BASE;
	return 0;
}
