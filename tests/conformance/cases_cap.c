/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_cap.c
 * Description: What each capability allows (capabilities(7)), for a task
 *              that left root keeping only it and for a task with euid 0
 *              that has no other.
 */

#include "conf.h"
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

/* include/uapi/linux/capability.h */
#define CAP_CHOWN 0
#define CAP_DAC_OVERRIDE 1
#define CAP_DAC_READ_SEARCH 2
#define CAP_FOWNER 3
#define CAP_FSETID 4
#define CAP_SYS_CHROOT 18
#define CAP_SYS_ADMIN 21
#define CAP_SYS_BOOT 22
#define CAP_SYS_RESOURCE 24
#define CAP_SETGID 6
#define CAP_MKNOD 27
#define CAP_VERSION_3 0x20080522
/* include/uapi/linux/reboot.h */
#define REBOOT_MAGIC1 0xfee1deadL
#define REBOOT_MAGIC2 672274793L
#define REBOOT_CAD_OFF 0L
#define WAIT_MS 5000L
#define CAP_UID 1000
/* Owner and group of the files: neither root nor the caller. */
#define FILE_ID 2000
#define CAP_BIT(cap) (1UL << (cap))
#define CONF_AT_EACCESS 0x200
#define CONF_O_NOATIME 01000000
#define CONF_F_SETPIPE_SZ 1031
/* Past the default /proc/sys/fs/pipe-max-size. */
#define BIG_PIPE (2L << 20)
#define FILES_MAX 64
#define CHILD_BAD 100

struct cap_header
{
	unsigned int version;
	int pid;
};

struct cap_data
{
	unsigned int effective;
	unsigned int permitted;
	unsigned int inheritable;
};

enum cap_op
{
	OP_MKNOD,
	OP_CHOWN,
	OP_CHMOD,
	OP_UTIMES,
	OP_NOATIME,
	OP_STICKY,
	OP_WRITE,
	OP_READ,
	OP_SEARCH,
	OP_LIST,
	OP_KEEP_SGID,
	OP_MOUNT,
	OP_REBOOT,
	OP_RLIMIT,
	OP_PIPE_SIZE,
	OP_CHROOT, /* last: it moves the root */
	OP_COUNT
};

/* Who may do each operation, and the error of the others. */
static const struct
{
	unsigned long caps;
	int err;
} cap_ops[OP_COUNT] = {
	[OP_MKNOD] = { CAP_BIT(CAP_MKNOD), EPERM },
	[OP_CHOWN] = { CAP_BIT(CAP_CHOWN), EPERM },
	[OP_CHMOD] = { CAP_BIT(CAP_FOWNER), EPERM },
	[OP_UTIMES] = { CAP_BIT(CAP_FOWNER), EPERM },
	[OP_NOATIME] = { CAP_BIT(CAP_FOWNER), EPERM },
	[OP_STICKY] = { CAP_BIT(CAP_FOWNER), EPERM },
	[OP_WRITE] = { CAP_BIT(CAP_DAC_OVERRIDE), EACCES },
	[OP_READ] = { CAP_BIT(CAP_DAC_OVERRIDE) |
		      CAP_BIT(CAP_DAC_READ_SEARCH), EACCES },
	[OP_SEARCH] = { CAP_BIT(CAP_DAC_OVERRIDE) |
			CAP_BIT(CAP_DAC_READ_SEARCH), EACCES },
	[OP_LIST] = { CAP_BIT(CAP_DAC_OVERRIDE) |
		      CAP_BIT(CAP_DAC_READ_SEARCH), EACCES },
	[OP_KEEP_SGID] = { CAP_BIT(CAP_FSETID), EPERM },
	[OP_MOUNT] = { CAP_BIT(CAP_SYS_ADMIN), EPERM },
	[OP_REBOOT] = { CAP_BIT(CAP_SYS_BOOT), EPERM },
	[OP_RLIMIT] = { CAP_BIT(CAP_SYS_RESOURCE), EPERM },
	[OP_PIPE_SIZE] = { CAP_BIT(CAP_SYS_RESOURCE), EPERM },
	[OP_CHROOT] = { CAP_BIT(CAP_SYS_CHROOT), EPERM },
};

static long cap_open(const char *path, long flags)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, flags, 0);

	if (fd >= 0)
		(void)S1(SYS_close, fd);
	return fd < 0 ? fd : 0;
}

