/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cleanup.h
 * Description: Scope-based release (Linux include/linux/cleanup.h subset).
 *
 * DEFINE_FREE(name, type, free) defines how a @type is released;
 * "type var __free(name) = ..." releases var when it goes out of scope, on
 * every return. Used for PATH_MAX buffers, too large for the kernel stack.
 */

#pragma once

#define __cleanup(func) __attribute__((__cleanup__(func)))

#define DEFINE_FREE(_name, _type, _free)                                      \
	static inline void __free_##_name(void *p)                            \
	{                                                                     \
		_type _T = *(_type *)p;                                       \
		_free;                                                        \
	}

#define __free(_name) __cleanup(__free_##_name)
