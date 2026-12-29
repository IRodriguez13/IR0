/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: sysv_shm.c
 * Description: System V shared memory: shmget, shmat, shmdt and shmctl.
 */

#include <ir0/sysv_shm.h>
#include "util.h"
#include <ir0/clock.h>
#include <ir0/copy_user.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mm_struct.h>
#include <ir0/mman.h>
#include <ir0/mutex.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/shmem.h>
#include <ir0/vma.h>
#include <linux/shm.h>
#include <string.h>

/* shm_perm.mode: the permissions, and what Linux <linux/shm.h> adds. */
#define SHM_DEST	01000 /* goes with its last attach */
#define SHM_LOCKED	02000

#define SHMLBA		PAGE_SIZE_4KB

/* SHMMAX and SHMALL of <linux/shm.h>, which want a <limits.h>. */
#define SHM_LIMIT	(UINT64_MAX - (1UL << 24))

/* What shmat(2) with SHM_EXEC asks of ipc_permission(). */
#define SHM_WANT_EXEC	0111

/* "/SYSV" and eight digits, as /proc/pid/maps shows an attach. */
#define SHM_NAME_FMT	"/SYSV%08x (deleted)"
#define SHM_NAME_MAX	32

struct shm_segment
{
	struct ipc_object ipc; /* first: an ipc_object is a segment */
	struct shmid64_ds ds; /* all but shm_perm, which is ipc.perm */
	struct file *memory; /* shmem object, all its pages */
	struct ipc_namespace *ns; /* kept while it is attached */
};

/*
 * The segments of every namespace, and everything in them. Taken inside an
 * mmap_lock: no copy to or from user memory while it is held.
 */
static DEFINE_MUTEX(shm_lock);

static struct shm_segment *shm_find(int shmid, int by_slot)
{
	return (struct shm_segment *)ipc_find(current_ipc_ids(IPC_SHM_IDS),
					      shmid, by_slot);
}

static void shm_destroy(struct shm_segment *seg)
{
	ipc_remove(&seg->ipc);
	fput(seg->memory);
	kfree(seg);
}

/*
 * One attach more. The first keeps the namespace of the segment (Linux
 * shm_file_data.ns), which may be left by every task attached to it.
 */
static void shm_attach_get(struct shm_segment *seg)
{
	if (seg->ds.shm_nattch++ == 0)
		get_ipc_ns(seg->ns);
}

/*
 * One attach less; after the last one a removed segment goes. Returns the
 * namespace the caller puts once shm_lock is released, or NULL.
 */
static struct ipc_namespace *shm_attach_put(struct shm_segment *seg)
{
	struct ipc_namespace *ns = seg->ns;

	if (--seg->ds.shm_nattch)
		return NULL;
	if (seg->ipc.perm.mode & SHM_DEST)
		shm_destroy(seg);
	return ns;
}

static void shm_vma_open(struct mmap_region *vma)
{
	struct shm_segment *seg = vma->vm_private_data;

	shmem_vm_ops.open(vma);
	mutex_lock(&shm_lock);
	shm_attach_get(seg);
	seg->ds.shm_atime = clock_get_current_time();
	seg->ds.shm_lpid = process_pid(process_get_current());
	mutex_unlock(&shm_lock);
}

static void shm_vma_close(struct mmap_region *vma)
{
	struct shm_segment *seg = vma->vm_private_data;
	struct ipc_namespace *ns;

	shmem_vm_ops.close(vma);
	mutex_lock(&shm_lock);
	seg->ds.shm_dtime = clock_get_current_time();
	seg->ds.shm_lpid = process_pid(process_get_current());
	ns = shm_attach_put(seg);
	mutex_unlock(&shm_lock);
	put_ipc_ns(ns);
}

static int shm_vma_fault(struct mmap_region *vma, uint64_t pgoff,
			 unsigned int flags, uintptr_t *phys)
{
	return shmem_vm_ops.fault(vma, pgoff, flags, phys);
}

static int shm_vma_punch(struct mmap_region *vma, uint64_t pgoff, size_t npages)
{
	return shmem_vm_ops.punch(vma, pgoff, npages);
}

static bool shm_vma_can_unmap(struct mmap_region *vma, uint64_t pgoff,
			      uintptr_t phys)
{
	return shmem_vm_ops.can_unmap(vma, pgoff, phys);
}

