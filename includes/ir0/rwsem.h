/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rwsem.h
 * Description: Sleeping reader-writer lock (Linux struct rw_semaphore)
 */

#pragma once

#include <ir0/atomic.h>
#include <ir0/wait.h>

/*
 * Many readers or one writer; both sleep, never in interrupt context. A
 * waiting writer keeps new readers out, so writers do not starve. Neither
 * side nests: a reader that takes it again can deadlock behind a writer.
 */
struct rw_semaphore
{
	atomic64_t count;		/* readers in, or RWSEM_WRITER */
	atomic64_t writers_waiting;
	atomic64_t owner;		/* the writer's task, 0 otherwise */
	wait_queue_head_t wait;
};

void init_rwsem(struct rw_semaphore *sem);

void down_read(struct rw_semaphore *sem);
/* 1 when taken, 0 otherwise; never sleeps. */
int down_read_trylock(struct rw_semaphore *sem);
void up_read(struct rw_semaphore *sem);

void down_write(struct rw_semaphore *sem);
/* 1 when taken, 0 otherwise; never sleeps. */
int down_write_trylock(struct rw_semaphore *sem);
void up_write(struct rw_semaphore *sem);

/* A writer holds @sem, or this task does (asserts; Linux rwsem_is_locked()). */
int rwsem_is_locked(const struct rw_semaphore *sem);
int rwsem_is_write_held(const struct rw_semaphore *sem);
