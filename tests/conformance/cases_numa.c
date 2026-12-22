/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_numa.c
 * Description: NUMA memory policies as Linux runs them on a machine with
 *              one memory node (set_mempolicy(2), get_mempolicy(2),
 *              mbind(2), migrate_pages(2), move_pages(2)).
 */

#include "conf.h"
#include <sys/mman.h>

#define PG RT_PAGE
/* Node mask lengths, in bits plus one as the calls take them. */
#define MAXNODE 65
/* <linux/mempolicy.h>, not in every libc. */
#define MPOL_DEFAULT_ 0
#define MPOL_PREFERRED_ 1
#define MPOL_BIND_ 2
#define MPOL_INTERLEAVE_ 3
#define MPOL_LOCAL_ 4
#define MPOL_F_STATIC_NODES_ (1 << 15)
#define MPOL_F_RELATIVE_NODES_ (1 << 14)
#define MPOL_F_NUMA_BALANCING_ (1 << 13)
#define MPOL_F_NODE_ 1
#define MPOL_F_ADDR_ 2
#define MPOL_F_MEMS_ALLOWED_ 4
#define MPOL_MF_MOVE_ 2
#define NODE0 1UL
#define NODE1 2UL

static long set_policy(int mode, unsigned long mask)
{
	return S3(SYS_set_mempolicy, mode, &mask, MAXNODE);
}

/* The task's policy and its node mask. */
static long get_policy(int *mode, unsigned long *mask)
{
	*mode = -1;
	*mask = ~0UL;
	return S5(SYS_get_mempolicy, mode, mask, MAXNODE, 0, 0);
}