/* Make @path a file (or with S_IFDIR a directory) of FILE_ID. */
static long cap_file(const char *path, unsigned int mode, long owner)
{
	long r;

	if (S_ISDIR(mode))
		r = S3(SYS_mkdirat, AT_FDCWD, path, 0755);
	else
		r = conf_creat(path, "x");
	if (r < 0)
		return r;
	if (!S_ISDIR(mode))
		(void)S1(SYS_close, r);
	r = S5(SYS_fchownat, AT_FDCWD, path, owner, FILE_ID, 0);
	return r ? r : S3(SYS_fchmodat, AT_FDCWD, path, mode & 07777);
}

/* chmod of the caller's own file in a foreign group: S_ISGID kept? */
static long cap_keep_sgid(void)
{
	struct stat st;
	long r = S3(SYS_fchmodat, AT_FDCWD, "mine", 02755);

	if (r == 0)
		r = S4(SYS_newfstatat, AT_FDCWD, "mine", &st, 0);
	return r ? r : (st.st_mode & S_ISGID) ? 0 : -EPERM;
}

static long cap_raise_limit(void)
{
	struct rlimit rl = { FILES_MAX, FILES_MAX + 1 };

	return S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &rl, 0);
}

static long cap_big_pipe(void)
{
	int fd[2];
	long r = S2(SYS_pipe2, fd, 0);

	if (r == 0)
		r = S3(SYS_fcntl, fd[0], CONF_F_SETPIPE_SZ, BIG_PIPE);
	return r < 0 ? r : 0;
}

static long cap_mount(void)
{
	long r = S5(SYS_mount, "none", "mnt", "tmpfs", 0, 0);

	return r ? r : S2(SYS_umount2, "mnt", 0);
}

static long cap_do(enum cap_op op)
{
	static const struct timespec past[2] = { { 1000, 0 }, { 1000, 0 } };

	switch (op)
	{
	case OP_MKNOD:
		return S4(SYS_mknodat, AT_FDCWD, "all/null", S_IFCHR | 0666,
			  makedev(1, 3));
	case OP_CHOWN:
		return S5(SYS_fchownat, AT_FDCWD, "chown", CAP_UID, -1L, 0);
	case OP_CHMOD:
		return S3(SYS_fchmodat, AT_FDCWD, "chmod", 0600);
	case OP_UTIMES:
		return S4(SYS_utimensat, AT_FDCWD, "times", past, 0);
	case OP_NOATIME:
		return cap_open("times", O_RDONLY | CONF_O_NOATIME);
	case OP_STICKY:
		return S3(SYS_unlinkat, AT_FDCWD, "sticky/f", 0);
	case OP_WRITE:
		return cap_open("secret", O_WRONLY);
	case OP_READ:
		return cap_open("secret", O_RDONLY);
	case OP_SEARCH:
		return cap_open("closed/f", O_RDONLY);
	case OP_LIST:
		return cap_open("closed", O_RDONLY | O_DIRECTORY);
	case OP_KEEP_SGID:
		return cap_keep_sgid();
	case OP_MOUNT:
		return cap_mount();
	case OP_REBOOT:
		return S4(SYS_reboot, REBOOT_MAGIC1,
			  REBOOT_MAGIC2, REBOOT_CAD_OFF, 0);
	case OP_RLIMIT:
		return cap_raise_limit();
	case OP_PIPE_SIZE:
		return cap_big_pipe();
	default:
		return S1(SYS_chroot, ".");
	}
}

/* Become @uid, in no group of FILE_ID, with @caps and no other capability. */
static int cap_become(long uid, unsigned long caps)
{
	struct cap_header hdr = { .version = CAP_VERSION_3 };
	/* Every capability used here is in the low word. */
	struct cap_data data[2] = {
		{ .effective = (unsigned int)caps,
		  .permitted = (unsigned int)caps },
	};

	return S2(SYS_setgroups, 0, 0) == 0 &&
	       S3(SYS_setresgid, CAP_UID, CAP_UID, CAP_UID) == 0 &&
	       S5(SYS_prctl, PR_SET_KEEPCAPS, 1, 0, 0, 0) == 0 &&
	       S3(SYS_setresuid, uid, uid, uid) == 0 &&
	       S2(SYS_capset, &hdr, data) == 0;
}

