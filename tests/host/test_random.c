/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_random.c
 * Description: The input pool against the interrupts that feed it.
 */

#include "test_harness.h"

unsigned int host_random_init_overruns(void);
unsigned int host_random_seam_interrupts(void);

/*
 * random_init() runs with interrupts on, and every 64th one hashes into the
 * same pool. One in the middle of an update left buflen past the block, and
 * the pool's next write went over the kernel's memory.
 */
void test_random_pool_interrupts(void)
{
	TEST_BEGIN("random_pool_interrupts");
	ASSERT(host_random_seam_interrupts() != 0);
	ASSERT_EQ(host_random_init_overruns(), 0u);
	TEST_END();
}
