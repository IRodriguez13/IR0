/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: compat.c
 * Description: System V IPC of a program of either ABI (Linux ipc/compat.c).
 */

#include "util.h"
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/sysv_msg.h>
#include <ir0/sysv_sem.h>
#include <ir0/sysv_shm.h>
#include <linux/msg.h>
#include <linux/sem.h>
#include <linux/shm.h>
#include <string.h>

/* The version of a call of ipc(2) is in its high half. */
#define IPCCALL_VERSION(call)	((call) >> 16)
#define IPCCALL_NUMBER(call)	((call) & 0xffff)

struct compat_ipc64_perm
{
	int32_t key;
	uint32_t uid;
	uint32_t gid;
	uint32_t cuid;
	uint32_t cgid;
	uint16_t mode;
	uint16_t pad1;
	uint16_t seq;
	uint16_t pad2;
	uint32_t unused[2];
};

/* A time of 64 bits in two halves, the low one first. */
struct compat_split_time
{
	uint32_t low;
	uint32_t high;
};

struct compat_semid64_ds
{
	struct compat_ipc64_perm perm;
	struct compat_split_time otime;
	struct compat_split_time ctime;
	uint32_t nsems;
	uint32_t unused[2];
};

struct compat_msqid64_ds
{
	struct compat_ipc64_perm perm;
	struct compat_split_time stime;
	struct compat_split_time rtime;
	struct compat_split_time ctime;
	uint32_t cbytes;
	uint32_t qnum;
	uint32_t qbytes;
	int32_t lspid;
	int32_t lrpid;
	uint32_t unused[2];
};

struct compat_shmid64_ds
{
	struct compat_ipc64_perm perm;
	uint32_t segsz;
	struct compat_split_time atime;
	struct compat_split_time dtime;
	struct compat_split_time ctime;
	int32_t cpid;
	int32_t lpid;
	uint32_t nattch;
	uint32_t unused[2];
};

struct compat_shminfo64
{
	uint32_t shmmax;
	uint32_t shmmin;
	uint32_t shmmni;
	uint32_t shmseg;
	uint32_t shmall;
	uint32_t unused[4];
};

struct compat_shm_info
{
	int32_t used_ids;
	uint32_t shm_tot;
	uint32_t shm_rss;
	uint32_t shm_swp;
	uint32_t swap_attempts;
	uint32_t swap_successes;
};

/* What MSGRCV gets instead of the buffer in the first version of ipc(2). */
struct compat_ipc_kludge
{
	compat_uptr_t msgp;
	int32_t msgtyp;
};

static struct compat_split_time split_time(int64_t t)
{
	return (struct compat_split_time){
		.low = (uint32_t)(uint64_t)t,
		.high = (uint32_t)((uint64_t)t >> 32),
	};
}

static struct compat_ipc64_perm perm_to_compat(const struct ipc64_perm *in)
{
	return (struct compat_ipc64_perm){
		.key = in->key,
		.uid = in->uid,
		.gid = in->gid,
		.cuid = in->cuid,
		.cgid = in->cgid,
		.mode = (uint16_t)in->mode,
		.seq = in->seq,
	};
}

/* What IPC_SET changes. */
static struct ipc64_perm perm_from_compat(const struct compat_ipc64_perm *in)
{
	return (struct ipc64_perm){
		.uid = in->uid,
		.gid = in->gid,
		.mode = in->mode,
	};
}

