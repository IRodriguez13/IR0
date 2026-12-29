/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_procfs.c
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Tests de procfs
 */

#include <tests/ktest/ktest_harness.h>
#include <kernel/entry/syscalls.h>
#include <ir0/fs_struct.h>
#include <ir0/process.h>
#include <fs/fs_syscalls.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/mman.h>
#include <ir0/vfs.h>
#include <ir0/capability.h>
#include <ir0/oom.h>
#include <ir0/cred.h>
#include <ir0/procfs.h>
#include <ir0/ptrace.h>
#include <ir0/stat.h>
#include <string.h>

static int ktest_pid_to_str(int pid, char *buf, size_t buflen)
{
	char rev[16];
	int n = 0;
	int pos = 0;

	if (!buf || buflen == 0)
		return -1;

	if (pid == 0)
	{
		if (buflen < 2)
			return -1;
		buf[0] = '0';
		buf[1] = '\0';
		return 1;
	}

	while (pid > 0 && n < (int)sizeof(rev))
	{
		rev[n++] = (char)('0' + (pid % 10));
		pid /= 10;
	}

	if ((size_t)n + 1 > buflen)
		return -1;

	while (n > 0)
		buf[pos++] = rev[--n];
	buf[pos] = '\0';
	return pos;
}

void ktest_procfs_uptime(void)
{
	KTEST_BEGIN("procfs_uptime");
	int64_t fd = sys_open("/proc/uptime", 0, 0);
	KASSERT_GT(fd, 0);
	char buf[128];
	memset(buf, 0, sizeof(buf));
	int64_t n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GE(n, 0);
	KASSERT_GT(n, 0);
	KASSERT(buf[0] >= '0' && buf[0] <= '9');
	KTEST_END();
}

void ktest_procfs_pid_status(void)
{
	pid_t pid = -1;
	const char *name;
	int64_t fd;
	char buf[256];
	int64_t n;

	KTEST_BEGIN("procfs_pid_status");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	name = proc_resolve_path("/proc/status", &pid);
	KASSERT(name != NULL);
	KASSERT(strcmp(name, "status") == 0);

	fd = sys_open("/proc/status", 0, 0);
	KASSERT_GT(fd, 0);
	KASSERT(fd < 1000);

	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(strstr(buf, "\t") != NULL);

	KTEST_END();
}

static int ktest_parse_hex64(const char **pp, uint64_t *out)
{
	const char *p = *pp;
	uint64_t value = 0;
	int digits = 0;

	for (;;)
	{
		char c = *p;
		int d;

		if (c >= '0' && c <= '9')
			d = c - '0';
		else if (c >= 'a' && c <= 'f')
			d = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			d = c - 'A' + 10;
		else
			break;
		if (value > (UINT64_MAX >> 4))
			return -1;
		value = (value << 4) | (uint64_t)d;
		p++;
		digits++;
	}
	if (digits == 0)
		return -1;
	*pp = p;
	*out = value;
	return 0;
}

