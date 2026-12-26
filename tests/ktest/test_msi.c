/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Message-signalled IRQs: each allocation is a distinct IRQ with its own
 * message, a handler can be requested on it, and a freed one comes back.
 * Delivery itself is proven by the devices that use it.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/errno.h>
#include <ir0/irq.h>
#include <ir0/msi.h>

static void msi_test_handler(uint32_t irq, void *data)
{
	(void)irq;
	(void)data;
}

void ktest_msi_irq_contract(void)
{
	uint64_t addr_a = 0;
	uint64_t addr_b = 0;
	uint32_t data_a = 0;
	uint32_t data_b = 0;
	int a;
	int b;
	int c;

	KTEST_BEGIN("msi_irq_contract");

	a = msi_irq_alloc();
	if (a == -ENODEV)
	{
		/* The architecture has no MSI: nothing else is handed out. */
		KASSERT_EQ(msi_irq_message(0, &addr_a, &data_a), -EINVAL);
		KTEST_END();
		return;
	}
	KASSERT_GE(a, 0);
	b = msi_irq_alloc();
	KASSERT_GE(b, 0);
	KASSERT(a != b);
	KASSERT_EQ(msi_irq_message((uint32_t)a, &addr_a, &data_a), 0);
	KASSERT_EQ(msi_irq_message((uint32_t)b, &addr_b, &data_b), 0);
	KASSERT(data_a != data_b);
	KASSERT(addr_a != 0);
	KASSERT_EQ(irq_request((uint32_t)a, msi_test_handler, NULL, "ktest-msi"), 0);
	KASSERT_EQ(irq_request((uint32_t)a, msi_test_handler, NULL, "ktest-msi"),
		   -EBUSY);
	irq_free((uint32_t)a, NULL);
	msi_irq_free((uint32_t)a);
	msi_irq_free((uint32_t)b);
	KASSERT_EQ(msi_irq_message((uint32_t)b, &addr_b, &data_b), -EINVAL);
	/* Both came back: the next allocation is one of them. */
	c = msi_irq_alloc();
	KASSERT(c == a || c == b);
	msi_irq_free((uint32_t)c);

	KTEST_END();
}