static unsigned int shm_vma_reclaim(struct mmap_region *vma, uint64_t pgoff,
				    unsigned int npages)
{
	return shmem_vm_ops.reclaim(vma, pgoff, npages);
}

static const struct vm_operations shm_vm_ops = {
	.open = shm_vma_open,
	.close = shm_vma_close,
	.fault = shm_vma_fault,
	.punch = shm_vma_punch,
	.can_unmap = shm_vma_can_unmap,
	.reclaim = shm_vma_reclaim,
	.to_swap = true,
};

/*
 * The file of one shmat(2) carries its access mode. The region keeps the
 * object of the segment instead, and counts as an attach.
 */
static int shm_attach_mmap(struct file *f, struct mmap_region *vma)
{
	struct shm_segment *seg = f->private_data;
	int ret;

	fput(vma->file);
	vma->file = get_file(seg->memory);
	ret = seg->memory->op->mmap(seg->memory, vma);
	if (ret != 0)
		return ret;
	/* It counted the region; shm_vma_open() does it again. */
	shmem_vm_ops.close(vma);
	vma->vm_ops = &shm_vm_ops;
	vma->vm_private_data = seg;
	shm_vma_open(vma);
	return 0;
}

static const struct file_operations shm_attach_fops = {
	.type = FILE_SHMEM,
	.name = "SYSV",
	.mmap = shm_attach_mmap,
};

static int64_t shm_create(int key, size_t size, int shmflg)
{
	struct shm_segment *seg;
	char name[SHM_NAME_MAX];
	int id;

	if (size < SHMMIN || size > SHM_LIMIT || (shmflg & SHM_HUGETLB))
		return -EINVAL;
	if (!(shmflg & SHM_NORESERVE) &&
	    !mm_enough_memory((size + PAGE_SIZE_4KB - 1) / PAGE_SIZE_4KB))
		return -ENOMEM;
	seg = kcalloc(1, sizeof(*seg));
	if (!seg)
		return -ENOMEM;
	snprintf(name, sizeof(name), SHM_NAME_FMT, (unsigned int)key);
	seg->memory = shmem_file_setup(name, size, 0);
	if (IS_ERR(seg->memory))
	{
		id = (int)PTR_ERR(seg->memory);
		kfree(seg);
		return id;
	}
	id = ipc_add(current_ipc_ids(IPC_SHM_IDS), &seg->ipc, key, shmflg);
	if (id < 0)
	{
		fput(seg->memory);
		kfree(seg);
		return id;
	}
	seg->ns = current_ipc_ns();
	seg->ds.shm_segsz = size;
	seg->ds.shm_cpid = process_pid(process_get_current());
	seg->ds.shm_ctime = clock_get_current_time();
	return id;
}

static int64_t shm_get(int key, size_t size, int shmflg)
{
	struct shm_segment *seg;
	int ret;

	if (key == IPC_PRIVATE)
		return shm_create(key, size, shmflg);
	seg = (struct shm_segment *)ipc_find_key(current_ipc_ids(IPC_SHM_IDS),
						      key);
	if (!seg)
		return (shmflg & IPC_CREAT) ? shm_create(key, size, shmflg) :
					      -ENOENT;
	if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL))
		return -EEXIST;
	if (size > seg->ds.shm_segsz)
		return -EINVAL;
	ret = ipc_permission(&seg->ipc, (unsigned int)shmflg);
	return ret ? ret : seg->ipc.id;
}

int64_t sys_shmget(int key, size_t size, int shmflg)
{
	int64_t ret;

	mutex_lock(&shm_lock);
	ret = shm_get(key, size, shmflg);
	mutex_unlock(&shm_lock);
	return ret;
}

/* Where @shmaddr and @shmflg say to attach, with the mmap(2) flags. */
static int shm_attach_place(uintptr_t *addr, int shmflg, int *flags)
{
	*flags = MAP_SHARED;
	if (*addr == 0)
		return (shmflg & SHM_REMAP) ? -EINVAL : 0;
	if (*addr & (SHMLBA - 1))
	{
		if (!(shmflg & SHM_RND))
			return -EINVAL;
		*addr &= ~(uintptr_t)(SHMLBA - 1);
		if (*addr == 0 && (shmflg & SHM_REMAP))
			return -EINVAL;
	}
	*flags |= (shmflg & SHM_REMAP) ? MAP_FIXED : MAP_FIXED_NOREPLACE;
	return 0;
}