int copy_semid_to_user(void *buf, const struct semid64_ds *ds)
{
	struct compat_semid64_ds out;

	if (!in_compat_syscall())
		return copy_to_user(buf, ds, sizeof(*ds)) != 0 ? -EFAULT : 0;
	memset(&out, 0, sizeof(out));
	out.perm = perm_to_compat(&ds->sem_perm);
	out.otime = split_time(ds->sem_otime);
	out.ctime = split_time(ds->sem_ctime);
	out.nsems = (uint32_t)ds->sem_nsems;
	return copy_to_user(buf, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

int copy_semid_from_user(struct semid64_ds *ds, const void *buf)
{
	struct compat_semid64_ds in;

	if (!in_compat_syscall())
		return copy_from_user(ds, buf, sizeof(*ds)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&in, buf, sizeof(in)) != 0)
		return -EFAULT;
	memset(ds, 0, sizeof(*ds));
	ds->sem_perm = perm_from_compat(&in.perm);
	return 0;
}

int copy_msqid_to_user(void *buf, const struct msqid64_ds *ds)
{
	struct compat_msqid64_ds out;

	if (!in_compat_syscall())
		return copy_to_user(buf, ds, sizeof(*ds)) != 0 ? -EFAULT : 0;
	memset(&out, 0, sizeof(out));
	out.perm = perm_to_compat(&ds->msg_perm);
	out.stime = split_time(ds->msg_stime);
	out.rtime = split_time(ds->msg_rtime);
	out.ctime = split_time(ds->msg_ctime);
	out.cbytes = (uint32_t)ds->msg_cbytes;
	out.qnum = (uint32_t)ds->msg_qnum;
	out.qbytes = (uint32_t)ds->msg_qbytes;
	out.lspid = ds->msg_lspid;
	out.lrpid = ds->msg_lrpid;
	return copy_to_user(buf, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

int copy_msqid_from_user(struct msqid64_ds *ds, const void *buf)
{
	struct compat_msqid64_ds in;

	if (!in_compat_syscall())
		return copy_from_user(ds, buf, sizeof(*ds)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&in, buf, sizeof(in)) != 0)
		return -EFAULT;
	memset(ds, 0, sizeof(*ds));
	ds->msg_perm = perm_from_compat(&in.perm);
	ds->msg_qbytes = in.qbytes;
	return 0;
}

int copy_shmid_to_user(void *buf, const struct shmid64_ds *ds)
{
	struct compat_shmid64_ds out;

	if (!in_compat_syscall())
		return copy_to_user(buf, ds, sizeof(*ds)) != 0 ? -EFAULT : 0;
	memset(&out, 0, sizeof(out));
	out.perm = perm_to_compat(&ds->shm_perm);
	out.segsz = (uint32_t)ds->shm_segsz;
	out.atime = split_time(ds->shm_atime);
	out.dtime = split_time(ds->shm_dtime);
	out.ctime = split_time(ds->shm_ctime);
	out.cpid = ds->shm_cpid;
	out.lpid = ds->shm_lpid;
	out.nattch = (uint32_t)ds->shm_nattch;
	return copy_to_user(buf, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

int copy_shmid_from_user(struct shmid64_ds *ds, const void *buf)
{
	struct compat_shmid64_ds in;

	if (!in_compat_syscall())
		return copy_from_user(ds, buf, sizeof(*ds)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&in, buf, sizeof(in)) != 0)
		return -EFAULT;
	memset(ds, 0, sizeof(*ds));
	ds->shm_perm = perm_from_compat(&in.perm);
	return 0;
}

int copy_shminfo_to_user(void *buf, const struct shminfo64 *info)
{
	struct compat_shminfo64 out;

	if (!in_compat_syscall())
		return copy_to_user(buf, info, sizeof(*info)) != 0 ? -EFAULT : 0;
	memset(&out, 0, sizeof(out));
	/* Linux: the largest that a signed one holds. */
	out.shmmax = info->shmmax > INT32_MAX ? INT32_MAX : (uint32_t)info->shmmax;
	out.shmmin = (uint32_t)info->shmmin;
	out.shmmni = (uint32_t)info->shmmni;
	out.shmseg = (uint32_t)info->shmseg;
	out.shmall = (uint32_t)info->shmall;
	return copy_to_user(buf, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

int copy_shm_usage_to_user(void *buf, const struct shm_info *info)
{
	const struct compat_shm_info out = {
		.used_ids = info->used_ids,
		.shm_tot = (uint32_t)info->shm_tot,
		.shm_rss = (uint32_t)info->shm_rss,
		.shm_swp = (uint32_t)info->shm_swp,
		.swap_attempts = (uint32_t)info->swap_attempts,
		.swap_successes = (uint32_t)info->swap_successes,
	};

	if (!in_compat_syscall())
		return copy_to_user(buf, info, sizeof(*info)) != 0 ? -EFAULT : 0;
	return copy_to_user(buf, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

/*
 * The command of a *ctl call of ipc(2), that says with IPC_64 which
 * structures it means. IR0 has only those, no C library asks for the ones
 * with ids of 16 bits: -EINVAL where the command has one.
 */
static int ipc_parse_version(int cmd)
{
	if (cmd & IPC_64)
		return cmd & ~IPC_64;
	switch (cmd)
	{
	case IPC_SET:
	case IPC_STAT:
	case SEM_STAT:
	case SEM_STAT_ANY:
	case MSG_STAT:
	case SHM_STAT: /* and MSG_STAT_ANY */
	case SHM_STAT_ANY:
		return -EINVAL;
	default:
		return cmd;
	}
}

static int64_t ipc_semctl(int semid, int semnum, int cmd, const void *uarg)
{
	uint32_t arg;

	if (!uarg)
		return -EINVAL;
	if (copy_from_user(&arg, uarg, sizeof(arg)) != 0)
		return -EFAULT;
	cmd = ipc_parse_version(cmd);
	return cmd < 0 ? cmd : sys_semctl(semid, semnum, cmd, arg);
}

static int64_t ipc_msgrcv(int version, int msqid, void *ptr, int size,
			  uint32_t type, int flags)
{
	struct compat_ipc_kludge kludge;

	if (version != 0)
		return sys_msgrcv(msqid, ptr, (size_t)size, (int32_t)type,
				  flags);
	if (!ptr)
		return -EINVAL;
	if (copy_from_user(&kludge, ptr, sizeof(kludge)) != 0)
		return -EFAULT;
	return sys_msgrcv(msqid, compat_ptr(kludge.msgp), (size_t)size,
			  kludge.msgtyp, flags);
}

static int64_t ipc_shmat(int version, int shmid, const void *addr, int flags,
			 void *uaddr)
{
	uint32_t at;
	int64_t ret;

	if (version == 1)
		return -EINVAL;
	ret = sys_shmat(shmid, addr, flags);
	if (ret < 0)
		return ret;
	at = (uint32_t)ret;
	return copy_to_user(uaddr, &at, sizeof(at)) != 0 ? -EFAULT : 0;
}

/* Linux compat_ksys_ipc(). */
int64_t compat_sys_ipc(uint32_t call, int first, int second, uint32_t third,
		       uint32_t uptr, uint32_t fifth)
{
	const int version = (int)IPCCALL_VERSION(call);
	void *ptr = compat_ptr(uptr);
	int cmd;

	switch (IPCCALL_NUMBER(call))
	{
	case SEMOP:
		return sys_semtimedop(first, ptr, (uint32_t)second, NULL);
	case SEMTIMEDOP:
		return sys_semtimedop(first, ptr, (uint32_t)second,
				      compat_ptr(fifth));
	case SEMGET:
		return sys_semget(first, second, (int)third);
	case SEMCTL:
		return ipc_semctl(first, second, (int)third, ptr);
	case MSGSND:
		return sys_msgsnd(first, ptr, (size_t)second, (int)third);
	case MSGRCV:
		return ipc_msgrcv(version, first, ptr, second, fifth,
				  (int)third);
	case MSGGET:
		return sys_msgget(first, second);
	case MSGCTL:
		cmd = ipc_parse_version(second);
		return cmd < 0 ? cmd : sys_msgctl(first, cmd, ptr);
	case SHMAT:
		return ipc_shmat(version, first, ptr, second,
				 compat_ptr(third));
	case SHMDT:
		return sys_shmdt(ptr);
	case SHMGET:
		return sys_shmget(first, (uint32_t)second, (int)third);
	case SHMCTL:
		cmd = ipc_parse_version(second);
		return cmd < 0 ? cmd : sys_shmctl(first, cmd, ptr);
	default:
		return -ENOSYS;
	}
}
