/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct process process_t;
struct sembuf;
struct timespec;

int64_t sys_semget(int key, int nsems, int semflg);
int64_t sys_semop(int semid, struct sembuf *sops, size_t nsops);
int64_t sys_semtimedop(int semid, struct sembuf *sops, size_t nsops,
		       const struct timespec *timeout);
int64_t sys_semctl(int semid, int semnum, int cmd, unsigned long arg);

/* clone(2): the child shares the SEM_UNDO record with CLONE_SYSVSEM. */
int copy_semundo(process_t *child, process_t *parent, unsigned long flags);

/* Exit: the last task of a SEM_UNDO record applies its adjustments. */
void exit_sem(process_t *task);
