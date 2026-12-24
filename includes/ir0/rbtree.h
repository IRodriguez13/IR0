/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rbtree.h
 * Description: Intrusive augmented red-black tree (Linux lib/rbtree.c names)
 */

#pragma once

#include <stddef.h>

/* The structure of type @type whose member @member is the node @ptr. */
#define rb_entry(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))

/*
 * A node lives inside the structure it orders. The owner walks the tree to
 * find where a new node goes, links it there with rb_link_node(), then
 * rebalances with rb_insert_augmented(). The owner serializes the calls.
 */
struct rb_node
{
	struct rb_node *rb_parent;
	struct rb_node *rb_left;
	struct rb_node *rb_right;
	unsigned char rb_red;
};

/* An empty tree is all zeros (Linux RB_ROOT). */
struct rb_root
{
	struct rb_node *rb_node;
};

/*
 * What the owner keeps per subtree (Linux struct rb_augment_callbacks, in one
 * callback): @compute sets @node's value from its own and its children's. The
 * tree calls it on every node whose subtree changed, children first.
 */
struct rb_augment_callbacks
{
	void (*compute)(struct rb_node *node);
};

static inline void rb_link_node(struct rb_node *node, struct rb_node *parent,
				struct rb_node **link)
{
	node->rb_parent = parent;
	node->rb_left = NULL;
	node->rb_right = NULL;
	node->rb_red = 1;
	*link = node;
}

/* Rebalance after rb_link_node(); the values up to the root are recomputed. */
void rb_insert_augmented(struct rb_node *node, struct rb_root *root,
			 const struct rb_augment_callbacks *aug);
/* Take @node out of @root. */
void rb_erase_augmented(struct rb_node *node, struct rb_root *root,
			const struct rb_augment_callbacks *aug);
/* The same for a tree that keeps no value per subtree. */
void rb_insert(struct rb_node *node, struct rb_root *root);
void rb_erase(struct rb_node *node, struct rb_root *root);
/* The owner changed @node's own value: recompute it and its ancestors. */
void rb_propagate(struct rb_node *node, const struct rb_augment_callbacks *aug);

/* In-order walk; NULL at either end. */
struct rb_node *rb_first(const struct rb_root *root);
struct rb_node *rb_last(const struct rb_root *root);
struct rb_node *rb_next(const struct rb_node *node);
struct rb_node *rb_prev(const struct rb_node *node);
