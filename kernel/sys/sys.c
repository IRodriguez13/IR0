/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sys.c
 * Description: System identification syscalls (Linux kernel/sys.c): uname(2).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "sys_syscalls.h"
#include <asm/setup.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/process.h>
#include <ir0/utsname.h>
#include <ir0/version.h>

/**
 * sys_uname - Get system information (POSIX/Linux)
 * @buf: struct utsname buffer
 *
 * Returns: 0 on success, negative error code on failure
 */
int64_t sys_uname(struct utsname *buf)
{
  char version[64];
  char nodename[64];
  const char *machine;
  struct utsname kbuf;

  if (!current_process || !buf)
    return -EFAULT;

  ir0_utsname_fill_version(version, sizeof(version));
  ir0_utsname_fill_nodename(nodename, sizeof(nodename));
  /*
   * PER_LINUX32 (set by linux32(1) via personality(2)) makes uname report a
   * 32-bit machine on the same 64-bit kernel, as Linux does in
   * arch/x86/kernel/sys_x86_64.c.
   */
  if (current_process && current_process->personality == 0x0008)
    machine = "i686";
  else
    machine = get_arch_uname_machine();
  ir0_utsname_init(&kbuf, IR0_UTS_SYSNAME, nodename, IR0_UTS_RELEASE, version,
                   machine);

  if (copy_to_user(buf, &kbuf, sizeof(kbuf)) != 0)
    return -EFAULT;
  return 0;
}
