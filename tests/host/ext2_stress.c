/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ext2_stress.c
 * Description: the ext2 driver on an image file, against a host directory
 *
 *   ext2_stress run IMAGE DIR SEED OPS   the same changes in both, compared
 *   ext2_stress tree IMAGE DIR           both hold the same files
 *   ext2_stress walk IMAGE               read all there is; errors are fine
 *   ext2_stress reserved IMAGE           the last blocks: who may take them
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ext2_shim.h"

#define NAMES 60
#define DIRS 5
#define IO_MAX 40000

#define CHECK(cond)                                                          \
	do                                                                   \
	{                                                                    \
		if (!(cond))                                                 \
		{                                                            \
			fprintf(stderr, "line %d: %s\n", __LINE__, #cond);   \
			exit(1);                                             \
		}                                                            \
	} while (0)

static uint8_t data[IO_MAX];
static uint8_t back[IO_MAX];
static uint8_t want[IO_MAX];

/* Both hold @path of the same size and contents; @holes: data only. */
static void same_file(const char *path, const char *host)
{
	struct e2_stat st;
	struct stat hst;
	off_t at = 0;
	int fd = open(host, O_RDONLY);

	CHECK(fd >= 0 && fstat(fd, &hst) == 0);
	CHECK(e2_stat(path, &st) == 0);
	CHECK((off_t)st.size == hst.st_size);
	CHECK(st.nlink == hst.st_nlink);
	while (at < hst.st_size)
	{
		off_t next = lseek(fd, at, SEEK_DATA);
		size_t done;
		ssize_t n;

		/* A hole reads zeros: its start is enough. */
		if (next < 0)
			next = hst.st_size;
		if (next > at + IO_MAX)
		{
			CHECK(e2_read(path, back, IO_MAX, &done, at) == 0);
			CHECK(done == IO_MAX);
			memset(want, 0, sizeof(want));
			CHECK(memcmp(back, want, IO_MAX) == 0);
			at = next;
			continue;
		}
		n = pread(fd, want, IO_MAX, at);
		CHECK(n > 0);
		CHECK(e2_read(path, back, IO_MAX, &done, at) == 0);
		CHECK(done == (size_t)n);
		CHECK(memcmp(back, want, (size_t)n) == 0);
		at += n;
	}
	close(fd);
}

static void same_tree(const char *dir, const char *host)
{
	struct e2_dirent *list = calloc(4096, sizeof(*list));
	int n = e2_readdir(dir, list, 4096);
	int entries = 0;
	struct dirent *de;
	DIR *d = opendir(host);

	CHECK(d && n >= 0 && n < 4096);
	while ((de = readdir(d)) != NULL)
	{
		char path[600];
		char name[600];
		int i;

		if (!strcmp(de->d_name, "lost+found"))
			continue;
		entries++;
		for (i = 0; i < n && strcmp(list[i].name, de->d_name); i++)
			;
		CHECK(i < n && list[i].type == de->d_type);
		if (de->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") ? dir : "",
			 de->d_name);
		snprintf(name, sizeof(name), "%s/%s", host, de->d_name);
		if (de->d_type == DT_DIR)
			same_tree(path, name);
		else if (de->d_type == DT_REG)
			same_file(path, name);
		else if (de->d_type == DT_LNK)
		{
			char a[4096];
			char b[4096];
			ssize_t len = readlink(name, a, sizeof(a) - 1);

			CHECK(len >= 0);
			a[len] = '\0';
			CHECK(e2_readlink(path, b, sizeof(b)) == len);
			CHECK(strcmp(a, b) == 0);
		}
	}
	for (int i = 0; i < n; i++)
		entries -= strcmp(list[i].name, "lost+found") != 0;
	CHECK(entries == 0);
	closedir(d);
	free(list);
}

static void walk(const char *dir, int depth)
{
	struct e2_dirent *list = calloc(256, sizeof(*list));
	int n = e2_readdir(dir, list, 256);

	for (int i = 0; i < n; i++)
	{
		char path[4096];
		struct e2_stat st;
		size_t done;

		if (list[i].name[0] == '.' ||
		    strlen(dir) + strlen(list[i].name) + 2 > sizeof(path))
			continue;
		snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") ? dir : "",
			 list[i].name);
		if (e2_stat(path, &st) != 0)
			continue;
		(void)e2_readlink(path, (char *)back, 200);
		(void)e2_read(path, back, IO_MAX, &done, 0);
		(void)e2_read(path, back, IO_MAX, &done, (long)(st.size / 2));
		if (depth < 4)
			walk(path, depth + 1);
	}
	free(list);
}

