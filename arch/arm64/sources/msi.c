/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — arm64 message-signalled interrupts: none yet.
 *
 * The GICv2 IR0 drives has no MSI frame (GICv2m) or ITS support, and the
 * virt machine's virtio devices sit on virtio-mmio lines.
 */

#include <ir0/errno.h>
#include <ir0/msi.h>

int msi_irq_alloc(void)
{
	return -ENODEV;
}

void msi_irq_free(uint32_t irq)
{
	(void)irq;
}

int msi_irq_message(uint32_t irq, uint64_t *address, uint32_t *data)
{
	(void)irq;
	(void)address;
	(void)data;
	return -EINVAL;
}