/* Every operation as @uid with @caps: how many went wrong. */
static int cap_try_all(long uid, unsigned long caps)
{
	struct rlimit rl = { FILES_MAX, FILES_MAX };
	int wrong = 0;
	int op;

	if (S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &rl, 0) != 0 ||
	    !cap_become(uid, caps))
		return CHILD_BAD;
	for (op = 0; op < OP_COUNT; op++)
	{
		long want = (cap_ops[op].caps & caps) ? 0 : -cap_ops[op].err;
		long r = cap_do(op);

		if (r != want)
		{
			rt_diag("uid=", uid);
			rt_diag("caps=", (long)caps);
			rt_diag("op=", op);
			rt_diag("ret=", r);
			wrong++;
		}
	}
	return wrong;
}

static long cap_make_files(long uid)
{
	long r = 0;

	r = r ? r : cap_file("all", S_IFDIR | 0777, FILE_ID);
	r = r ? r : cap_file("sticky", S_IFDIR | 01777, FILE_ID);
	r = r ? r : cap_file("sticky/f", 0666, FILE_ID);
	r = r ? r : cap_file("closed", S_IFDIR | 0700, FILE_ID);
	r = r ? r : cap_file("closed/f", 0644, FILE_ID);
	r = r ? r : cap_file("mnt", S_IFDIR | 0755, FILE_ID);
	r = r ? r : cap_file("chown", 0644, FILE_ID);
	r = r ? r : cap_file("chmod", 0644, FILE_ID);
	r = r ? r : cap_file("times", 0644, FILE_ID);
	r = r ? r : cap_file("secret", 0600, FILE_ID);
	return r ? r : cap_file("mine", 0644, uid);
}

/* Each capability alone, and none, as @uid. */
static int cap_each_alone(long uid)
{
	static const int alone[] = {
		-1, CAP_CHOWN, CAP_DAC_OVERRIDE, CAP_DAC_READ_SEARCH,
		CAP_FOWNER, CAP_FSETID, CAP_SYS_CHROOT, CAP_MKNOD,
		CAP_SYS_ADMIN, CAP_SYS_BOOT, CAP_SYS_RESOURCE,
	};
	int wrong = 0;
	unsigned int i;

	/* reboot(2) and mount(2) are for the guest. */
	if (!conf_guest)
		return CONF_TCONF;
	for (i = 0; i < sizeof(alone) / sizeof(alone[0]); i++)
	{
		unsigned long caps = alone[i] < 0 ? 0 : CAP_BIT(alone[i]);
		int status = 0;
		long pid;

		EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
		EXPECT(S1(SYS_chdir, "d"), 0);
		EXPECT(cap_make_files(uid), 0);
		OK(pid, rt_fork());
		if (pid == 0)
			rt_exit(cap_try_all(uid, caps));
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		CHECK(RT_EXITED(status) && RT_EXITCODE(status) != CHILD_BAD);
		wrong += RT_EXITCODE(status);
		EXPECT(S1(SYS_chdir, ".."), 0);
		rt_rmtree(AT_FDCWD, "d", 0);
	}
	EXPECT(wrong, 0);
	return CONF_PASS;
}

int cap_kept_after_setresuid(void)
{
	return cap_each_alone(CAP_UID);
}

int cap_root_without_capability(void)
{
	return cap_each_alone(0);
}

/* chown(2) drops the set-id bits, which is a chmod of someone's file. */
static int cap_chown_child(void)
{
	struct stat st;

	if (!cap_become(CAP_UID, CAP_BIT(CAP_CHOWN)))
		return CHILD_BAD;
	if (S5(SYS_fchownat, AT_FDCWD, "suid", CAP_UID, -1L, 0) != -EPERM)
		return 1;
	if (S4(SYS_newfstatat, AT_FDCWD, "suid", &st, 0) != 0 ||
	    st.st_uid != FILE_ID || (st.st_mode & 07777) != 04755)
		return 2;
	return 0;
}

static int cap_chown_fowner_child(void)
{
	struct stat st;

	if (!cap_become(CAP_UID, CAP_BIT(CAP_CHOWN) | CAP_BIT(CAP_FOWNER)))
		return CHILD_BAD;
	if (S5(SYS_fchownat, AT_FDCWD, "suid", CAP_UID, -1L, 0) != 0)
		return 1;
	if (S4(SYS_newfstatat, AT_FDCWD, "suid", &st, 0) != 0 ||
	    st.st_uid != CAP_UID || (st.st_mode & 07777) != 0755)
		return 2;
	return 0;
}

int cap_chown_set_id_file(void)
{
	int status = 0;
	long pid;

	EXPECT(cap_file("suid", 04755, FILE_ID), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_chown_child());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_chown_fowner_child());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