static void random_name(char *path, char *host, size_t size, const char *dir)
{
	int id = rand() % NAMES;
	char name[260];

	/* Short and long names: entries of every length. */
	memset(name, 'a' + id % 26, sizeof(name));
	snprintf(name + (id * 7) % 240, 16, "%d", id);
	if (id % DIRS == 0)
		snprintf(path, size, "/%s", name);
	else
		snprintf(path, size, "/d%d/%s", id % DIRS, name);
	snprintf(host, size + 256, "%s%s", dir, path);
}

/* A change that fails for lack of room is not made on the host. */
static int full(int ret, int host_ok)
{
	if (ret == -ENOSPC)
		return 1;
	CHECK((ret == 0) == host_ok);
	return ret != 0;
}

static void one_op(const char *dir)
{
	char path[600], host[900], path2[600], host2[900];
	int exists;
	size_t len = (size_t)(rand() % IO_MAX);
	size_t done = 0;
	off_t at = rand() % 300000;
	int ret;
	int fd;

	if (rand() % 12 == 0)
		at = (off_t)rand() * (rand() % 8);
	random_name(path, host, sizeof(path), dir);
	random_name(path2, host2, sizeof(path2), dir);
	exists = access(host, F_OK) == 0;
	switch (rand() % 10)
	{
	case 0: case 1:
		if (!full(e2_create(path, 0644), !exists))
			CHECK((fd = open(host, O_CREAT | O_EXCL | O_WRONLY, 0644)) >= 0 &&
			      close(fd) == 0);
		break;
	case 2: case 3: case 4: case 5:
		if (!exists)
			break;
		for (size_t i = 0; i < len; i++)
			data[i] = (uint8_t)rand();
		ret = e2_write(path, data, len, &done, at);
		CHECK(ret == 0 || ret == -ENOSPC);
		CHECK(ret != 0 || done > 0 || len == 0);
		fd = open(host, O_WRONLY);
		CHECK(fd >= 0 && pwrite(fd, data, done, at) == (ssize_t)done);
		close(fd);
		break;
	case 6:
		if (!exists)
			break;
		CHECK(e2_truncate(path, (size_t)at) == 0);
		CHECK(truncate(host, at) == 0);
		break;
	case 7:
		CHECK((e2_unlink(path) == 0) == exists);
		if (exists)
			CHECK(unlink(host) == 0);
		break;
	case 8:
		if (exists && !full(e2_link(path, path2),
				    access(host2, F_OK) != 0))
			CHECK(link(host, host2) == 0);
		break;
	case 9:
		if (exists && !full(e2_rename(path, path2), 1))
			CHECK(rename(host, host2) == 0);
		break;
	}
	if (access(host, F_OK) == 0)
	{
		same_file(path, host);
		ret = e2_swap_pages(path);
		CHECK(ret >= 0 || ret == -EINVAL);
	}
}

/* Two files that grow by turns: some of their pages are in pieces. */
static void swap_file(void)
{
	static uint8_t data[7168];
	const long total = 40 * (long)sizeof(data);
	size_t done;

	CHECK(e2_create("/swap", 0600) == 0 && e2_create("/other", 0600) == 0);
	for (long at = 0; at < total; at += (long)sizeof(data))
	{
		for (size_t i = 0; i < sizeof(data); i++)
			data[i] = (uint8_t)rand();
		CHECK(e2_write("/swap", data, sizeof(data), &done, at) == 0);
		CHECK(e2_write("/other", data, 1024, &done, at / 7) == 0);
	}
	CHECK(e2_swap_pages("/swap") > 30 &&
	      e2_swap_pages("/swap") <= total / 4096);
	CHECK(e2_unlink("/swap") == 0 && e2_unlink("/other") == 0);
}

static void run(const char *dir, int count)
{
	char path[64], host[600];
	char target[200];

	swap_file();
	for (int i = 1; i < DIRS; i++)
	{
		snprintf(path, sizeof(path), "/d%d", i);
		snprintf(host, sizeof(host), "%s%s", dir, path);
		CHECK(e2_mkdir(path, 0755) == 0 && mkdir(host, 0755) == 0);
	}
	for (int i = 0; i < 4; i++)
	{
		static const int len[] = { 5, 59, 60, 199 };

		memset(target, 't', sizeof(target));
		target[len[i]] = '\0';
		snprintf(path, sizeof(path), "/link%d", i);
		snprintf(host, sizeof(host), "%s%s", dir, path);
		CHECK(e2_symlink(target, path) == 0 && symlink(target, host) == 0);
	}
	CHECK(e2_rmdir("/d1") == 0 && e2_mkdir("/d1", 0755) == 0);
	CHECK(e2_mkdir("/d2/sub", 0755) == 0);
	CHECK(e2_rmdir("/d2") == -ENOTEMPTY);
	CHECK(e2_rename("/d2/sub", "/d3/sub") == 0);
	CHECK(e2_rmdir("/d3/sub") == 0);
	for (int i = 0; i < count; i++)
		one_op(dir);
}

