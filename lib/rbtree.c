/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rbtree.c
 * Description: Augmented red-black tree (the textbook algorithm)
 */

#include <ir0/rbtree.h>

/*
 * A missing child is a black leaf. Rotations keep the set of nodes under the
 * top of the rotated pair, so only the two rotated nodes need new values.
 */

static int rb_is_red(const struct rb_node *node)
{
	return node && node->rb_red;
}

/* Hang @new where @old hung under @parent. */
static void rb_change_child(struct rb_root *root, struct rb_node *parent,
			    struct rb_node *old, struct rb_node *new)
{
	if (!parent)
		root->rb_node = new;
	else if (parent->rb_left == old)
		parent->rb_left = new;
	else
		parent->rb_right = new;
}

static void rb_rotate_left(struct rb_root *root, struct rb_node *x,
			   const struct rb_augment_callbacks *aug)
{
	struct rb_node *y = x->rb_right;

	x->rb_right = y->rb_left;
	if (y->rb_left)
		y->rb_left->rb_parent = x;
	y->rb_parent = x->rb_parent;
	rb_change_child(root, x->rb_parent, x, y);
	y->rb_left = x;
	x->rb_parent = y;
	aug->compute(x);
	aug->compute(y);
}

static void rb_rotate_right(struct rb_root *root, struct rb_node *x,
			    const struct rb_augment_callbacks *aug)
{
	struct rb_node *y = x->rb_left;

	x->rb_left = y->rb_right;
	if (y->rb_right)
		y->rb_right->rb_parent = x;
	y->rb_parent = x->rb_parent;
	rb_change_child(root, x->rb_parent, x, y);
	y->rb_right = x;
	x->rb_parent = y;
	aug->compute(x);
	aug->compute(y);
}

void rb_propagate(struct rb_node *node, const struct rb_augment_callbacks *aug)
{
	for (; node; node = node->rb_parent)
		aug->compute(node);
}

void rb_insert_augmented(struct rb_node *node, struct rb_root *root,
			 const struct rb_augment_callbacks *aug)
{
	struct rb_node *parent;

	rb_propagate(node, aug);
	while ((parent = node->rb_parent) && parent->rb_red)
	{
		struct rb_node *gparent = parent->rb_parent;
		struct rb_node *uncle;

		if (parent == gparent->rb_left)
		{
			uncle = gparent->rb_right;
			if (rb_is_red(uncle))
			{
				parent->rb_red = 0;
				uncle->rb_red = 0;
				gparent->rb_red = 1;
				node = gparent;
				continue;
			}
			if (node == parent->rb_right)
			{
				rb_rotate_left(root, parent, aug);
				node = parent;
				parent = node->rb_parent;
			}
			parent->rb_red = 0;
			gparent->rb_red = 1;
			rb_rotate_right(root, gparent, aug);
		}
		else
		{
			uncle = gparent->rb_left;
			if (rb_is_red(uncle))
			{
				parent->rb_red = 0;
				uncle->rb_red = 0;
				gparent->rb_red = 1;
				node = gparent;
				continue;
			}
			if (node == parent->rb_left)
			{
				rb_rotate_right(root, parent, aug);
				node = parent;
				parent = node->rb_parent;
			}
			parent->rb_red = 0;
			gparent->rb_red = 1;
			rb_rotate_left(root, gparent, aug);
		}
	}
	root->rb_node->rb_red = 0;
}

