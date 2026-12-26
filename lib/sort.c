/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sort.c
 * Description: Heap sort (Linux lib/sort.c).
 */

#include <ir0/sort.h>

static void swap_bytes(char *a, char *b, size_t size)
{
	while (size--)
	{
		char t = *a;

		*a++ = *b;
		*b++ = t;
	}
}

/* Move the element at @i down until neither child goes after it. */
static void sift_down(char *base, size_t i, size_t num, size_t size,
		      int (*cmp)(const void *a, const void *b))
{
	size_t child;

	while ((child = 2 * i + 1) < num)
	{
		if (child + 1 < num &&
		    cmp(base + child * size, base + (child + 1) * size) < 0)
			child++;
		if (cmp(base + i * size, base + child * size) >= 0)
			return;
		swap_bytes(base + i * size, base + child * size, size);
		i = child;
	}
}

void sort(void *base, size_t num, size_t size,
	  int (*cmp)(const void *a, const void *b))
{
	char *b = base;
	size_t i;

	for (i = num / 2; i-- > 0;)
		sift_down(b, i, num, size, cmp);
	for (i = num; i-- > 1;)
	{
		swap_bytes(b, b + i * size, size);
		sift_down(b, 0, i, size, cmp);
	}
}
