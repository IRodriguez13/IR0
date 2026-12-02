/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/*
 * arm64 clone(2) takes (flags, newsp, parent_tid, tls, child_tid), the
 * Linux CONFIG_CLONE_BACKWARDS order. sys_clone()
 * works in the generic (.., child_tid, tls) order.
 */
static inline void clone_abi_order(int **child_tid, unsigned long *tls)
{
	unsigned long fourth = (unsigned long)*child_tid;

	*child_tid = (int *)*tls;
	*tls = fourth;
}
