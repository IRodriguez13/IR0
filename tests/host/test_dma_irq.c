/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_dma_irq.c
 * Description: Host contracts for portable DMA alloc and IRQ dispatch.
 */

#include "test_harness.h"

#include <ir0/dma.h>
#include <ir0/errno.h>
#include <ir0/irq.h>
#include <stdint.h>
#include <string.h>

static uint32_t g_seen_irq;

/* Host backend of irq_request(): no interrupt controller to open. */
int irq_hw_enable(uint32_t irq)
{
	(void)irq;
	return 0;
}

/* Host backends of irq_init(): no vector table or controller. */
void irq_tables_init(void)
{
}

void irq_controller_init(void)
{
}

static void *g_seen_data;

static void test_irq_fn(uint32_t irq, void *data)
{
	g_seen_irq = irq;
	g_seen_data = data;
}

void test_dma_irq_contract(void)
{
	uintptr_t phys = 0;
	void *va;
	int marker = 7;
	int other = 8;

	TEST_BEGIN("dma_alloc_rejects_overflow_and_zero");
	ASSERT(dma_alloc(0, &phys) == NULL);
	ASSERT(dma_alloc(64, NULL) == NULL);
	ASSERT(dma_alloc((size_t)IR0_DMA_MAX_BYTES + 1U, &phys) == NULL);
	TEST_END();

	TEST_BEGIN("dma_alloc_lifecycle");
	va = dma_alloc(64, &phys);
	ASSERT(va != NULL);
	ASSERT(phys != 0);
	dma_sync_for_device(va, 64);
	dma_sync_for_cpu(va, 64);
	dma_free(va, 64);
	TEST_END();

	TEST_BEGIN("irq_request_dispatch");
	g_seen_irq = 0;
	g_seen_data = NULL;
	ASSERT(irq_request(200, NULL, NULL, "bad") == -EINVAL);
	ASSERT(irq_request(200, test_irq_fn, &marker, "testdev") == 0);
	ASSERT(irq_request(200, test_irq_fn, &marker, "testdev") == -EBUSY);
	ASSERT(irq_dispatch(200) == 0);
	ASSERT_EQ(g_seen_irq, 200U);
	ASSERT(g_seen_data == &marker);
	ASSERT(irq_dispatch(201) == -ENOENT);
	TEST_END();

	TEST_BEGIN("irq_shared_line");
	g_seen_irq = 0;
	g_seen_data = NULL;
	/* Two devices on the line: both handlers run, each with its own. */
	ASSERT(irq_request(200, test_irq_fn, &other, "otherdev") == 0);
	ASSERT(irq_request(200, test_irq_fn, NULL, "exclusive") == -EBUSY);
	ASSERT(strcmp(irq_name(200, 0), "testdev") == 0);
	ASSERT(strcmp(irq_name(200, 1), "otherdev") == 0);
	ASSERT(irq_name(200, 2) == NULL);
	ASSERT(irq_dispatch(200) == 0);
	ASSERT(g_seen_data == &other);
	/* One leaves, the other keeps the line. */
	irq_free(200, &other);
	ASSERT(irq_dispatch(200) == 0);
	ASSERT(g_seen_data == &marker);
	irq_free(200, &marker);
	ASSERT(irq_dispatch(200) == -ENOENT);
	/* A line requested without data is not shared. */
	ASSERT(irq_request(200, test_irq_fn, NULL, "exclusive") == 0);
	ASSERT(irq_request(200, test_irq_fn, &marker, "testdev") == -EBUSY);
	irq_free(200, NULL);
	TEST_END();
}
