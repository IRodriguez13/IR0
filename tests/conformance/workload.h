/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2025-2026 Iván Rodriguez
 *
 * File: workload.h
 * Description: The integration workload's harness (workload.c) and the
 *              interface of its profiles (wl_<profile>.c, one linked in).
 */

#ifndef IR0_TESTS_WORKLOAD_H
#define IR0_TESTS_WORKLOAD_H

#include "rt.h"

#ifndef WL_SEED
#define WL_SEED 1UL
#endif
#ifndef WL_SEC
#define WL_SEC 30L
#endif

#define PG 4096UL
#define MB (1024UL * 1024UL)
#define THREAD_FLAGS 0x00010f00UL
#define WL_EXIT_ARG "--wl-exit"

/* The machine a profile scales to. */
struct wl_env
{
	int guest;              /* init of a guest, not a host program */
	int cpus;
	long self;
	unsigned long total;    /* memory of the machine */
	unsigned long budget;   /* what the profile may use: free, or capped */
	const char *base;       /* a writable directory */
	const char *exe;        /* this program: exe WL_EXIT_ARG exits at once */
};

/* The profile's name for the header line. */
extern const char wl_profile[];

/*
 * Runs the profile for WL_SEC seconds, printing a "# second" line at least
 * every few seconds and its metrics at the end. Returns 0, or why it fails.
 */
const char *wl_run(const struct wl_env *env);

void put_n(const char *label, long v);
void put_mb(const char *label, unsigned long bytes);
long now_ns(void);
unsigned long next_rand(unsigned long *s);
int is_err(long r);
void futex_wait(volatile int *w, int val, long ns);
void futex_wake(volatile int *w);

#endif