/*
 * IMAGE was made with every block but a few reserved. A user takes none of
 * them; the reserved user, a member of the reserved group, and CAP_SYS_RESOURCE
 * each take one, and nobody takes the last.
 */
static void reserved(void)
{
	uint32_t free_blocks = 0;
	uint32_t files = 0;
	uint32_t unused = 0;
	char path[32];
	size_t done;
	static uint8_t block[1024];

	/* Fill with the capability until 40 blocks, the reserve, are left. */
	e2_be(0, 0, 1);
	CHECK(e2_bfree(&free_blocks, &unused) == 0);
	CHECK(e2_create("/fill", 0644) == 0);
	while (free_blocks > 40)
	{
		CHECK(e2_write("/fill", block, sizeof(block), &done,
			       (long)files * (long)sizeof(block)) == 0);
		CHECK(done == sizeof(block));
		files++;
		CHECK(e2_bfree(&free_blocks, &unused) == 0);
	}
	(void)path;
	/* An empty file takes no block. A byte of data takes one. */
	e2_be(1000, 1000, 0);
	CHECK(e2_create("/user", 0644) == 0);
	CHECK(e2_write("/user", block, 1, &done, 0) == -ENOSPC);
	e2_be(0, 0, 0);
	CHECK(e2_create("/root0", 0644) == 0);
	CHECK(e2_write("/root0", block, 1, &done, 0) == -ENOSPC);
	e2_be(7, 1000, 0);
	CHECK(e2_create("/resuid", 0644) == 0);
	CHECK(e2_write("/resuid", block, 1, &done, 0) == 0);
	CHECK(done == 1);
	e2_be(1000, 8, 0);
	CHECK(e2_create("/resgid", 0644) == 0);
	CHECK(e2_write("/resgid", block, 1, &done, 0) == 0);
	e2_be(1000, 1000, 1);
	CHECK(e2_create("/cap", 0644) == 0);
	CHECK(e2_write("/cap", block, 1, &done, 0) == 0);
}

/*
 * rename(2) over a file with the disk gone after each of its writes: the name
 * is always there, with the old file or the new one, as after a power cut.
 */
static void replace(const char *image)
{
	uint8_t byte;
	size_t done;
	int cut;
	int ret = -1;

	for (cut = 0; ret != 0; cut++)
	{
		CHECK(cut < 64);
		(void)e2_unlink("/src");
		(void)e2_unlink("/dst");
		CHECK(e2_create("/src", 0644) == 0 && e2_create("/dst", 0644) == 0);
		CHECK(e2_write("/src", "s", 1, &done, 0) == 0);
		CHECK(e2_write("/dst", "d", 1, &done, 0) == 0);
		e2_cut_after(cut);
		ret = e2_rename("/src", "/dst");
		e2_cut_after(-1);
		(void)e2_umount();
		CHECK(e2_mount(image) == 0);
		byte = 0;
		CHECK(e2_read("/dst", &byte, 1, &done, 0) == 0 && done == 1);
		CHECK(byte == 's' || (byte == 'd' && ret != 0));
	}
	CHECK(cut > 2);
}

int main(int argc, char **argv)
{
	CHECK(argc >= 3);
	if (!strcmp(argv[1], "reserved"))
	{
		CHECK(e2_mount(argv[2]) == 0);
		reserved();
		CHECK(e2_umount() == 0);
		return 0;
	}
	if (!strcmp(argv[1], "replace"))
	{
		CHECK(e2_mount(argv[2]) == 0);
		replace(argv[2]);
		CHECK(e2_umount() == 0);
		return 0;
	}
	if (e2_mount(argv[2]) != 0)
	{
		CHECK(!strcmp(argv[1], "walk"));
		return 0;
	}
	if (!strcmp(argv[1], "walk"))
		walk("/", 0);
	if (!strcmp(argv[1], "run"))
	{
		srand((unsigned int)atoi(argv[4]));
		run(argv[3], atoi(argv[5]));
	}
	if (strcmp(argv[1], "walk"))
		same_tree("/", argv[3]);
	/* A damaged image can have any free count. */
	CHECK(e2_umount() == 0 || !strcmp(argv[1], "walk"));
	return 0;
}
