/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mempolicy.c
 * Description: NUMA memory policies (Linux mm/mempolicy.c and the
 * move_pages(2) of mm/migrate.c) with one memory node, node 0: what a
 * caller sets is checked and reported as Linux does; every page already
 * is where any policy wants it.
 */

#include <ir0/mempolicy.h>
#include <mm/mmap.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/mm_struct.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/vma.h>
#include <linux/mempolicy.h>
#include <string.h>

/* Nodes a node mask can name (Linux MAX_NUMNODES): one word. */
#define NUMA_MAX_NODES 64
/* The online memory nodes (N_MEMORY): node 0. */
#define NUMA_ONLINE_NODES 1ULL
/* Linux nr_node_ids. */
#define NUMA_NR_NODE_IDS 1UL
/* The longest node mask a call may pass, in bits (a page of them). */
#define NUMA_MASK_BITS_MAX (PAGE_SIZE_4KB * 8UL)
/* Pages move_pages(2) looks at per mmap_lock hold. */
#define NUMA_MOVE_BATCH 32

/*
 * Linux get_nodes(): the first @maxnode - 1 bits at @nmask. Bits past the
 * nodes a mask can name must be clear.
 */
static int numa_get_nodes(uint64_t *nodes, const unsigned long *nmask,
			  unsigned long maxnode)
{
	unsigned long words;
	unsigned long i;

	*nodes = 0;
	maxnode--;
	if (maxnode == 0 || !nmask)
		return 0;
	if (maxnode > NUMA_MASK_BITS_MAX)
		return -EINVAL;
	words = (maxnode + 63) / 64;
	for (i = 0; i < words; i++)
	{
		unsigned long bits = maxnode - i * 64;
		uint64_t word;

		if (copy_from_user(&word, nmask + i, sizeof(word)))
			return -EFAULT;
		if (bits < 64)
			word &= (1ULL << bits) - 1;
		if (i == 0)
			*nodes = word;
		else if (word)
			return -EINVAL;
	}
	return 0;
}

/* Linux copy_nodes_to_user(): @nodes as a mask of @maxnode - 1 bits. */
static int numa_put_nodes(unsigned long *nmask, unsigned long maxnode,
			  uint64_t nodes)
{
	unsigned long copy = ((maxnode - 1 + 63) / 64) * 8;

	if (copy > sizeof(nodes))
	{
		if (copy > PAGE_SIZE_4KB)
			return -EINVAL;
		if (clear_user((char *)nmask + sizeof(nodes),
			       copy - sizeof(nodes)))
			return -EFAULT;
		copy = sizeof(nodes);
	}
	return copy_to_user(nmask, &nodes, copy) ? -EFAULT : 0;
}

/* Linux sanitize_mpol_flags(): split @mode into the mode and its flags. */
static int numa_mode_split(int *mode, unsigned short *flags)
{
	*flags = (unsigned short)(*mode & MPOL_MODE_FLAGS);
	*mode &= ~MPOL_MODE_FLAGS;
	if ((unsigned int)*mode >= MPOL_MAX)
		return -EINVAL;
	if ((*flags & MPOL_F_STATIC_NODES) && (*flags & MPOL_F_RELATIVE_NODES))
		return -EINVAL;
	if ((*flags & MPOL_F_NUMA_BALANCING) && *mode != MPOL_BIND &&
	    *mode != MPOL_PREFERRED_MANY)
		return -EINVAL;
	return 0;
}

/*
 * Linux mpol_new() and mpol_set_nodemask(): the policy @mode with @flags
 * over @nodes, or -EINVAL when it names no online node.
 */
static int numa_policy_new(int mode, unsigned short flags, uint64_t nodes,
			   struct mempolicy_spec *out)
{
	uint64_t online;

	memset(out, 0, sizeof(*out));
	if (mode == MPOL_DEFAULT)
		return nodes ? -EINVAL : 0;
	if (mode == MPOL_PREFERRED && !nodes)
	{
		if (flags & MPOL_USER_NODEMASK_FLAGS)
			return -EINVAL;
		mode = MPOL_LOCAL;
	}
	else if (mode == MPOL_LOCAL)
	{
		if (nodes || (flags & MPOL_USER_NODEMASK_FLAGS))
			return -EINVAL;
	}
	else if (!nodes)
		return -EINVAL;
	out->mode = (unsigned short)mode;
	out->flags = flags;
	if (mode == MPOL_LOCAL)
		return 0;
	/* Relative nodes fold onto the online ones: any of them is node 0. */
	online = (flags & MPOL_F_RELATIVE_NODES) ? NUMA_ONLINE_NODES :
						    nodes & NUMA_ONLINE_NODES;
	if (!online)
		return -EINVAL;
	if (flags & MPOL_USER_NODEMASK_FLAGS)
		out->nodes = nodes;
	else
		out->nodes = mode == MPOL_PREFERRED ? online & -online : online;
	return 0;
}

