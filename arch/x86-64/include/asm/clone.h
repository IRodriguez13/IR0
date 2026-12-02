/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/*
 * x86_64 clone(2) takes (flags, newsp, parent_tid, child_tid, tls): the
 * generic order sys_clone() uses, so nothing moves.
 */
static inline void clone_abi_order(int **child_tid, unsigned long *tls)
{
	(void)child_tid;
	(void)tls;
}