/*
 * Attach segment @shmid. mmap_lock held; it also keeps the segment from
 * shm_lock on, because only its last region can take it away after that.
 */
static int64_t shm_attach(int shmid, uintptr_t addr, int shmflg)
{
	int write = !(shmflg & SHM_RDONLY);
	int prot = PROT_READ | (write ? PROT_WRITE : 0) |
		   ((shmflg & SHM_EXEC) ? PROT_EXEC : 0);
	int want = IPC_WANT_READ | (write ? IPC_WANT_WRITE : 0) |
		   ((shmflg & SHM_EXEC) ? SHM_WANT_EXEC : 0);
	struct shm_segment *seg;
	struct ipc_namespace *ns;
	struct file *f = NULL;
	size_t len = 0;
	int64_t ret;
	int flags;

	ret = shm_attach_place(&addr, shmflg, &flags);
	if (ret != 0)
		return ret;
	mutex_lock(&shm_lock);
	seg = shmid < 0 ? NULL : shm_find(shmid, 0);
	ret = seg ? ipc_permission(&seg->ipc, want) : -EINVAL;
	if (ret == 0)
	{
		len = (seg->ds.shm_segsz + PAGE_SIZE_4KB - 1) &
		      ~(size_t)(PAGE_SIZE_4KB - 1);
		f = file_alloc(&shm_attach_fops, seg, write ? O_RDWR : O_RDONLY,
			       NULL);
		ret = IS_ERR(f) ? PTR_ERR(f) : 0;
		/* Counted until the region is, so that IPC_RMID waits. */
		if (ret == 0)
			shm_attach_get(seg);
	}
	mutex_unlock(&shm_lock);
	if (ret != 0)
		return ret;
	ret = mm_mmap_region(process_get_current(), f, addr, len, prot, flags, 0);
	fput(f);
	mutex_lock(&shm_lock);
	ns = shm_attach_put(seg);
	mutex_unlock(&shm_lock);
	put_ipc_ns(ns);
	return ret == -EEXIST ? -EINVAL : ret;
}

int64_t sys_shmat(int shmid, const void *shmaddr, int shmflg)
{
	mm_struct_t *mm = process_get_current()->mm;
	int64_t ret;

	mmap_write_lock(mm);
	ret = shm_attach(shmid, (uintptr_t)shmaddr, shmflg);
	mmap_write_unlock(mm);
	return ret;
}

/*
 * A region of the attach that starts at @addr, of segment @seg unless NULL:
 * mprotect(2) and munmap(2) may have left several, or not the first page.
 */
static struct mmap_region *shm_attached(uintptr_t addr,
					const struct shm_segment *seg)
{
	struct mmap_region *vma = process_mmap_list(process_get_current());

	for (; vma; vma = vma->next)
	{
		if (vma->vm_ops == &shm_vm_ops &&
		    (uintptr_t)vma->addr - vma->pgoff * PAGE_SIZE_4KB == addr &&
		    (!seg || vma->vm_private_data == seg))
			return vma;
	}
	return NULL;
}

int64_t sys_shmdt(const void *shmaddr)
{
	mm_struct_t *mm = process_get_current()->mm;
	uintptr_t addr = (uintptr_t)shmaddr;
	const struct shm_segment *seg;
	struct mmap_region *vma;
	int64_t ret = -EINVAL;

	if (addr & (PAGE_SIZE_4KB - 1))
		return -EINVAL;
	mmap_write_lock(mm);
	vma = shm_attached(addr, NULL);
	seg = vma ? vma->vm_private_data : NULL;
	while (vma)
	{
		ret = mm_unmap_range(process_get_current(),
				     (uintptr_t)vma->addr, vma_end(vma));
		vma = ret == 0 ? shm_attached(addr, seg) : NULL;
	}
	mmap_write_unlock(mm);
	return ret;
}

