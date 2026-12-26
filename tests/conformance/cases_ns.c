/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_ns.c
 * Description: Linux namespaces: unshare(2), clone(2) and clone3(2) with
 *              CLONE_NEWUTS, CLONE_NEWNS and CLONE_NEWPID, and setns(2)
 *              through /proc/<pid>/ns.
 */

#include "conf.h"
#include <sys/utsname.h>

#define WAIT_MS 5000L
#define CHILD_UID 1000
#define CHILD_OK 7
/* include/uapi/linux/sched.h */
#define CONF_CLONE_NEWNS 0x00020000UL
#define CONF_CLONE_NEWUTS 0x04000000UL
#define CONF_CLONE_NEWIPC 0x08000000UL
#define CONF_CLONE_NEWUSER 0x10000000UL
#define CONF_CLONE_NEWPID 0x20000000UL
#define CONF_CLONE_FS 0x00000200UL
#define CONF_CLONE_THREAD 0x00010000UL
#define CLONE_ARGS_SIZE_VER0 64

struct ns_clone_args
{
	unsigned long long flags;
	unsigned long long pidfd;
	unsigned long long child_tid;
	unsigned long long parent_tid;
	unsigned long long exit_signal;
	unsigned long long stack;
	unsigned long long stack_size;
	unsigned long long tls;
};

/* A fork with the CLONE_NEW* @flags: clone(2) with no stack. */
static long ns_clone(unsigned long flags)
{
	return S5(SYS_clone, flags | SIGCHLD, 0, 0, 0, 0);
}

static long ns_clone3(unsigned long flags)
{
	struct ns_clone_args args;

	rt_fill(&args, 0, sizeof(args));
	args.flags = flags;
	args.exit_signal = SIGCHLD;
	return S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER0);
}

/* The child @pid ended with exit code @code. */
static int ns_reaped(long pid, int code)
{
	int status = 0;

	return conf_child_status(pid, &status, WAIT_MS) == pid &&
	       status == (code << 8);
}

static int uts_is(const char *name)
{
	struct utsname u;

	return S1(SYS_uname, &u) == 0 && rt_streq(u.nodename, name);
}

/* In a new UTS namespace: it starts with @old, and @new stays in it. */
static int uts_child(const char *old, const char *new)
{
	if (!uts_is(old))
		return 10;
	if (S2(SYS_sethostname, new, rt_strlen(new)) != 0)
		return 11;
	return uts_is(new) ? CHILD_OK : 12;
}

/* CLONE_NEWUTS: sethostname(2) in the new namespace stays there. */
int ns_uts(void)
{
	struct utsname u;
	char host[sizeof(u.nodename)];
	long pid;

	EXPECT(S1(SYS_uname, &u), 0);
	rt_copy(host, u.nodename, sizeof(host));
	EXPECT_ERR(S1(SYS_unshare, CONF_CLONE_NEWUSER), EINVAL);
	EXPECT_ERR(S1(SYS_unshare, 1), EINVAL);
	EXPECT_ERR(ns_clone(CONF_CLONE_NEWUSER), EINVAL);

	/* Without CAP_SYS_ADMIN no namespace is made. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
			rt_exit(20);
		if (S1(SYS_unshare, CONF_CLONE_NEWUTS) != -EPERM)
			rt_exit(21);
		rt_exit(ns_clone(CONF_CLONE_NEWUTS) == -EPERM ? CHILD_OK : 22);
	}
	CHECK(ns_reaped(pid, CHILD_OK));

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S1(SYS_unshare, CONF_CLONE_NEWUTS) != 0)
			rt_exit(30);
		rt_exit(uts_child(host, "ns-unshare"));
	}
	CHECK(ns_reaped(pid, CHILD_OK));
	CHECK(uts_is(host));

	OK(pid, ns_clone(CONF_CLONE_NEWUTS));
	if (pid == 0)
		rt_exit(uts_child(host, "ns-clone"));
	CHECK(ns_reaped(pid, CHILD_OK));
	CHECK(uts_is(host));

	OK(pid, ns_clone3(CONF_CLONE_NEWUTS));
	if (pid == 0)
		rt_exit(uts_child(host, "ns-clone3"));
	CHECK(ns_reaped(pid, CHILD_OK));
	CHECK(uts_is(host));
	return CONF_PASS;
}