/* The node mask get_mempolicy(2) reports for @pol. */
static uint64_t numa_policy_nodes(const struct mempolicy_spec *pol)
{
	return pol->mode == MPOL_DEFAULT || pol->mode == MPOL_LOCAL ?
	       0 : pol->nodes;
}

int64_t sys_set_mempolicy(int mode, const unsigned long *nmask,
			  unsigned long maxnode)
{
	struct mempolicy_spec pol;
	unsigned short flags;
	uint64_t nodes;
	int ret;

	ret = numa_mode_split(&mode, &flags);
	if (ret == 0)
		ret = numa_get_nodes(&nodes, nmask, maxnode);
	if (ret == 0)
		ret = numa_policy_new(mode, flags, nodes, &pol);
	if (ret == 0)
		process_get_current()->mempolicy = pol;
	return ret;
}

/* The policy of the mapping at @addr (Linux __get_vma_policy()). */
static int numa_vma_policy(process_t *p, unsigned long addr,
			   struct mempolicy_spec *pol)
{
	struct mmap_region *vma;
	int ret = -EFAULT;

	if (!p->mm)
		return -EFAULT;
	mmap_write_lock(p->mm);
	vma = find_vma(p, (uintptr_t)addr);
	if (vma)
	{
		*pol = vma->policy;
		ret = 0;
	}
	mmap_write_unlock(p->mm);
	return ret;
}

int64_t sys_get_mempolicy(int *policy, unsigned long *nmask,
			  unsigned long maxnode, unsigned long addr,
			  unsigned long flags)
{
	process_t *p = process_get_current();
	struct mempolicy_spec pol = p->mempolicy;
	uint64_t nodes;
	int pval;

	if (nmask && maxnode < NUMA_NR_NODE_IDS)
		return -EINVAL;
	if (flags & ~(unsigned long)(MPOL_F_NODE | MPOL_F_ADDR |
				     MPOL_F_MEMS_ALLOWED))
		return -EINVAL;
	if (flags & MPOL_F_MEMS_ALLOWED)
	{
		if (flags & (MPOL_F_NODE | MPOL_F_ADDR))
			return -EINVAL;
		pval = 0;
		nodes = NUMA_ONLINE_NODES;
	}
	else
	{
		if (flags & MPOL_F_ADDR)
		{
			int ret = numa_vma_policy(p, addr, &pol);

			if (ret)
				return ret;
		}
		else if (addr)
			return -EINVAL;
		if (flags & MPOL_F_NODE)
		{
			/* The node of the page, or the next interleave one. */
			if (!(flags & MPOL_F_ADDR) &&
			    pol.mode != MPOL_INTERLEAVE &&
			    pol.mode != MPOL_WEIGHTED_INTERLEAVE)
				return -EINVAL;
			pval = 0;
		}
		else
			pval = pol.mode | (pol.flags & MPOL_MODE_FLAGS);
		nodes = numa_policy_nodes(&pol);
	}
	if (policy && copy_to_user(policy, &pval, sizeof(pval)))
		return -EFAULT;
	return nmask ? numa_put_nodes(nmask, maxnode, nodes) : 0;
}

int64_t sys_mbind(unsigned long start, unsigned long len, unsigned long mode,
		  const unsigned long *nmask, unsigned long maxnode,
		  unsigned int flags)
{
	process_t *p = process_get_current();
	struct mempolicy_spec pol;
	unsigned short mflags;
	int lmode = (int)mode;
	uint64_t nodes;
	uintptr_t end;
	uintptr_t va;
	int ret;

	ret = numa_mode_split(&lmode, &mflags);
	if (ret == 0)
		ret = numa_get_nodes(&nodes, nmask, maxnode);
	if (ret)
		return ret;
	/* Linux do_mbind(). */
	if (flags & ~(unsigned int)MPOL_MF_VALID)
		return -EINVAL;
	if ((flags & MPOL_MF_MOVE_ALL) && !capable(CAP_SYS_NICE))
		return -EPERM;
	if (start & (PAGE_SIZE_4KB - 1))
		return -EINVAL;
	if (len > UINTPTR_MAX - (PAGE_SIZE_4KB - 1))
		return -EINVAL;
	len = (len + PAGE_SIZE_4KB - 1) & ~(unsigned long)(PAGE_SIZE_4KB - 1);
	end = start + len;
	if (end < start)
		return -EINVAL;
	if (end == start)
		return 0;
	ret = numa_policy_new(lmode, mflags, nodes, &pol);
	if (ret)
		return ret;
	if (!p->mm)
		return -EFAULT;
	mmap_write_lock(p->mm);
	/* A hole in the range fails the call before anything changes. */
	for (va = start; va < end;)
	{
		struct mmap_region *vma = find_vma(p, va);

		if (!vma)
		{
			ret = -EFAULT;
			break;
		}
		va = vma_end(vma);
	}
	if (ret == 0)
		ret = mm_vma_set_policy(p, start, end, &pol);
	mmap_write_unlock(p->mm);
	return ret;
}