/* @node (maybe a leaf) under @parent lost one black on its path. */
static void rb_erase_fixup(struct rb_node *node, struct rb_node *parent,
			   struct rb_root *root,
			   const struct rb_augment_callbacks *aug)
{
	while (node != root->rb_node && !rb_is_red(node))
	{
		struct rb_node *sibling;

		if (node == parent->rb_left)
		{
			sibling = parent->rb_right;
			if (sibling->rb_red)
			{
				sibling->rb_red = 0;
				parent->rb_red = 1;
				rb_rotate_left(root, parent, aug);
				sibling = parent->rb_right;
			}
			if (!rb_is_red(sibling->rb_left) && !rb_is_red(sibling->rb_right))
			{
				sibling->rb_red = 1;
				node = parent;
				parent = node->rb_parent;
				continue;
			}
			if (!rb_is_red(sibling->rb_right))
			{
				sibling->rb_left->rb_red = 0;
				sibling->rb_red = 1;
				rb_rotate_right(root, sibling, aug);
				sibling = parent->rb_right;
			}
			sibling->rb_red = parent->rb_red;
			parent->rb_red = 0;
			sibling->rb_right->rb_red = 0;
			rb_rotate_left(root, parent, aug);
		}
		else
		{
			sibling = parent->rb_left;
			if (sibling->rb_red)
			{
				sibling->rb_red = 0;
				parent->rb_red = 1;
				rb_rotate_right(root, parent, aug);
				sibling = parent->rb_left;
			}
			if (!rb_is_red(sibling->rb_left) && !rb_is_red(sibling->rb_right))
			{
				sibling->rb_red = 1;
				node = parent;
				parent = node->rb_parent;
				continue;
			}
			if (!rb_is_red(sibling->rb_left))
			{
				sibling->rb_right->rb_red = 0;
				sibling->rb_red = 1;
				rb_rotate_left(root, sibling, aug);
				sibling = parent->rb_left;
			}
			sibling->rb_red = parent->rb_red;
			parent->rb_red = 0;
			sibling->rb_left->rb_red = 0;
			rb_rotate_right(root, parent, aug);
		}
		node = root->rb_node;
	}
	if (node)
		node->rb_red = 0;
}

void rb_erase_augmented(struct rb_node *node, struct rb_root *root,
			const struct rb_augment_callbacks *aug)
{
	struct rb_node *child;
	struct rb_node *parent;
	int was_black;

	if (!node->rb_left || !node->rb_right)
	{
		child = node->rb_left ? node->rb_left : node->rb_right;
		parent = node->rb_parent;
		was_black = !node->rb_red;
		rb_change_child(root, parent, node, child);
		if (child)
			child->rb_parent = parent;
	}
	else
	{
		/* The successor takes @node's place and colour. */
		struct rb_node *next = node->rb_right;

		while (next->rb_left)
			next = next->rb_left;
		was_black = !next->rb_red;
		child = next->rb_right;
		if (next->rb_parent == node)
			parent = next;
		else
		{
			parent = next->rb_parent;
			parent->rb_left = child;
			if (child)
				child->rb_parent = parent;
			next->rb_right = node->rb_right;
			node->rb_right->rb_parent = next;
		}
		next->rb_left = node->rb_left;
		node->rb_left->rb_parent = next;
		next->rb_red = node->rb_red;
		next->rb_parent = node->rb_parent;
		rb_change_child(root, node->rb_parent, node, next);
	}
	rb_propagate(parent, aug);
	if (was_black)
		rb_erase_fixup(child, parent, root, aug);
}

struct rb_node *rb_first(const struct rb_root *root)
{
	struct rb_node *node = root->rb_node;

	while (node && node->rb_left)
		node = node->rb_left;
	return node;
}

struct rb_node *rb_last(const struct rb_root *root)
{
	struct rb_node *node = root->rb_node;

	while (node && node->rb_right)
		node = node->rb_right;
	return node;
}

struct rb_node *rb_next(const struct rb_node *node)
{
	const struct rb_node *parent;

	if (node->rb_right)
	{
		node = node->rb_right;
		while (node->rb_left)
			node = node->rb_left;
		return (struct rb_node *)node;
	}
	while ((parent = node->rb_parent) && node == parent->rb_right)
		node = parent;
	return (struct rb_node *)parent;
}

struct rb_node *rb_prev(const struct rb_node *node)
{
	const struct rb_node *parent;

	if (node->rb_left)
	{
		node = node->rb_left;
		while (node->rb_right)
			node = node->rb_right;
		return (struct rb_node *)node;
	}
	while ((parent = node->rb_parent) && node == parent->rb_left)
		node = parent;
	return (struct rb_node *)parent;
}

static void rb_no_compute(struct rb_node *node)
{
	(void)node;
}

static const struct rb_augment_callbacks rb_plain = { .compute = rb_no_compute };

void rb_insert(struct rb_node *node, struct rb_root *root)
{
	rb_insert_augmented(node, root, &rb_plain);
}

void rb_erase(struct rb_node *node, struct rb_root *root)
{
	rb_erase_augmented(node, root, &rb_plain);
}