void ktest_procfs_pid_maps(void)
{
	int64_t fd;
	char buf[2048];
	int64_t n;
	void *mapped;
	uintptr_t map_start;
	uintptr_t map_end;
	int found = 0;

	KTEST_BEGIN("procfs_pid_maps");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	/*
	 * Map one anonymous page so maps has a range whose bounds we know,
	 * then require that exact range (and its permissions) in the output.
	 * A maps file that omits tracked mmap regions must not pass.
	 */
	mapped = sys_mmap(NULL, PAGE_SIZE_4KB, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	KASSERT(mapped != NULL && mapped != (void *)(intptr_t)-1);
	if (mapped == NULL || mapped == (void *)(intptr_t)-1)
	{
		KTEST_END();
		return;
	}
	map_start = (uintptr_t)mapped;
	map_end = map_start + PAGE_SIZE_4KB;

	fd = sys_open("/proc/self/maps", 0, 0);
	KASSERT_GT(fd, 0);
	KASSERT(fd < 1000);
	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(strstr(buf, "-") != NULL);

	{
		const char *line = buf;

		while (line && *line)
		{
			const char *p = line;
			uint64_t start;
			uint64_t end;

			if (ktest_parse_hex64(&p, &start) == 0 && *p == '-')
			{
				p++;
				if (ktest_parse_hex64(&p, &end) == 0 &&
				    start == (uint64_t)map_start &&
				    end == (uint64_t)map_end)
				{
					KASSERT(strncmp(p, " rw-p ", 6) == 0);
					found = 1;
					break;
				}
			}
			line = strchr(line, '\n');
			if (line)
				line++;
		}
	}
	KASSERT(found);
	KASSERT_EQ(sys_munmap(mapped, PAGE_SIZE_4KB), 0);

	/* /proc/self/statm: 7 space-separated page counts; first is a digit. */
	fd = sys_open("/proc/self/statm", 0, 0);
	KASSERT_GT(fd, 0);
	KASSERT(fd < 1000);
	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(buf[0] >= '0' && buf[0] <= '9');
	KASSERT(strstr(buf, " ") != NULL);

	KTEST_END();
}

/*
 * /proc/self/fd/N is a symlink to the open file's path; the walk follows
 * it to that file (Linux proc_fd_link()).
 */
void ktest_procfs_pid_fd(void)
{
	const char *path = "/proc/self/fd/0";
	char followed[256];
	char linkbuf[256];
	int64_t link_len;
	stat_t a;
	stat_t b;

	KTEST_BEGIN("procfs_pid_fd");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	memset(linkbuf, 0, sizeof(linkbuf));
	link_len = sys_readlink(path, linkbuf, sizeof(linkbuf) - 1);
	KASSERT_GT(link_len, 0);
	KASSERT_EQ(linkbuf[0], '/');
	strcpy(followed, path);
	KASSERT_EQ(vfs_follow_symlinks(followed, sizeof(followed)), 0);
	KASSERT(strcmp(followed, linkbuf) == 0);
	KASSERT_EQ(vfs_stat(followed, &a), 0);
	KASSERT_EQ(vfs_stat(linkbuf, &b), 0);
	KASSERT_EQ(a.st_ino, b.st_ino);

	KTEST_END();
}

void ktest_procfs_pid_environ(void)
{
	static char *const test_envp[] = {
		"KTEST_ENV=alpha",
		"KTEST_SECOND=beta",
		NULL,
	};
	char *saved_blob;
	size_t saved_len;
	uint64_t saved_envp_user;
	size_t expect_len;
	int64_t fd;
	char buf[512];
	int64_t n;
	int rc;

	KTEST_BEGIN("procfs_pid_environ");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	/*
	 * The holder process runs in kernel mode, so proc_pid_environ_read()
	 * cannot follow exec_envp_user and must serve the saved blob.  Install
	 * a known blob instead of accepting whatever the boot path left
	 * behind: an empty read used to pass whenever saved_environ_len == 0.
	 *
	 * Detach the boot blob first so process_saved_environ_set() does not
	 * free it; restore it after the test.
	 */
	saved_blob = process_get_current()->saved_environ;
	saved_len = process_get_current()->saved_environ_len;
	saved_envp_user = process_get_current()->exec_envp_user;
	process_get_current()->saved_environ = NULL;
	process_get_current()->saved_environ_len = 0;
	process_get_current()->exec_envp_user = 0;

	rc = process_saved_environ_set(process_get_current(), test_envp);
	if (rc != 0)
	{
		KASSERT_EQ(rc, 0);
		goto restore;
	}

	expect_len = strlen(test_envp[0]) + 1 + strlen(test_envp[1]) + 1;
	KASSERT_EQ(process_get_current()->saved_environ_len, expect_len);

	fd = sys_open("/proc/self/environ", 0, 0);
	KASSERT_GT(fd, 0);
	KASSERT(fd < 1000);
	if (fd > 0)
	{
		memset(buf, 0, sizeof(buf));
		n = sys_read((int)fd, buf, sizeof(buf) - 1);
		KASSERT_EQ(n, (int64_t)expect_len);
		KASSERT_EQ(memcmp(buf, process_get_current()->saved_environ,
				  expect_len), 0);

		/* A second read is at EOF, not a replay of the same blob. */
		n = sys_read((int)fd, buf, sizeof(buf) - 1);
		KASSERT_EQ(n, 0);
		sys_close((int)fd);
	}

restore:
	process_saved_environ_clear(process_get_current());
	process_get_current()->saved_environ = saved_blob;
	process_get_current()->saved_environ_len = saved_len;
	process_get_current()->exec_envp_user = saved_envp_user;

	KTEST_END();
}

/* A tmpfs for the FIFO inodes of these tests (the root may not take them). */
static int ktest_fifo_dir(void)
{
	int64_t rc = sys_mkdir("/ktfifo", 0755);

	if (rc != 0 && rc != -EEXIST)
		return (int)rc;
	rc = sys_mount("none", "/ktfifo", "tmpfs", 0, NULL);
	return rc == -EBUSY ? 0 : (int)rc;
}

static int ktest_permission(const char *path, int access,
			    const struct ir0_task_cred *cred)
{
	struct path file;
	int ret = kern_path(path, &file);

	if (ret == 0)
		ret = vfs_permission(&file, access, cred);
	path_put(&file);
	return ret;
}

void ktest_path_permission(void)
{
	static process_t other;
	const char *fifo_path = "/ktfifo/access";
	struct ir0_task_cred cred;
	uint32_t saved_euid;
	uint64_t saved_caps;
	uint32_t saved_egid;
	uid_t target_uid;
	gid_t target_gid;
	stat_t st;
	int64_t fd;

	KTEST_BEGIN("path_permission");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	saved_euid = process_get_current()->euid;
	saved_caps = process_get_current()->cap_effective;
	saved_egid = process_get_current()->egid;

	KASSERT_EQ(proc_pid_get_owner(process_get_current()->task.pid,
				      &target_uid, &target_gid), 0);
	KASSERT_EQ(target_uid, (uid_t)saved_euid);
	KASSERT_EQ(proc_access_path("/proc/self/environ"), 0);
	KASSERT_EQ(proc_access_path("/proc/self/maps"), 0);
	KASSERT_EQ(proc_access_path("/proc/self/fd/0"), 0);
	KASSERT_EQ(proc_access_path("/proc/self/exe"), 0);

	/* Another process: its ids and its capabilities, or CAP_SYS_PTRACE. */
	other = *process_get_current();
	other.tgid++;
	other.cap_permitted = 0;
	other.uid = other.euid = other.suid = target_uid;
	other.gid = other.egid = other.sgid = target_gid;
	process_get_current()->cap_effective = 0;
	KASSERT(ptrace_may_access(&other, PTRACE_MODE_FSCREDS));
	other.dumpable = 0;
	KASSERT(!ptrace_may_access(&other, PTRACE_MODE_FSCREDS));
	other.dumpable = 1;
	other.cap_permitted = 1ULL << CAP_SYS_CHROOT;
	KASSERT(!ptrace_may_access(&other, PTRACE_MODE_FSCREDS));
	other.cap_permitted = 0;
	other.suid = target_uid + 1U;
	KASSERT(!ptrace_may_access(&other, PTRACE_MODE_FSCREDS));
	process_get_current()->cap_effective = 1ULL << CAP_SYS_PTRACE;
	KASSERT(ptrace_may_access(&other, PTRACE_MODE_FSCREDS));
	process_get_current()->cap_effective = saved_caps;
	cred = *ir0_current_cred();
	cred.euid = target_uid;
	cred.egid = target_gid;
	KASSERT_EQ(ktest_permission("/proc/self/environ", ACCESS_READ, &cred), 0);
	cred.euid = (uid_t)(target_uid + 1U);
	cred.cap_effective = 0;
	KASSERT_EQ(ktest_permission("/proc/self/environ", ACCESS_READ, &cred), -EACCES);

	memset(&st, 0, sizeof(st));
	KASSERT_EQ(proc_stat("/proc/self/environ", &st), 0);
	KASSERT_EQ(st.st_uid, target_uid);
	KASSERT_EQ((unsigned)(st.st_mode & 0777), 0400U);

	KASSERT_EQ(ktest_fifo_dir(), 0);
	(void)vfs_unlink(NULL, fifo_path);
	KASSERT_EQ(vfs_mknod(NULL, fifo_path, S_IFIFO | 0600, 0), 0);
	KASSERT_EQ(sys_chown(fifo_path, ROOT_UID, ROOT_GID), 0);
	memset(&st, 0, sizeof(st));
	KASSERT_EQ(vfs_stat(fifo_path, &st), 0);
	KASSERT_EQ(st.st_uid, (uid_t)ROOT_UID);
	KASSERT_EQ((unsigned)(st.st_mode & 0777), 0600U);
	process_get_current()->euid = 1000;
	process_get_current()->cap_effective = 0;
	process_get_current()->egid = 1000;
	KASSERT_EQ(sys_open("/dev/kmsg", O_WRONLY, 0), -EACCES);
	KASSERT_EQ(sys_open(fifo_path, O_RDONLY | O_NONBLOCK, 0), -EACCES);

	fd = sys_open("/proc/self/environ", O_RDONLY, 0);
	KASSERT_GT(fd, 0);
	if (fd > 0)
		sys_close((int)fd);

	process_get_current()->euid = saved_euid;
	process_get_current()->cap_effective = saved_caps;
	process_get_current()->egid = saved_egid;
	KASSERT_EQ(vfs_unlink(NULL, fifo_path), 0);
	KTEST_END();
}

/*
 * open(2) of a FIFO inode honours supplementary
 * groups like any other file: Linux acl_permission_check() selects the
 * group bits when in_group_p() matches the file group.
 */
void ktest_path_permission_supplementary_group(void)
{
	const char *fifo_path = "/ktfifo/group";
	uint32_t saved_euid;
	uint64_t saved_caps;
	uint32_t saved_egid;
	uint8_t saved_ngroups;
	gid_t saved_group;
	int64_t fd;

	KTEST_BEGIN("path_permission_supplementary_group");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	saved_euid = process_get_current()->euid;
	saved_caps = process_get_current()->cap_effective;
	saved_egid = process_get_current()->egid;
	saved_ngroups = process_get_current()->ngroups;
	saved_group = process_get_current()->groups[0];

	KASSERT_EQ(ktest_fifo_dir(), 0);
	(void)vfs_unlink(NULL, fifo_path);
	KASSERT_EQ(vfs_mknod(NULL, fifo_path, S_IFIFO | 0660, 0), 0);
	KASSERT_EQ(sys_chown(fifo_path, ROOT_UID, 2000), 0);
	process_get_current()->euid = USER_UID;
	process_get_current()->cap_effective = 0;
	process_get_current()->egid = USER_GID;
	process_get_current()->groups[0] = 2000;
	process_get_current()->ngroups = 1;

	fd = sys_open(fifo_path, O_RDONLY | O_NONBLOCK, 0);
	KASSERT(fd >= 0);
	if (fd >= 0)
		sys_close((int)fd);

	process_get_current()->euid = saved_euid;
	process_get_current()->cap_effective = saved_caps;
	process_get_current()->egid = saved_egid;
	process_get_current()->groups[0] = saved_group;
	process_get_current()->ngroups = saved_ngroups;
	KASSERT_EQ(vfs_unlink(NULL, fifo_path), 0);
	KTEST_END();
}

void ktest_procfs_self_symlink(void)
{
	pid_t pid = -1;
	const char *name;
	char linkbuf[64];
	char expect[32];
	stat_t st;
	int plen;
	int expect_len;

	KTEST_BEGIN("procfs_self_symlink");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	name = proc_resolve_path("/proc/self", &pid);
	KASSERT(name != NULL);
	KASSERT(strcmp(name, "self_link") == 0);
	KASSERT_EQ(pid, process_get_current()->task.pid);

	expect_len = ktest_pid_to_str((int)process_get_current()->task.pid,
				      expect, sizeof(expect));
	KASSERT_GT(expect_len, 0);

	memset(linkbuf, 0, sizeof(linkbuf));
	plen = proc_readlink("/proc/self", linkbuf, sizeof(linkbuf));
	KASSERT_EQ(plen, expect_len);
	KASSERT(strcmp(linkbuf, expect) == 0);

	{
		int64_t link_len;

		memset(linkbuf, 0, sizeof(linkbuf));
		link_len = sys_readlink("/proc/self", linkbuf, sizeof(linkbuf));
		KASSERT_EQ(link_len, expect_len);
		KASSERT(strcmp(linkbuf, expect) == 0);
	}

	memset(&st, 0, sizeof(st));
	KASSERT_EQ(proc_stat("/proc/self", &st), 0);
	KASSERT(S_ISLNK(st.st_mode));

	KTEST_END();
}

void ktest_procfs_pid_exe(void)
{
	pid_t pid = -1;
	const char *name;
	char linkbuf[512];
	stat_t st;
	int plen;

	KTEST_BEGIN("procfs_pid_exe");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	name = proc_resolve_path("/proc/self/exe", &pid);
	KASSERT(name != NULL);
	KASSERT(strcmp(name, "exe_link") == 0);
	KASSERT_EQ(pid, process_get_current()->task.pid);

	memset(&st, 0, sizeof(st));
	KASSERT_EQ(proc_stat("/proc/self/exe", &st), 0);
	KASSERT(S_ISLNK(st.st_mode));

	memset(linkbuf, 0, sizeof(linkbuf));
	plen = proc_readlink("/proc/self/exe", linkbuf, sizeof(linkbuf));
	if (process_get_current()->exe_path)
	{
		KASSERT_GT(plen, 0);
		KASSERT(strcmp(linkbuf, process_get_current()->exe_path) == 0);
	}
	else
		KASSERT(plen < 0);

	{
		int64_t link_len;

		memset(linkbuf, 0, sizeof(linkbuf));
		link_len = sys_readlink("/proc/self/exe", linkbuf, sizeof(linkbuf));
		if (process_get_current()->exe_path)
		{
			KASSERT_GT(link_len, 0);
			KASSERT(strcmp(linkbuf, process_get_current()->exe_path) == 0);
		}
		else
			KASSERT(link_len < 0);
	}

	KTEST_END();
}

static int ktest_parse_ull_field(const char *line, const char *prefix,
				 unsigned long long *out)
{
	size_t plen;
	unsigned long long v = 0;
	size_t i;

	if (!line || !prefix || !out)
		return -1;
	plen = strlen(prefix);
	if (strncmp(line, prefix, plen) != 0)
		return -1;
	for (i = plen; line[i] >= '0' && line[i] <= '9'; i++)
		v = v * 10ULL + (unsigned long long)(line[i] - '0');
	if (i == plen)
		return -1;
	*out = v;
	return 0;
}

void ktest_procfs_oom_score(void)
{
	const char *adj_path = "/proc/self/oom_score_adj";
	const char *score_path = "/proc/self/oom_score";
	char buf[64];
	char restore[16];
	int64_t fd;
	int64_t n;
	int original;
	uint64_t saved_caps;

	KTEST_BEGIN("procfs_oom_score");
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	fd = sys_open(adj_path, 0, 0);
	KASSERT_GT(fd, 0);
	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	original = atoi(buf);
	KASSERT(original >= IR0_OOM_SCORE_ADJ_MIN);
	KASSERT(original <= IR0_OOM_SCORE_ADJ_MAX);

	fd = sys_open(adj_path, O_RDWR, 0);
	KASSERT_GT(fd, 0);
	KASSERT_EQ(sys_write((int)fd, "500\n", 4), 4);
	sys_close((int)fd);

	fd = sys_open(adj_path, 0, 0);
	KASSERT_GT(fd, 0);
	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT_EQ(atoi(buf), 500);

	/* A long write must not be accepted after truncating to a valid prefix. */
	fd = sys_open(adj_path, O_RDWR, 0);
	KASSERT_GT(fd, 0);
	KASSERT_EQ(sys_write((int)fd, "500            garbage", 22), -EINVAL);
	sys_close((int)fd);

	fd = sys_open(adj_path, 0, 0);
	KASSERT_GT(fd, 0);
	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT_EQ(atoi(buf), 500);

	/*
	 * The privileged write of 500 set oom_score_adj_min: without
	 * CAP_SYS_RESOURCE the owner may raise its score, but not go below
	 * that floor (Linux __set_oom_adj()).
	 */
	saved_caps = process_get_current()->cap_effective;
	process_get_current()->cap_effective &= ~(1ULL << CAP_SYS_RESOURCE);
	fd = sys_open(adj_path, O_RDWR, 0);
	KASSERT_GT(fd, 0);
	KASSERT_EQ(sys_write((int)fd, "600\n", 4), 4);
	KASSERT_EQ(sys_write((int)fd, "0\n", 2), -EACCES);
	sys_close((int)fd);
	process_get_current()->cap_effective = saved_caps;

	/* /proc/self/oom_score is a normalised 0..1000 integer. */
	fd = sys_open(score_path, 0, 0);
	KASSERT_GT(fd, 0);
	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(buf[0] >= '0' && buf[0] <= '9');
	KASSERT(atoi(buf) >= 0);
	KASSERT(atoi(buf) <= 1000);

	/* Leave the knob as we found it for the rest of the suite. */
	snprintf(restore, sizeof(restore), "%d\n", original);
	fd = sys_open(adj_path, O_RDWR, 0);
	KASSERT_GT(fd, 0);
	KASSERT_EQ(sys_write((int)fd, restore, strlen(restore)),
		  (int64_t)strlen(restore));
	sys_close((int)fd);

	KTEST_END();
}

void ktest_procfs_stat(void)
{
	/* The intr line has a count for every IRQ number, as on Linux. */
	static char buf[4096];
	char *line;
	int64_t fd;
	int64_t n;
	unsigned long long intr = 0;
	unsigned long long ctxt = 0;

	KTEST_BEGIN("procfs_stat");
	fd = sys_open("/proc/stat", 0, 0);
	KASSERT_GT(fd, 0);
	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(strstr(buf, "cpu ") != NULL);
	line = strstr(buf, "intr ");
	KASSERT(line != NULL);
	KASSERT(ktest_parse_ull_field(line, "intr ", &intr) == 0);
	line = strstr(buf, "ctxt ");
	KASSERT(line != NULL);
	KASSERT(ktest_parse_ull_field(line, "ctxt ", &ctxt) == 0);
	KASSERT(strstr(buf, "btime ") != NULL);
	KASSERT_GT(intr, 0ULL);
	KTEST_END();
}