/*
 * The task @pid (0: the caller) whose pages a call may look at or move,
 * with a reference (Linux find_mm_struct(), uid subset of
 * PTRACE_MODE_READ_REALCREDS).
 */
static process_t *numa_get_task(pid_t pid, int *err)
{
	process_t *self = process_get_current();
	process_t *t;
	uint64_t flags = process_registry_lock();

	t = pid ? find_task_by_vpid(pid) : self;
	if (!t || process_is_zombie(t))
		*err = -ESRCH;
	else if (self->euid != 0 && self->uid != t->uid)
		*err = -EPERM;
	else
	{
		get_task_struct(t);
		process_registry_unlock(flags);
		return t;
	}
	process_registry_unlock(flags);
	return NULL;
}

int64_t sys_migrate_pages(pid_t pid, unsigned long maxnode,
			  const unsigned long *old_nodes,
			  const unsigned long *new_nodes)
{
	process_t *t __free(put_task) = NULL;
	uint64_t old;
	uint64_t new;
	int ret;

	ret = numa_get_nodes(&old, old_nodes, maxnode);
	if (ret == 0)
		ret = numa_get_nodes(&new, new_nodes, maxnode);
	if (ret)
		return ret;
	t = numa_get_task(pid, &ret);
	if (!t)
		return ret;
	if ((new & ~NUMA_ONLINE_NODES) && !capable(CAP_SYS_NICE))
		return -EPERM;
	if (!(new & NUMA_ONLINE_NODES))
		return -EINVAL;
	/* No page is left off the nodes asked for: none had to move. */
	return 0;
}

/* Linux do_pages_stat(): node 0, -ENOENT not present, -EFAULT unmapped. */
static int numa_page_status(process_t *t, uintptr_t va)
{
	if (!find_vma(t, va))
		return -EFAULT;
	return is_page_mapped_in_directory(process_pgd(t),
					   va & ~(uintptr_t)(PAGE_SIZE_4KB - 1),
					   NULL) == 1 ? 0 : -ENOENT;
}

int64_t sys_move_pages(pid_t pid, unsigned long nr_pages, const void **pages,
		       const int *nodes, int *status, int flags)
{
	process_t *t __free(put_task) = NULL;
	uint64_t va[NUMA_MOVE_BATCH];
	int st[NUMA_MOVE_BATCH];
	unsigned long done;
	int ret = 0;

	if (flags & ~(MPOL_MF_MOVE | MPOL_MF_MOVE_ALL))
		return -EINVAL;
	if ((flags & MPOL_MF_MOVE_ALL) && !capable(CAP_SYS_NICE))
		return -EPERM;
	t = numa_get_task(pid, &ret);
	if (!t)
		return ret;
	if (!t->mm)
		return -EINVAL;
	/*
	 * In batches: the user arrays are copied without mmap_lock, which a
	 * fault on them takes.
	 */
	for (done = 0; done < nr_pages && ret == 0;)
	{
		unsigned long n = nr_pages - done;
		unsigned long i;

		if (n > NUMA_MOVE_BATCH)
			n = NUMA_MOVE_BATCH;
		if (copy_from_user(va, pages + done, n * sizeof(va[0])))
			return -EFAULT;
		for (i = 0; nodes && i < n; i++)
		{
			int node;

			if (copy_from_user(&node, nodes + done + i, sizeof(node)))
				return -EFAULT;
			if (node < 0 || node >= NUMA_MAX_NODES ||
			    !(NUMA_ONLINE_NODES & (1ULL << node)))
			{
				ret = -ENODEV;
				n = i;
				break;
			}
		}
		mmap_write_lock(t->mm);
		for (i = 0; i < n; i++)
			st[i] = numa_page_status(t, (uintptr_t)va[i]);
		mmap_write_unlock(t->mm);
		if (n && copy_to_user(status + done, st, n * sizeof(st[0])))
			return -EFAULT;
		done += n;
	}
	return ret;
}
