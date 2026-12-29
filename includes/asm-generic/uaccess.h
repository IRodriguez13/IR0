/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: uaccess.h
 * Description: Copies to and from the program for an ISA without its own.
 */

#pragma once

#include <stddef.h>

/*
 * The bytes at the end that were not copied: here all of them, and the
 * caller goes through the page tables.
 */
static inline size_t raw_copy_to_user(void *to, const void *from, size_t n)
{
	(void)to;
	(void)from;
	return n;
}

static inline size_t raw_copy_from_user(void *to, const void *from, size_t n)
{
	(void)to;
	(void)from;
	return n;
}

static inline size_t raw_clear_user(void *to, size_t n)
{
	(void)to;
	return n;
}
