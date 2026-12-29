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
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/process.h>
#include <ir0/utsname.h>
#include <ir0/version.h>
#include <linux/personality.h>
#include <string.h>

/*
 * Linux override_release(): under UNAME26 the release reads
 * "2.6.<60 + minor><rest>", where rest is what follows the numeric prefix
 * of the real release, so 2.6-era software still parses it.
 */
static void uname26_release(char *out, size_t n)
{
	const char *rest = IR0_UTS_RELEASE;
	const char *minor = strchr(rest, '.');
	int ndots = 0;

	while (*rest)
	{
		if (*rest == '.' && ++ndots >= 3)
			break;
		if (!(*rest >= '0' && *rest <= '9') && *rest != '.')
			break;
		rest++;
	}
	snprintf(out, n, "2.6.%ld%s", (minor ? strtol(minor + 1, NULL, 10) : 0) + 60,
		 rest);
}

/**
 * sys_uname - Get system information (POSIX/Linux)
 * @buf: struct utsname buffer
 *
 * Returns: 0 on success, negative error code on failure
 */
int64_t sys_uname(struct utsname *buf)
{
  struct utsname kbuf;
  char version[64];
  char nodename[_UTSNAME_LENGTH];
  char domainname[_UTSNAME_LENGTH];
  char release[sizeof(kbuf.release)];
  const char *machine;

  if (!process_get_current() || !buf)
    return -EFAULT;

  ir0_utsname_fill_version(version, sizeof(version));
  uts_get(UTS_NODENAME, nodename, sizeof(nodename));
  uts_get(UTS_DOMAINNAME, domainname, sizeof(domainname));
  /*
   * PER_LINUX32 (set by linux32(1) via personality(2)) makes uname report a
   * 32-bit machine on the same 64-bit kernel, as Linux does in
   * arch/x86/kernel/sys_x86_64.c.
   */
  if ((process_get_current()->personality & PER_MASK) == PER_LINUX32)
    machine = "i686";
  else
    machine = get_arch_uname_machine();
  if (process_get_current()->personality & UNAME26)
    uname26_release(release, sizeof(release));
  else
    snprintf(release, sizeof(release), "%s", IR0_UTS_RELEASE);
  ir0_utsname_init(&kbuf, IR0_UTS_SYSNAME, nodename, release, version,
                   machine, domainname);

  if (copy_to_user(buf, &kbuf, sizeof(kbuf)) != 0)
    return -EFAULT;
  return 0;
}

/* Linux sethostname(2) and setdomainname(2): one name of the
 * caller's UTS namespace. */
static int64_t uts_set_user(enum uts_field field, const char *uname, int len)
{
  char name[_UTSNAME_LENGTH];

  if (!uts_may_set())
    return -EPERM;
  if (len < 0 || len >= _UTSNAME_LENGTH)
    return -EINVAL;
  if (copy_from_user(name, uname, (size_t)len) != 0)
    return -EFAULT;
  return uts_set(field, name, (size_t)len);
}

int64_t sys_sethostname(const char *name, int len)
{
  return uts_set_user(UTS_NODENAME, name, len);
}

int64_t sys_setdomainname(const char *name, int len)
{
  return uts_set_user(UTS_DOMAINNAME, name, len);
}
