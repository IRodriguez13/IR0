/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: process_exit.h
 * Description: Product-owned exit cleanup hooks (Linux do_exit owners).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

typedef struct process process_t;

/*
 * Linux kernel/exit.c do_exit() releases files, mm, notify and waiters
 * through subsystem owners. IR0 keeps that split: common process_exit()
 * always reparents, publishes the zombie and deschedules. Optional
 * owners below are skipped when a product image has not bound them.
 */
struct process_exit_services
{
	void (*exit_robust_list)(process_t *dying);
	void (*clear_child_tid)(process_t *dying);
	void (*purge_wait_queues)(process_t *dying);
	void (*leave_terminal)(process_t *dying);
	void (*disarm_clock_wait)(process_t *dying);
};

void process_exit_bind_services(const struct process_exit_services *ops);
const struct process_exit_services *process_exit_services(void);
void process_exit_bind_product(void);

/*
 * Current @p, on its way to a new program, lets go of what it had in the
 * memory it leaves: its robust futexes and, where others share that memory,
 * its TID word (Linux exec_mm_release()).
 */
void exec_mm_release(process_t *p);
