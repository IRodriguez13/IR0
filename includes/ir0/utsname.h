/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: utsname.h
 * Description: struct utsname (Linux new_utsname ABI for uname(2)) and the
 *              runtime fillers of its version and nodename fields
 *              (kernel/sys/utsname.c).
 */

#ifndef _IR0_UTSNAME_H
#define _IR0_UTSNAME_H

#include <stdbool.h>
#include <stddef.h>

#define _UTSNAME_LENGTH 65

struct utsname {
    char sysname[_UTSNAME_LENGTH];
    char nodename[_UTSNAME_LENGTH];
    char release[_UTSNAME_LENGTH];
    char version[_UTSNAME_LENGTH];
    char machine[_UTSNAME_LENGTH];
    char domainname[_UTSNAME_LENGTH];
};

static inline void ir0_utsname_copy_field(char *destination,
					  const char *source)
{
	unsigned int index = 0;

	if (source)
		while (index + 1 < _UTSNAME_LENGTH && source[index]) {
			destination[index] = source[index];
			index++;
		}
	while (index < _UTSNAME_LENGTH)
		destination[index++] = '\0';
}

static inline void ir0_utsname_init(struct utsname *value,
				    const char *sysname,
				    const char *nodename,
				    const char *release,
				    const char *version,
				    const char *machine,
				    const char *domainname)
{
	if (!value)
		return;
	ir0_utsname_copy_field(value->sysname, sysname);
	ir0_utsname_copy_field(value->nodename, nodename);
	ir0_utsname_copy_field(value->release, release);
	ir0_utsname_copy_field(value->version, version);
	ir0_utsname_copy_field(value->machine, machine);
	ir0_utsname_copy_field(value->domainname, domainname);
}

_Static_assert(sizeof(struct utsname) == 390,
	       "Linux new_utsname ABI must contain six 65-byte fields");

/*
 * Fill version string: "<UP|SMP> <Priority|RR|CFS|name>" from online CPUs
 * and sched_policy_name() (not compile-time macros alone). NULL is RR;
 * any other name is kept unchanged.
 */
void ir0_utsname_fill_version(char *dst, size_t n);

enum uts_field
{
	UTS_NODENAME,
	UTS_DOMAINNAME,
};

/* Copy @field, NUL-terminated and cut to @n bytes. */
void uts_get(enum uts_field field, char *dst, size_t n);
/* CAP_SYS_ADMIN over the user namespace of the caller's names. */
bool uts_may_set(void);
/* Store @len bytes of @name (Linux sethostname()): -EINVAL past 64. */
int uts_set(enum uts_field field, const char *name, size_t len);
/*
 * Linux proc_do_uts_string(): a read gives "name\n"; a write stores the
 * text up to its first newline, cut to 64 bytes. Byte counts or -errno.
 */
int uts_proc_read(enum uts_field field, char *buf, size_t count);
int uts_proc_write(enum uts_field field, const char *buf, size_t count);

/*
 * Linux struct uts_namespace: the names above, one set per namespace. The
 * calls above use the caller's.
 */
struct user_namespace;
struct uts_namespace;
extern struct uts_namespace init_uts_ns;
extern const struct proc_ns_operations utsns_operations;

/*
 * Linux copy_utsname(): *@out is @old with one more reference, or with
 * CLONE_NEWUTS in @flags a copy of it. 0, -ENOMEM or -ENOSPC.
 */
int copy_utsname(unsigned long flags, struct user_namespace *user_ns,
		struct uts_namespace *old,
		 struct uts_namespace **out);
void get_uts_ns(struct uts_namespace *ns);
void put_uts_ns(struct uts_namespace *ns);

#endif /* _IR0_UTSNAME_H */
