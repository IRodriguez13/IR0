/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mmap.h
 * Description: Per-process VMA list operations owned by mm/.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct mm_struct;
struct process;
struct mempolicy_spec;

/*
 * Give the regions of [start, end) protection @prot, splitting those that
 * stick out and joining what is alike afterwards. The caller updates the page
 * tables. 0 or -ENOMEM, with nothing changed.
 */
int mm_apply_vma_prot(struct process *p, uintptr_t start, uintptr_t end,
		      int prot);
/* The same for their vm_flags: set @set and clear @clear (madvise(2)). */
int mm_vma_set_flags(struct process *p, uintptr_t start, uintptr_t end,
		     unsigned int set, unsigned int clear);
/* The same for their memory policy (mbind(2)). */
int mm_vma_set_policy(struct process *p, uintptr_t start, uintptr_t end,
		      const struct mempolicy_spec *policy);

/* Index the list of @mm, in address order, in its tree (fork, exec). */
void vma_tree_build(struct mm_struct *mm);