static long cap_access(int flags)
{
	return S4(SYS_faccessat2, AT_FDCWD, "secret", R_OK, flags);
}

/* A real uid that is not root has no capability for access(2). */
static int cap_access_user(void)
{
	if (!cap_become(CAP_UID, CAP_BIT(CAP_DAC_OVERRIDE)))
		return CHILD_BAD;
	if (cap_access(0) != -EACCES)
		return 1;
	return cap_access(CONF_AT_EACCESS) == 0 ? 0 : 2;
}

/* Real root gets back the permitted ones seteuid(2) made ineffective. */
static int cap_access_seteuid(void)
{
	if (S3(SYS_setresuid, -1L, CAP_UID, -1L) != 0)
		return CHILD_BAD;
	if (cap_open("secret", O_RDONLY) != -EACCES)
		return 1;
	if (cap_access(CONF_AT_EACCESS) != -EACCES)
		return 2;
	return cap_access(0) == 0 ? 0 : 3;
}

int cap_access_real_uid(void)
{
	int status = 0;
	long pid;

	EXPECT(cap_file("secret", 0600, FILE_ID), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_access_user());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_access_seteuid());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * Linux setresgid(2) and setgroups(2) ask for CAP_SETGID, not euid 0.
 * util-linux setpriv drops the uid first, reactivates capabilities, then
 * calls setresgid and setgroups. Debian gdm generate-config does that.
 */
static int cap_setgid_child(int keep)
{
	struct cap_header hdr = { .version = CAP_VERSION_3 };
	unsigned long bit = keep ? CAP_BIT(CAP_SETGID) : 0;
	struct cap_data data[2] = {
		{ .effective = (unsigned int)bit,
		  .permitted = (unsigned int)bit },
	};
	gid_t group = 115;
	unsigned int rgid = 0;
	unsigned int egid = 0;
	unsigned int sgid = 0;

	if (S5(SYS_prctl, PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0 ||
	    S3(SYS_setresuid, 110, 110, 110) != 0 ||
	    S2(SYS_capset, &hdr, data) != 0)
		return CHILD_BAD;
	if (!keep)
	{
		if (S3(SYS_setresgid, 115, 115, 115) != -EPERM)
			return 1;
		if (S2(SYS_setgroups, 1, &group) != -EPERM)
			return 2;
		return 0;
	}
	if (S3(SYS_setresgid, 115, 115, 115) != 0)
		return 3;
	if (S3(SYS_getresgid, &rgid, &egid, &sgid) != 0 || rgid != 115 ||
	    egid != 115 || sgid != 115)
		return 4;
	if (S2(SYS_setgroups, 1, &group) != 0)
		return 5;
	return 0;
}

int cap_setgid_after_setresuid(void)
{
	int status = 0;
	long pid;

	if (!conf_guest)
		return CONF_TCONF;
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_setgid_child(1));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_setgid_child(0));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

#define CAP_KILL 5
#define CAP_SETUID 7
#define CAP_SYS_PTRACE 19
#define CAP_SYS_NICE 23
#define OWNER_UID 1000
#define OTHER_UID 2000
#define NR_PIDFD_OPEN_ 434
#define NR_PIDFD_GETFD_ 438

/* "/proc/<pid>/<leaf>" in @path. */
static void owner_proc(char *path, long pid, const char *leaf)
{
	char num[16];
	int i = 0;
	int j;
	int k = 6;

	rt_copy(path, "/proc/", 6);
	if (pid == 0)
		num[i++] = '0';
	while (pid > 0 && i < 15)
	{
		num[i++] = (char)('0' + pid % 10);
		pid /= 10;
	}
	for (j = 0; j < i; j++)
		path[k++] = num[i - 1 - j];
	path[k++] = '/';
	for (j = 0; leaf[j]; j++)
		path[k++] = leaf[j];
	path[k] = '\0';
}

static int owner_become(long uid, unsigned long caps)
{
	struct cap_header hdr = { .version = CAP_VERSION_3 };
	struct cap_data data[2] = {
		{ .effective = (unsigned int)caps,
		  .permitted = (unsigned int)caps },
	};

	return S2(SYS_setgroups, 0, 0) == 0 &&
	       S3(SYS_setresgid, uid, uid, uid) == 0 &&
	       S5(SYS_prctl, PR_SET_KEEPCAPS, 1, 0, 0, 0) == 0 &&
	       S3(SYS_setresuid, uid, uid, uid) == 0 &&
	       S2(SYS_capset, &hdr, data) == 0;
}

