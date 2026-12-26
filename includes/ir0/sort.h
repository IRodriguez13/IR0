/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sort.h
 * Description: In-place sort of an array (Linux sort()).
 */

#pragma once

#include <stddef.h>

/*
 * Sort the @num elements of @size bytes at @base in the order of @cmp
 * (< 0, 0 or > 0 as its first argument goes before, with or after the
 * second). O(n log n) in every case, no allocation, not stable.
 */
void sort(void *base, size_t num, size_t size,
	  int (*cmp)(const void *a, const void *b));
