/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: gfp.h
 * Description: What an allocation may do to find memory (Linux gfp.h,
 *              sched/mm.h memalloc scopes): sleep in direct reclaim,
 *              start I/O for it, enter a filesystem for it.
 */

#pragma once

/* It may sleep and reclaim (Linux __GFP_DIRECT_RECLAIM). */
#define __GFP_DIRECT_RECLAIM	0x1U
/* Reclaim may write pages out, to swap or a disk (Linux __GFP_IO). */
#define __GFP_IO		0x2U
/* Reclaim may call into a filesystem (Linux __GFP_FS). */
#define __GFP_FS		0x4U

/* It may take the frames kept for the kernel (Linux __GFP_HIGH). */
#define __GFP_HIGH		0x8U

/* Never sleeps nor reclaims: interrupts, spinlocks held, page tables. */
#define GFP_ATOMIC	__GFP_HIGH
/* The same for the pages of programs, which leave the kernel its frames. */
#define GFP_NOWAIT	0U
/* The block layer and the swap path: reclaim that starts no I/O. */
#define GFP_NOIO	__GFP_DIRECT_RECLAIM
/* A filesystem with its locks held: I/O, but no filesystem. */
#define GFP_NOFS	(__GFP_DIRECT_RECLAIM | __GFP_IO)
/* Process context with no lock held: any reclaim. */
#define GFP_KERNEL	(__GFP_DIRECT_RECLAIM | __GFP_IO | __GFP_FS)

typedef unsigned int gfp_t;

/*
 * Scopes in which every allocation of the running task drops __GFP_IO
 * (noio) or __GFP_FS (nofs), whatever it asked (Linux memalloc_noio_save()).
 * save returns what restore puts back; scopes nest.
 */
unsigned int memalloc_noio_save(void);
void memalloc_noio_restore(unsigned int flags);
unsigned int memalloc_nofs_save(void);
void memalloc_nofs_restore(unsigned int flags);

/* @gfp as the running task's scopes allow it (Linux current_gfp_context()). */
gfp_t current_gfp_context(gfp_t gfp);