/* euid 0 keeps uid 0 and only @caps; anyone else becomes @uid with @caps. */
static int owner_enter(long uid, unsigned long caps)
{
	struct cap_header hdr = { .version = CAP_VERSION_3 };
	struct cap_data data[2] = {
		{ .effective = (unsigned int)caps,
		  .permitted = (unsigned int)caps },
	};

	if (uid == 0)
		return S2(SYS_capset, &hdr, data) == 0;
	return owner_become(uid, caps);
}

static int owner_child(int ready, int hold)
{
	char c = 'r';

	if (S3(SYS_setresuid, OTHER_UID, OTHER_UID, OTHER_UID) != 0)
		return 2;
	if (S3(SYS_write, ready, &c, 1) != 1)
		return 3;
	/* Stay until the parent closes the pipe: it may not be allowed to kill. */
	if (S3(SYS_read, hold, &c, 1) < 0)
		return 4;
	return 0;
}

/*
 * @uid is 1000 with only @caps, or 0 with only @caps. How many checks
 * disagreed with Linux.
 */
static int owner_checks(long uid, unsigned long caps)
{
	int wrong = 0;
	int up[2];
	int hold[2];
	long pid;
	long r;
	long fd;
	long pfd;
	unsigned long node = 1;
	char path[64];
	char buf[16];
	int has;

	/* The other user is made while this task is still root. */
	if (S2(SYS_pipe2, up, 0) != 0 || S2(SYS_pipe2, hold, 0) != 0)
		return CHILD_BAD;
	pid = rt_fork();
	if (pid == 0)
	{
		S1(SYS_close, up[0]);
		S1(SYS_close, hold[1]);
		rt_exit(owner_child(up[1], hold[0]));
	}
	S1(SYS_close, up[1]);
	S1(SYS_close, hold[0]);
	if (pid < 0 || S3(SYS_read, up[0], buf, 1) != 1)
	{
		S1(SYS_close, hold[1]);
		return CHILD_BAD;
	}
	S1(SYS_close, up[0]);

	if (!owner_enter(uid, caps))
	{
		S1(SYS_close, hold[1]);
		(void)S4(SYS_wait4, pid, 0, 0, 0);
		return CHILD_BAD;
	}

	/* swapon(2) and swapoff(2) ask for CAP_SYS_ADMIN before the name. */
	has = !!(caps & CAP_BIT(CAP_SYS_ADMIN));
	r = S2(SYS_swapon, "/no-such-swap", 0);
	if (has ? r == -EPERM : r != -EPERM)
		wrong++;
	r = S1(SYS_swapoff, "/no-such-swap");
	if (has ? r == -EPERM : r != -EPERM)
		wrong++;

	/* kill(2) of another user asks for CAP_KILL. Signal 0 only asks. */
	has = !!(caps & CAP_BIT(CAP_KILL));
	r = S2(SYS_kill, pid, 0);
	if (has ? r != 0 : r != -EPERM)
		wrong++;

	/* setpriority(2) of another user asks for CAP_SYS_NICE. */
	has = !!(caps & CAP_BIT(CAP_SYS_NICE));
	r = S3(SYS_setpriority, 0, pid, 10);
	if (has ? r != 0 : r != -EPERM)
		wrong++;

	/* Another task's timerslack_ns asks for CAP_SYS_NICE, to read too. */
	owner_proc(path, pid, "timerslack_ns");
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	r = fd < 0 ? fd : S3(SYS_read, fd, buf, sizeof(buf));
	if (fd >= 0)
		S1(SYS_close, fd);
	if (has ? r <= 0 : r != -EPERM)
		wrong++;

	/*
	 * maps is mode 0444, so the decision is the ptrace one:
	 * CAP_SYS_PTRACE. environ is 0400 and would also fail the mode bits.
	 */
	has = !!(caps & CAP_BIT(CAP_SYS_PTRACE));
	owner_proc(path, pid, "maps");
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	if (has ? fd < 0 : fd != -EACCES)
		wrong++;
	if (fd >= 0)
		S1(SYS_close, fd);
	pfd = S2(NR_PIDFD_OPEN_, pid, 0);
	if (pfd >= 0)
	{
		r = S3(NR_PIDFD_GETFD_, pfd, 1, 0);
		if (has ? r < 0 : r != -EPERM)
			wrong++;
		if (r >= 0)
			S1(SYS_close, r);
		S1(SYS_close, pfd);
	}
	else if (has)
		wrong++;
	r = S4(SYS_migrate_pages, pid, 65, &node, &node);
	if (has ? r != 0 : r != -EPERM)
		wrong++;

	S1(SYS_close, hold[1]);

	/* Changing ids asks for CAP_SETUID and CAP_SETGID. Last: it moves them. */
	has = !!(caps & CAP_BIT(CAP_SETGID));
	r = S2(SYS_setgroups, 0, 0);
	if (has ? r != 0 : r != -EPERM)
		wrong++;
	r = S3(SYS_setresgid, OTHER_UID, OTHER_UID, OTHER_UID);
	if (has ? r != 0 : r != -EPERM)
		wrong++;
	has = !!(caps & CAP_BIT(CAP_SETUID));
	r = S3(SYS_setresuid, OTHER_UID, OTHER_UID, OTHER_UID);
	if (has ? r != 0 : r != -EPERM)
		wrong++;

	(void)S4(SYS_wait4, pid, 0, 0, 0);
	return wrong;
}

