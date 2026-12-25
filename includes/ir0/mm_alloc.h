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
 * allows runs before it fails. Callers still own the final OOM policy.
 */
uintptr_t mm_alloc_frame(gfp_t gfp);
