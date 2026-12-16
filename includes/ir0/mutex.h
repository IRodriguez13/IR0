/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mutex.h
 * Description: Sleeping mutual exclusion (Linux linux/mutex.h).
 */

#pragma once

#include <ir0/atomic.h>
#include <ir0/wait.h>

/*
 * A mutex is held by one task, which may sleep while holding it and is the
 * only one that may release it. Task context only: data an interrupt handler
 * also touches needs an ir0_spinlock_t taken with irqsave. No spinlock may be
 * held across mutex_lock().
 */
struct mutex
{
	atomic64_t owner;		/* the holding task, 0 when free */
	wait_queue_head_t wait;
};

#define MUTEX_INIT { .owner = { 0 }, .wait = WAIT_QUEUE_HEAD_INIT }
#define DEFINE_MUTEX(name) struct mutex name = MUTEX_INIT

void mutex_init(struct mutex *lock);

/* Sleep, ignoring signals, until the mutex is ours. */
void mutex_lock(struct mutex *lock);
/* The same, or -EINTR when a signal comes first. */
int mutex_lock_interruptible(struct mutex *lock);

/* 1 when the mutex was free and is now ours, 0 otherwise; never sleeps. */
int mutex_trylock(struct mutex *lock);

void mutex_unlock(struct mutex *lock);
int mutex_is_locked(const struct mutex *lock);
/* The running task holds it. */
int mutex_is_held(const struct mutex *lock);
