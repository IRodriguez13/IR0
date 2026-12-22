/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * NUMA memory policies (Linux mm/mempolicy.c) on a machine with one memory
 * node, node 0: the policies are kept and reported as Linux does, and every
 * page is on node 0 whatever they say.
 */

#pragma once

#include <stdint.h>
#include <ir0/types.h>

/*
 * The policy of a task or of a mapping (Linux struct mempolicy). All zero
 * is MPOL_DEFAULT: the task's policy for a mapping, local for a task.
 */
struct mempolicy_spec
{
	unsigned short mode;	/* enum mempolicy_mode */
	unsigned short flags;	/* MPOL_F_STATIC_NODES, MPOL_F_RELATIVE_NODES, ... */
	uint64_t nodes;		/* what the caller asked for, or in force */
};

int64_t sys_set_mempolicy(int mode, const unsigned long *nmask,
			  unsigned long maxnode);
int64_t sys_get_mempolicy(int *policy, unsigned long *nmask,
			  unsigned long maxnode, unsigned long addr,
			  unsigned long flags);
int64_t sys_mbind(unsigned long start, unsigned long len, unsigned long mode,
		  const unsigned long *nmask, unsigned long maxnode,
		  unsigned int flags);
int64_t sys_migrate_pages(pid_t pid, unsigned long maxnode,
			  const unsigned long *old_nodes,
			  const unsigned long *new_nodes);
int64_t sys_move_pages(pid_t pid, unsigned long nr_pages, const void **pages,
		       const int *nodes, int *status, int flags);
