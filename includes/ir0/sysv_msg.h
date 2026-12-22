/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

int64_t sys_msgget(int key, int msgflg);
int64_t sys_msgsnd(int msqid, const void *msgp, size_t msgsz, int msgflg);
int64_t sys_msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp,
		   int msgflg);
int64_t sys_msgctl(int msqid, int cmd, void *buf);
