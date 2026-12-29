/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mm_alloc.h
 * Description: Portable physical-frame allocation policy.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/gfp.h>
#include <stdint.h>

/*
 * A frame. Without __GFP_DIRECT_RECLAIM it never reclaims; with it, a
 * bounded direct reclaim of what @gfp (and the task's memalloc scopes)
 * allows runs before it fails, and GFP_KERNEL of a user task fails only when
 * there is nobody to kill for it. Without __GFP_HIGH it leaves the last frames
 * to the kernel (Linux's min watermark): starting a task, a page table and
 * the I/O that frees memory need some when programs have taken all the rest.
 */
uintptr_t mm_alloc_frame(gfp_t gfp);

/* Are only the frames kept for the kernel left? */
int mm_frames_at_reserve(void);

/*
 * Is less than a pass of reclaim left above them? The killer asks this one: a
 * few frames that come and go are not memory that came back (Linux
 * __alloc_pages_may_oom() looks at the high watermark).
 */
int mm_frames_low(void);

/*
 * Is there RAM nobody uses? A cache whose pages go back to reclaim takes a new
 * one then, whatever it holds already, and reuses its oldest one otherwise
 * (Linux's low watermark).
 */
int mm_cache_may_grow(void);
