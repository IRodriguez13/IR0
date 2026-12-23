/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — message-signalled interrupts.
 *
 * A device that raises its own interrupts by writing a message (PCI MSI and
 * MSI-X) gets an IRQ with no line behind it, and the address/data pair that
 * raises it (Linux irq_domain_alloc_irqs() + msi_msg, reduced). The IRQ is
 * then requested with irq_request() like any other; the device masks and
 * unmasks it in its own table.
 */

#pragma once

#include <stdint.h>

/*
 * msi_irq_alloc - Take an IRQ that a device message raises.
 *
 * Returns the IRQ number, -ENOSPC when none is left, or -ENODEV on an
 * architecture without message-signalled interrupts.
 */
int msi_irq_alloc(void);

/* msi_irq_free - Give back an IRQ from msi_irq_alloc(); its handler is gone. */
void msi_irq_free(uint32_t irq);

/*
 * msi_irq_message - The message a device writes to raise @irq.
 *
 * Returns 0 and fills @address and @data, or -EINVAL for an IRQ that
 * msi_irq_alloc() did not hand out.
 */
int msi_irq_message(uint32_t irq, uint64_t *address, uint32_t *data);