/* IPC_INFO and SHM_INFO: the highest slot in use, for a SHM_STAT loop. */
static int shm_info(int cmd, void *buf)
{
	const struct shminfo64 limits = {
		.shmmax = SHM_LIMIT,
		.shmmin = SHMMIN,
		.shmmni = SHMMNI,
		.shmseg = SHMSEG,
		.shmall = SHM_LIMIT,
	};
	struct shm_info info;
	const struct ipc_ids *ids;
	struct ipc_object *obj;
	int last;

	memset(&info, 0, sizeof(info));
	mutex_lock(&shm_lock);
	ids = current_ipc_ids(IPC_SHM_IDS);
	for (obj = ids->objects; obj; obj = obj->next)
	{
		const struct shm_segment *seg = (const struct shm_segment *)obj;

		info.used_ids++;
		info.shm_tot += (seg->ds.shm_segsz + PAGE_SIZE_4KB - 1) /
				PAGE_SIZE_4KB;
		info.shm_rss += shmem_resident_pages(seg->memory);
	}
	last = ipc_last_slot(ids);
	mutex_unlock(&shm_lock);
	if (cmd == IPC_INFO ? copy_shminfo_to_user(buf, &limits) :
			      copy_shm_usage_to_user(buf, &info))
		return -EFAULT;
	return last;
}

static int shm_stat(int shmid, int cmd, void *buf)
{
	struct shm_segment *seg;
	struct shmid64_ds ds;
	int ret = -EINVAL;

	mutex_lock(&shm_lock);
	seg = shm_find(shmid, cmd != IPC_STAT);
	if (seg)
		ret = cmd == SHM_STAT_ANY ? 0 : ipc_permission(&seg->ipc, IPC_WANT_READ);
	if (ret == 0)
	{
		ds = seg->ds;
		ds.shm_perm = ipc_perm_user(&seg->ipc);
		ret = cmd == IPC_STAT ? 0 : seg->ipc.id;
	}
	mutex_unlock(&shm_lock);
	if (ret >= 0 && copy_shmid_to_user(buf, &ds) != 0)
		return -EFAULT;
	return ret;
}

/* IPC_SET with the owner and mode of @perm, SHM_LOCK or SHM_UNLOCK. */
static int shm_update(struct shm_segment *seg, int cmd,
		      const struct ipc64_perm *perm)
{
	struct ipc64_perm *own = &seg->ipc.perm;
	int ret = 0;

	if (cmd == IPC_SET)
	{
		ret = ipc_set_perm(&seg->ipc, perm);
		if (ret == 0)
			seg->ds.shm_ctime = clock_get_current_time();
	}
	else if (cmd == SHM_LOCK)
	{
		own->mode |= SHM_LOCKED;
		shmem_set_locked(seg->memory, true);
	}
	else
	{
		own->mode &= ~SHM_LOCKED;
		shmem_set_locked(seg->memory, false);
	}
	return ret;
}

static int shm_change(int shmid, int cmd, const void *buf)
{
	struct shm_segment *seg;
	struct shmid64_ds ds;
	int ret = -EINVAL;

	if (cmd == IPC_SET && copy_shmid_from_user(&ds, buf) != 0)
		return -EFAULT;
	mutex_lock(&shm_lock);
	seg = shm_find(shmid, 0);
	if (seg)
		ret = ipc_owner(&seg->ipc);
	if (ret == 0 && cmd != IPC_RMID)
	{
		ret = shm_update(seg, cmd, &ds.shm_perm);
	}
	else if (ret == 0 && seg->ds.shm_nattch)
	{
		/* No shmget(2) finds it any more; the last detach frees it. */
		seg->ipc.perm.mode |= SHM_DEST;
		seg->ipc.perm.key = IPC_PRIVATE;
	}
	else if (ret == 0)
	{
		shm_destroy(seg);
	}
	mutex_unlock(&shm_lock);
	return ret;
}

int64_t sys_shmctl(int shmid, int cmd, void *buf)
{
	if (shmid < 0 || cmd < 0)
		return -EINVAL;
	switch (cmd)
	{
	case IPC_INFO:
	case SHM_INFO:
		return shm_info(cmd, buf);
	case IPC_STAT:
	case SHM_STAT:
	case SHM_STAT_ANY:
		return shm_stat(shmid, cmd, buf);
	case IPC_SET:
	case IPC_RMID:
	case SHM_LOCK:
	case SHM_UNLOCK:
		return shm_change(shmid, cmd, buf);
	default:
		return -EINVAL;
	}
}

/* Nothing is attached: every attach kept the namespace. */
void shm_exit_ns(struct ipc_namespace *ns)
{
	mutex_lock(&shm_lock);
	while (ns->ids[IPC_SHM_IDS].objects)
		shm_destroy((struct shm_segment *)ns->ids[IPC_SHM_IDS].objects);
	mutex_unlock(&shm_lock);
}
