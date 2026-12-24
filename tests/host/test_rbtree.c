/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_rbtree.c
 * Description: lib/rbtree.c against a sorted array, with an augmented sum
 */

#include "test_harness.h"
#include <ir0/rbtree.h>
#include <stdlib.h>

#define RBT_KEYS 2000

struct rbt_item
{
	struct rb_node rb;
	int key;
	int in;
	long sum;	/* keys of the subtree */
};

static struct rbt_item rbt_items[RBT_KEYS];

static long rbt_sum(const struct rb_node *node)
{
	return node ? rb_entry(node, struct rbt_item, rb)->sum : 0;
}

static void rbt_compute(struct rb_node *node)
{
	struct rbt_item *it = rb_entry(node, struct rbt_item, rb);

	it->sum = it->key + rbt_sum(node->rb_left) + rbt_sum(node->rb_right);
}

static const struct rb_augment_callbacks rbt_aug = { .compute = rbt_compute };

static void rbt_insert(struct rb_root *root, struct rbt_item *it)
{
	struct rb_node **link = &root->rb_node;
	struct rb_node *parent = NULL;

	while (*link)
	{
		parent = *link;
		link = it->key < rb_entry(parent, struct rbt_item, rb)->key ?
			       &parent->rb_left :
			       &parent->rb_right;
	}
	rb_link_node(&it->rb, parent, link);
	rb_insert_augmented(&it->rb, root, &rbt_aug);
}

static int rb_is_red_child(const struct rb_node *node)
{
	return node && node->rb_red;
}

/* Black height of @node, or -1 when a rule is broken under it. */
static int rbt_check(const struct rb_node *node, const struct rb_node *parent)
{
	int left;
	int right;

	if (!node)
		return 1;
	if (node->rb_parent != parent)
		return -1;
	if (node->rb_red && (rb_is_red_child(node->rb_left) || rb_is_red_child(node->rb_right)))
		return -1;
	if (rb_entry(node, const struct rbt_item, rb)->sum !=
	    rb_entry(node, const struct rbt_item, rb)->key + rbt_sum(node->rb_left) +
		    rbt_sum(node->rb_right))
		return -1;
	left = rbt_check(node->rb_left, node);
	right = rbt_check(node->rb_right, node);
	if (left < 0 || left != right)
		return -1;
	return left + !node->rb_red;
}

void test_rbtree_random(void)
{
	struct rb_root root = { 0 };
	struct rb_node *node;
	long want;
	int prev;
	int n;
	int i;

	TEST_BEGIN("rbtree_random_augmented");
	srand(7);
	for (i = 0; i < RBT_KEYS; i++)
		rbt_items[i].key = rand() % 500; /* duplicates on purpose */
	for (int round = 0; round < 20000; round++)
	{
		struct rbt_item *it = &rbt_items[rand() % RBT_KEYS];

		if (it->in)
			rb_erase_augmented(&it->rb, &root, &rbt_aug);
		else
			rbt_insert(&root, it);
		it->in = !it->in;
		if (round % 97)
			continue;
		ASSERT(!root.rb_node || !root.rb_node->rb_red);
		ASSERT(rbt_check(root.rb_node, NULL) > 0);
		want = 0;
		n = 0;
		for (i = 0; i < RBT_KEYS; i++)
		{
			if (rbt_items[i].in)
			{
				want += rbt_items[i].key;
				n++;
			}
		}
		ASSERT(rbt_sum(root.rb_node) == want);
		/* In order both ways, and every member once. */
		prev = -1;
		for (node = rb_first(&root); node; node = rb_next(node), n--)
		{
			ASSERT(rb_entry(node, struct rbt_item, rb)->key >= prev);
			prev = rb_entry(node, struct rbt_item, rb)->key;
		}
		ASSERT(n == 0);
		prev = 1 << 30;
		for (node = rb_last(&root); node; node = rb_prev(node))
		{
			ASSERT(rb_entry(node, struct rbt_item, rb)->key <= prev);
			prev = rb_entry(node, struct rbt_item, rb)->key;
		}
	}
	TEST_END();
}