static long map_pages(int pages)
{
	return S6(SYS_mmap, 0, pages * PG, PROT_READ | PROT_WRITE,
		  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

/* set_mempolicy(2) keeps the policy and get_mempolicy(2) reports it. */
int numa_task_policy(void)
{
	unsigned long mask;
	int mode;

	EXPECT(get_policy(&mode, &mask), 0);
	EXPECT(mode, MPOL_DEFAULT_);
	EXPECT(mask, 0);
	EXPECT(set_policy(MPOL_BIND_, NODE0), 0);
	EXPECT(get_policy(&mode, &mask), 0);
	EXPECT(mode, MPOL_BIND_);
	EXPECT(mask, NODE0);
	/* Preferred with no node is local. */
	EXPECT(set_policy(MPOL_PREFERRED_, 0), 0);
	EXPECT(get_policy(&mode, &mask), 0);
	EXPECT(mode, MPOL_LOCAL_);
	EXPECT(mask, 0);
	/* Static nodes are kept as asked, offline ones included. */
	EXPECT(set_policy(MPOL_INTERLEAVE_ | MPOL_F_STATIC_NODES_,
			  NODE0 | NODE1), 0);
	EXPECT(get_policy(&mode, &mask), 0);
	EXPECT(mode, MPOL_INTERLEAVE_ | MPOL_F_STATIC_NODES_);
	EXPECT(mask, NODE0 | NODE1);
	/* The next interleave node. */
	EXPECT(S5(SYS_get_mempolicy, &mode, 0, 0, 0, MPOL_F_NODE_), 0);
	EXPECT(mode, 0);
	EXPECT(set_policy(MPOL_DEFAULT_, 0), 0);
	EXPECT_ERR(S5(SYS_get_mempolicy, &mode, 0, 0, 0, MPOL_F_NODE_), EINVAL);
	EXPECT(get_policy(&mode, &mask), 0);
	EXPECT(mode, MPOL_DEFAULT_);
	return CONF_PASS;
}

/* What set_mempolicy(2) and get_mempolicy(2) refuse. */
int numa_policy_errors(void)
{
	unsigned long mask = 0;
	int mode;

	EXPECT_ERR(set_policy(MPOL_DEFAULT_, NODE0), EINVAL);
	EXPECT_ERR(set_policy(MPOL_BIND_, 0), EINVAL);
	EXPECT_ERR(set_policy(MPOL_BIND_, NODE1), EINVAL);
	EXPECT_ERR(set_policy(MPOL_LOCAL_, NODE0), EINVAL);
	EXPECT_ERR(set_policy(99, NODE0), EINVAL);
	EXPECT_ERR(set_policy(MPOL_BIND_ | MPOL_F_STATIC_NODES_ |
			      MPOL_F_RELATIVE_NODES_, NODE0), EINVAL);
	EXPECT_ERR(set_policy(MPOL_INTERLEAVE_ | MPOL_F_NUMA_BALANCING_,
			      NODE0), EINVAL);
	EXPECT_ERR(S3(SYS_set_mempolicy, MPOL_BIND_, &mask, 1 << 20), EINVAL);
	EXPECT_ERR(S5(SYS_get_mempolicy, &mode, &mask, 0, 0, 0), EINVAL);
	EXPECT_ERR(S5(SYS_get_mempolicy, &mode, 0, 0, 0, 8), EINVAL);
	EXPECT_ERR(S5(SYS_get_mempolicy, &mode, 0, 0, 4096, 0), EINVAL);
	EXPECT_ERR(S5(SYS_get_mempolicy, &mode, 0, 0, 0,
		      MPOL_F_MEMS_ALLOWED_ | MPOL_F_NODE_), EINVAL);
	EXPECT(S5(SYS_get_mempolicy, &mode, &mask, MAXNODE, 0,
		  MPOL_F_MEMS_ALLOWED_), 0);
	EXPECT(mode, 0);
	EXPECT(mask, NODE0);
	return CONF_PASS;
}

/*
 * mbind(2) gives part of a mapping its own policy, which get_mempolicy(2)
 * reports by address; a hole in the range fails it.
 */
int numa_mbind_ranges(void)
{
	unsigned long mask = NODE0;
	unsigned long got;
	long base;
	int mode;

	OK(base, map_pages(4));
	EXPECT(S6(SYS_mbind, base + PG, 2 * PG, MPOL_BIND_, &mask, MAXNODE, 0),
	       0);
	EXPECT(S5(SYS_get_mempolicy, &mode, &got, MAXNODE, base + PG,
		  MPOL_F_ADDR_), 0);
	EXPECT(mode, MPOL_BIND_);
	EXPECT(got, NODE0);
	EXPECT(S5(SYS_get_mempolicy, &mode, &got, MAXNODE, base,
		  MPOL_F_ADDR_), 0);
	EXPECT(mode, MPOL_DEFAULT_);
	EXPECT(got, 0);
	*(volatile char *)base = 1;
	EXPECT(S5(SYS_get_mempolicy, &mode, 0, 0, base,
		  MPOL_F_ADDR_ | MPOL_F_NODE_), 0);
	EXPECT(mode, 0);
	EXPECT_ERR(S6(SYS_mbind, base + 1, PG, MPOL_BIND_, &mask, MAXNODE, 0),
		   EINVAL);
	EXPECT_ERR(S6(SYS_mbind, base, PG, MPOL_BIND_, &mask, MAXNODE, 64),
		   EINVAL);
	EXPECT(S2(SYS_munmap, base + 3 * PG, PG), 0);
	EXPECT_ERR(S6(SYS_mbind, base + 2 * PG, 2 * PG, MPOL_BIND_, &mask,
		      MAXNODE, 0), EFAULT);
	EXPECT_ERR(S5(SYS_get_mempolicy, &mode, &got, MAXNODE, base + 3 * PG,
		      MPOL_F_ADDR_), EFAULT);
	/* Back to the task's policy. */
	EXPECT(S6(SYS_mbind, base + PG, 2 * PG, MPOL_DEFAULT_, 0, 0, 0), 0);
	EXPECT(S5(SYS_get_mempolicy, &mode, &got, MAXNODE, base + PG,
		  MPOL_F_ADDR_), 0);
	EXPECT(mode, MPOL_DEFAULT_);
	EXPECT(S2(SYS_munmap, base, 3 * PG), 0);
	return CONF_PASS;
}

/*
 * move_pages(2) tells where pages are: node 0, -ENOENT before the first
 * touch, -EFAULT outside any mapping; an offline node is ENODEV.
 * migrate_pages(2) has nothing to move.
 */
int numa_move_pages(void)
{
	unsigned long old = NODE0;
	unsigned long new = NODE0;
	void *pages[3];
	int nodes[3] = { 0, 0, 0 };
	int status[3];
	long base;

	OK(base, map_pages(3));
	EXPECT(S2(SYS_munmap, base + 2 * PG, PG), 0);
	*(volatile char *)base = 1;
	pages[0] = (void *)base;
	pages[1] = (void *)(base + PG);
	pages[2] = (void *)(base + 2 * PG);
	EXPECT(S6(SYS_move_pages, 0, 3, pages, 0, status, 0), 0);
	EXPECT(status[0], 0);
	EXPECT(status[1], -ENOENT);
	EXPECT(status[2], -EFAULT);
	EXPECT(S6(SYS_move_pages, 0, 1, pages, nodes, status, MPOL_MF_MOVE_),
	       0);
	EXPECT(status[0], 0);
	nodes[0] = 5;
	EXPECT_ERR(S6(SYS_move_pages, 0, 1, pages, nodes, status,
		      MPOL_MF_MOVE_), ENODEV);
	EXPECT_ERR(S6(SYS_move_pages, 0, 1, pages, 0, status, 64), EINVAL);
	EXPECT(S4(SYS_migrate_pages, 0, MAXNODE, &old, &new), 0);
	EXPECT_ERR(S4(SYS_migrate_pages, 0x3ffffff0, MAXNODE, &old, &new),
		   ESRCH);
	EXPECT(S2(SYS_munmap, base, 2 * PG), 0);
	return CONF_PASS;
}
