/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: page_tree.h
 * Description: Sparse table from a page index to a frame.
 */

#pragma once

#include <stdint.h>

/*
 * The pages of a file (Linux struct xarray in address_space): a radix tree of
 * 512-slot nodes, as deep as the largest index in it needs. An empty tree is
 * all zeros. A value is a frame address, whose low bits are the owner's; 0 is
 * no page. The owner serializes the calls.
 */
struct page_tree
{
	void **root;
	unsigned int levels;
};

uintptr_t page_tree_load(const struct page_tree *t, uint64_t index);
/* 0, or -ENOMEM when a node is missing; storing 0 never fails. */
int page_tree_store(struct page_tree *t, uint64_t index, uintptr_t value);
/* The first value at *@index or after, with its index there; 0: no more. */
uintptr_t page_tree_next(const struct page_tree *t, uint64_t *index);
/* Free the nodes, not what the values name. The tree is empty again. */
void page_tree_destroy(struct page_tree *t);