static int owner_case(long uid)
{
	static const int alone[] = {
		-1, CAP_SETUID, CAP_SETGID, CAP_KILL, CAP_SYS_NICE,
		CAP_SYS_PTRACE, CAP_SYS_ADMIN,
	};
	int wrong = 0;
	unsigned int i;

	if (!conf_guest)
		return CONF_TCONF;
	for (i = 0; i < sizeof(alone) / sizeof(alone[0]); i++)
	{
		unsigned long caps = alone[i] < 0 ? 0 : CAP_BIT(alone[i]);
		int status = 0;
		long pid;

		OK(pid, rt_fork());
		if (pid == 0)
			rt_exit(owner_checks(uid, caps));
		EXPECT(conf_child_status(pid, &status, 15000), pid);
		CHECK(RT_EXITED(status) && RT_EXITCODE(status) != CHILD_BAD);
		if (RT_EXITCODE(status))
		{
			rt_diag("uid=", uid);
			rt_diag("caps=", (long)caps);
			rt_diag("wrong=", RT_EXITCODE(status));
		}
		wrong += RT_EXITCODE(status);
	}
	EXPECT(wrong, 0);
	return CONF_PASS;
}

/* A capability without uid 0 is enough. */
int cap_owner_after_setresuid(void)
{
	return owner_case(OWNER_UID);
}

/* euid 0 without the capability is refused. */
int cap_owner_root_without(void)
{
	return owner_case(0);
}

/*
 * Linux ptrace_may_access(): matching ids are not enough when the target
 * is not dumpable, unless the caller has CAP_SYS_PTRACE
 * (kernel/ptrace.c task_still_dumpable).
 */
int cap_ptrace_nondumpable(void)
{
	int status = 0;
	int up[2];
	int hold[2];
	long pid;
	long fd;
	char path[64];
	char c = 'r';

	if (!conf_guest)
		return CONF_TCONF;
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, hold, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S1(SYS_close, up[0]);
		S1(SYS_close, hold[1]);
		if (!owner_enter(OWNER_UID, 0) ||
		    S5(SYS_prctl, PR_SET_DUMPABLE, 0, 0, 0, 0) != 0 ||
		    S3(SYS_write, up[1], &c, 1) != 1)
			rt_exit(2);
		(void)S3(SYS_read, hold[0], &c, 1);
		rt_exit(0);
	}
	S1(SYS_close, up[1]);
	S1(SYS_close, hold[0]);
	EXPECT(S3(SYS_read, up[0], &c, 1), 1);
	S1(SYS_close, up[0]);

	OK(fd, rt_fork());
	if (fd == 0)
	{
		long maps;

		if (!owner_enter(OWNER_UID, 0))
			rt_exit(2);
		owner_proc(path, pid, "maps");
		maps = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
		rt_exit(maps == -EACCES ? 0 : 1);
	}
	EXPECT(conf_child_status(fd, &status, WAIT_MS), fd);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);

	OK(fd, rt_fork());
	if (fd == 0)
	{
		long maps;

		if (!owner_enter(OWNER_UID, CAP_BIT(CAP_SYS_PTRACE)))
			rt_exit(2);
		owner_proc(path, pid, "maps");
		maps = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
		if (maps >= 0)
			S1(SYS_close, maps);
		rt_exit(maps >= 0 ? 0 : 1);
	}
	EXPECT(conf_child_status(fd, &status, WAIT_MS), fd);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);

	S1(SYS_close, hold[1]);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	return CONF_PASS;
}
