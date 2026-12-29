/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mm_sys.c
 * Description: mmap, munmap and mprotect wrappers and sysinfo.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "mm_syscalls.h"
#include <mm/map_sys.h>
#include <ir0/buffer.h>
#include <ir0/clock.h>
#include <ir0/loadavg.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/mm_port.h>
#include <ir0/mman.h>
#include <ir0/process.h>
#include <ir0/swap.h>
#include <string.h>

/* The caller's mm, locked for the call; NULL for a task without one. */
static mm_struct_t *lock_current_mm(void)
{
	process_t *p = process_get_current();
	mm_struct_t *mm = p ? p->mm : NULL;

	if (mm)
		mmap_write_lock(mm);
	return mm;
}

static void unlock_mm(mm_struct_t *mm)
{
	if (mm)
		mmap_write_unlock(mm);
}

void *sys_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
	mm_struct_t *mm;
	void *ret;

	mm = lock_current_mm();
	ret = mm_mmap(addr, length, prot, flags, fd, offset);

	unlock_mm(mm);
	return ret;
}

int sys_munmap(void *addr, size_t length)
{
	mm_struct_t *mm = lock_current_mm();
	int ret = mm_munmap(addr, length);

	unlock_mm(mm);
	return ret;
}

int sys_mprotect(void *addr, size_t len, int prot)
{
	mm_struct_t *mm = lock_current_mm();
	int ret = mm_mprotect(addr, len, prot);

	unlock_mm(mm);
	return ret;
}

long sys_mremap(void *addr, size_t old_len, size_t new_len, int flags,
		void *new_addr)
{
	mm_struct_t *mm = lock_current_mm();
	long ret = mm_mremap((uintptr_t)addr, old_len, new_len, flags,
			     (uintptr_t)new_addr);

	unlock_mm(mm);
	return ret;
}

int sys_msync(void *addr, size_t len, int flags)
{
	mm_struct_t *mm = lock_current_mm();
	int ret = mm_msync(addr, len, flags);

	unlock_mm(mm);
	return ret;
}

int sys_madvise(void *addr, size_t len, int advice)
{
	mm_struct_t *mm = lock_current_mm();
	int ret = mm_madvise(addr, len, advice);

	unlock_mm(mm);
	return ret;
}

/*
 * sysinfo(2) — memory, load and uptime in one struct.
 *
 * Programs that report memory and uptime may read this syscall instead of
 * /proc. While it was missing they got -ENOSYS and showed whatever their
 * uninitialised struct held: gigabytes of RAM on a machine with megabytes,
 * and an uptime of weeks. Layout and units follow sysinfo(2) (post Linux
 * 2.3.48):
 * memory as multiples of mem_unit, loads as fixed point with a 16-bit
 * fraction.
 */
#define SYSINFO_LOAD_SHIFT 16

struct ir0_sysinfo
{
  int64_t uptime;
  uint64_t loads[3];
  uint64_t totalram;
  uint64_t freeram;
  uint64_t sharedram;
  uint64_t bufferram;
  uint64_t totalswap;
  uint64_t freeswap;
  uint16_t procs;
  uint16_t pad;
  uint64_t totalhigh;
  uint64_t freehigh;
  uint32_t mem_unit;
  char _f[20 - 2 * sizeof(uint64_t) - sizeof(uint32_t)];
};

/* Offsets checked against glibc's struct sysinfo on x86-64. */
_Static_assert(sizeof(struct ir0_sysinfo) == 112, "sysinfo ABI size");
_Static_assert(__builtin_offsetof(struct ir0_sysinfo, totalram) == 32,
               "sysinfo ABI totalram");
_Static_assert(__builtin_offsetof(struct ir0_sysinfo, procs) == 80,
               "sysinfo ABI procs");
_Static_assert(__builtin_offsetof(struct ir0_sysinfo, mem_unit) == 104,
               "sysinfo ABI mem_unit");

struct compat_sysinfo
{
  int32_t uptime;
  uint32_t loads[3];
  uint32_t totalram;
  uint32_t freeram;
  uint32_t sharedram;
  uint32_t bufferram;
  uint32_t totalswap;
  uint32_t freeswap;
  uint16_t procs;
  uint16_t pad;
  uint32_t totalhigh;
  uint32_t freehigh;
  uint32_t mem_unit;
  char _f[8];
};

/* A unit is a page here: what 32 bits do not count is past 16 TiB. */
static int put_compat_sysinfo(const struct ir0_sysinfo *info, void *to)
{
  struct compat_sysinfo out;

  memset(&out, 0, sizeof(out));
  out.uptime = (int32_t)info->uptime;
  out.loads[0] = (uint32_t)info->loads[0];
  out.loads[1] = (uint32_t)info->loads[1];
  out.loads[2] = (uint32_t)info->loads[2];
  out.totalram = (uint32_t)info->totalram;
  out.freeram = (uint32_t)info->freeram;
  out.sharedram = (uint32_t)info->sharedram;
  out.bufferram = (uint32_t)info->bufferram;
  out.totalswap = (uint32_t)info->totalswap;
  out.freeswap = (uint32_t)info->freeswap;
  out.procs = info->procs;
  out.totalhigh = (uint32_t)info->totalhigh;
  out.freehigh = (uint32_t)info->freehigh;
  out.mem_unit = info->mem_unit;
  return copy_to_user(to, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

int64_t sys_sysinfo(void *user_info)
{
  struct ir0_sysinfo info;
  size_t total_frames = 0;
  size_t used_frames = 0;
  size_t free_frames = 0;
  unsigned long loads[3];

  if (!user_info)
    return -EFAULT;

  memset(&info, 0, sizeof(info));

  info.uptime = (int64_t)(clock_get_uptime_milliseconds() / 1000ULL);

  /* FSHIFT fixed point into the 1/65536 one of struct sysinfo. */
  get_avenrun(loads, 0, SYSINFO_LOAD_SHIFT - FSHIFT);
  info.loads[0] = loads[0];
  info.loads[1] = loads[1];
  info.loads[2] = loads[2];
  info.procs = (uint16_t)nr_threads();

  /* Same PMM figures /proc/meminfo reports, so the two cannot disagree. */
  ir0_mm_pmm_stats(&total_frames, &used_frames, &free_frames);
  info.mem_unit = (uint32_t)IR0_MM_PAGE_SIZE;
  info.totalram = (uint64_t)total_frames;
  info.freeram = (uint64_t)free_frames;
  info.bufferram = nr_buffer_pages();

  {
    struct ir0_swap_stats st;

    ir0_swap_get_stats(&st);
    info.totalswap = st.totalswap_pages;
    info.freeswap = st.freeswap_pages;
  }

  if (in_compat_syscall())
    return put_compat_sysinfo(&info, user_info);
  if (copy_to_user(user_info, &info, sizeof(info)) != 0)
    return -EFAULT;

  return 0;
}

