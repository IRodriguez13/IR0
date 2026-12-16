/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: page_tree.c
 * Description: Sparse table from a page index to a frame.
 */

#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/page_tree.h>
#include <stddef.h>

#define NODE_SHIFT 9
#define NODE_SLOTS (1U << NODE_SHIFT)

/* Whether @index lies past what a tree of @levels can hold. */
static int tree_past(unsigned int levels, uint64_t index)
{
	return levels * NODE_SHIFT < 64 && (index >> (levels * NODE_SHIFT)) != 0;
}

static unsigned int tree_slot(unsigned int level, uint64_t index)
{
	return (unsigned int)(index >> (level * NODE_SHIFT)) & (NODE_SLOTS - 1);
}

uintptr_t page_tree_load(const struct page_tree *t, uint64_t index)
{
	void **node = t->root;
	unsigned int level = t->levels;

	if (!node || tree_past(level, index))
		return 0;
	while (--level > 0)
	{
		node = node[tree_slot(level, index)];
		if (!node)
			return 0;
	}
	return (uintptr_t)node[tree_slot(0, index)];
}

int page_tree_store(struct page_tree *t, uint64_t index, uintptr_t value)
{
	unsigned int level;
	void **node;

	if (value == 0 && page_tree_load(t, index) == 0)
		return 0;
	while (!t->root || tree_past(t->levels, index))
	{
		node = kcalloc(NODE_SLOTS, sizeof(*node));
		if (!node)
			return -ENOMEM;
		node[0] = t->root;
		t->root = node;
		t->levels++;
	}
	node = t->root;
	for (level = t->levels - 1; level > 0; level--)
	{
		void **slot = &node[tree_slot(level, index)];

		if (!*slot)
			*slot = kcalloc(NODE_SLOTS, sizeof(*node));
		node = *slot;
		if (!node)
			return -ENOMEM;
	}
	node[tree_slot(0, index)] = (void *)value;
	return 0;
}

/* page_tree_next() below @node, whose first index is @base. */
static uintptr_t tree_next(void *const *node, unsigned int level, uint64_t base,
			   uint64_t *index)
{
	unsigned int shift = level * NODE_SHIFT;
	uint64_t i = *index > base ? (*index - base) >> shift : 0;

	for (; i < NODE_SLOTS; i++)
	{
		uint64_t at = base + (i << shift);
		uintptr_t value = (uintptr_t)node[i];

		if (!value)
			continue;
		if (level > 0)
			value = tree_next(node[i], level - 1, at, index);
		else
			*index = at;
		if (value)
			return value;
	}
	return 0;
}

uintptr_t page_tree_next(const struct page_tree *t, uint64_t *index)
{
	return t->root ? tree_next(t->root, t->levels - 1, 0, index) : 0;
}

static void tree_free(void **node, unsigned int level)
{
	unsigned int i;

	for (i = 0; level > 0 && i < NODE_SLOTS; i++)
	{
		if (node[i])
			tree_free(node[i], level - 1);
	}
	kfree(node);
}

void page_tree_destroy(struct page_tree *t)
{
	if (t->root)
		tree_free(t->root, t->levels - 1);
	t->root = NULL;
	t->levels = 0;
}
