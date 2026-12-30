/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_vfat.c
 * Description: FAT12, FAT16 and FAT32 ("vfat"): long names, contents, renames,
 *              attributes, and disks that somebody damaged.
 */

#include "conf.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>

#define SECTOR 512
/* Of the 16 MiB disk the runner gives. */
#define DISK_SECTORS 32768
#define ROOT_SECTORS 32
#define COPIES 2
#define DOTS_SLOT 32
#define PATTERN_LEN 4096
#define MANY 90
#define CROWD 6
#define CROWD_MS 400
#define CROWD_TURNS 8

struct shape
{
	int width;
	int per_cluster;
	int reserved;
	int table;
	int root;
};

/* What makes each width, at this size of disk. */
static const struct shape shapes[] = {
	{ 12, 16, 1, 7, ROOT_SECTORS },
	{ 16, 4, 1, 32, ROOT_SECTORS },
	{ 32, 1, 32, 256, 0 },
};
#define SHAPES 3
#define FAT16_SHAPE (&shapes[1])
#define FAT32_SHAPE (&shapes[2])

static const char *const disks[] = { "/dev/hdd", "/dev/hdc", "/dev/vdc",
				     "/dev/sdb" };

static unsigned char sector[SECTOR];
static char pattern[PATTERN_LEN];
static char back[PATTERN_LEN];

static void put(int at, unsigned int value, int bytes)
{
	int i;

	for (i = 0; i < bytes; i++)
		sector[at + i] = (unsigned char)(value >> (8 * i));
}

static int put_sector(long fd, long nr)
{
	return S4(SYS_pwrite64, fd, sector, SECTOR, nr * SECTOR) == SECTOR;
}

static int get_sector(long fd, long nr)
{
	return S4(SYS_pread64, fd, sector, SECTOR, nr * SECTOR) == SECTOR;
}

static long root_sector(const struct shape *s)
{
	return s->reserved + COPIES * s->table;
}

/* The disk of the runner that has a FAT, whichever; NULL without one. */
static const char *fat_disk(void)
{
	unsigned int i;

	(void)S3(SYS_mkdirat, AT_FDCWD, "/dev", 0755);
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	(void)S3(SYS_mkdirat, AT_FDCWD, "t", 0755);
	for (i = 0; i < sizeof(disks) / sizeof(disks[0]); i++)
	{
		long fd = S4(SYS_openat, AT_FDCWD, disks[i], O_RDWR, 0);
		int fat;

		if (fd < 0)
			continue;
		fat = get_sector(fd, 0) && sector[510] == 0x55 &&
		      sector[511] == 0xaa && (rt_memeq(sector + 54, "FAT", 3) ||
					      rt_memeq(sector + 82, "FAT", 3));
		S1(SYS_close, fd);
		if (fat)
			return disks[i];
	}
	return 0;
}

/* An empty volume, as mkfs.fat makes it. */
static int format(const char *disk, const struct shape *s)
{
	long fd = S4(SYS_openat, AT_FDCWD, disk, O_RDWR, 0);
	int wide = s->width == 32;
	int bpb = wide ? 64 : 36;
	int ok = fd >= 0;
	int i;

	rt_fill(sector, 0, SECTOR);
	for (i = 0; ok && i < COPIES * s->table + ROOT_SECTORS; i++)
		ok = put_sector(fd, s->reserved + i);
	put(0, wide ? 0xfffffff8 : s->width == 16 ? 0xfffffff8 : 0xfffff8, 4);
	if (wide)
	{
		put(0, 0x0ffffff8, 4);
		put(4, 0x0fffffff, 4);
		put(8, 0x0fffffff, 4);
	}
	for (i = 0; ok && i < COPIES; i++)
		ok = put_sector(fd, s->reserved + i * s->table);

	rt_fill(sector, 0, SECTOR);
	put(0, 0x90feeb, 3);
	rt_copy(sector + 3, "mkfs.fat", 8);
	put(11, SECTOR, 2);
	put(13, (unsigned int)s->per_cluster, 1);
	put(14, (unsigned int)s->reserved, 2);
	put(16, COPIES, 1);
	put(17, (unsigned int)s->root * SECTOR / 32, 2);
	put(19, wide ? 0 : DISK_SECTORS, 2);
	put(21, 0xf8, 1);
	put(22, wide ? 0 : (unsigned int)s->table, 2);
	put(32, wide ? DISK_SECTORS : 0, 4);
	if (wide)
	{
		put(36, (unsigned int)s->table, 4);
		put(44, 2, 4);
		put(48, 1, 2);
	}
	put(bpb, 0x80, 1);
	put(bpb + 2, 0x29, 1);
	put(bpb + 3, 0x12345678, 4);
	rt_copy(sector + bpb + 7, "NO NAME    ", 11);
	rt_copy(sector + bpb + 18, wide ? "FAT32   " :
		s->width == 16 ? "FAT16   " : "FAT12   ", 8);
	put(510, 0xaa55, 2);
	ok = ok && put_sector(fd, 0);
	if (wide)
	{
		rt_fill(sector, 0, SECTOR);
		put(0, 0x41615252, 4);
		put(484, 0x61417272, 4);
		put(488, 0xffffffff, 4);
		put(492, 2, 4);
		put(510, 0xaa55, 2);
		ok = ok && put_sector(fd, 1);
	}
	if (fd >= 0)
		S1(SYS_close, fd);
	return ok;
}

static long mount_vfat(const char *disk, const char *options)
{
	return S5(SYS_mount, disk, "t", "vfat", 0, options);
}

/* Unmounted and mounted: what is seen after it is what the disk has. */
static long again(const char *disk)
{
	long ret = S2(SYS_umount2, "t", 0);

	return ret != 0 ? ret : mount_vfat(disk, 0);
}

static int exists(const char *path)
{
	struct stat st;

	return S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) == 0;
}

/* How many times @name, written so, is in directory @path; -1 on an error. */
static int listed(const char *path, const char *name)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY, 0);
	static char buf[4096];
	int times = 0;
	long n = 0;
	long off;

	while (fd >= 0 && (n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		for (off = 0; off < n;
		     off += ((struct dirent *)(buf + off))->d_reclen)
			times += rt_streq(((struct dirent *)(buf + off))->d_name,
					  name);
	}
	S1(SYS_close, fd);
	return fd < 0 || n < 0 ? -1 : times;
}

static int holds(const char *path, const char *want)
{
	long len = (long)rt_strlen(want);
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	char buf[64];
	long n = S3(SYS_read, fd, buf, sizeof(buf));

	S1(SYS_close, fd);
	return n == len && rt_memeq(buf, want, (size_t)len);
}

static int make(const char *path, const char *data)
{
	long fd = conf_creat(path, data);

	return fd >= 0 && S1(SYS_close, fd) == 0;
}

/* The first case of a run on @disk, and the last: a FAT16 as it was. */
#define EACH_SHAPE(disk, body)                                               \
	do                                                                   \
	{                                                                    \
		int shape_;                                                  \
		int ret_;                                                    \
		for (shape_ = 0; shape_ < SHAPES; shape_++)                  \
		{                                                            \
			CHECK(format(disk, &shapes[shape_]));                \
			EXPECT(mount_vfat(disk, 0), 0);                      \
			ret_ = body(disk, &shapes[shape_]);                  \
			if (ret_ != CONF_PASS)                               \
			{                                                    \
				rt_diag("FAT", shapes[shape_].width);        \
				return ret_;                                 \
			}                                                    \
			EXPECT(S2(SYS_umount2, "t", 0), 0);                  \
		}                                                            \
		CHECK(format(disk, FAT16_SHAPE));                            \
	} while (0)

static const char *const names[] = {
	"t/A name that is longer than 8 and 3.text",
	"t/README.TXT",
	"t/lower.txt",
	"t/Mixed.Case",
	"t/two.dots.in.it",
	"t/\xc3\xb1" "and\xc3\xba \xe6\x97\xa5\xe6\x9c\xac.dat",
	"t/.hidden",
	"t/plus+comma,and=[brackets];",
	"t/thirteen.unit",
	"t/exactly twenty-six units..x",
};
#define NAMES (sizeof(names) / sizeof(names[0]))

static int names_on(const char *disk, const struct shape *s)
{
	char path[64];
	unsigned int i;
	int turn;

	(void)s;
	for (i = 0; i < NAMES; i++)
		CHECK(make(names[i], names[i]));
	for (turn = 0; turn < 2; turn++)
	{
		for (i = 0; i < NAMES; i++)
		{
			CHECK(holds(names[i], names[i]));
			EXPECT(listed("t", names[i] + 2), 1);
		}
		/* Written another way it is the same file. */
		CHECK(holds("t/a NAME that is LONGER than 8 and 3.TEXT", names[0]));
		CHECK(holds("t/readme.txt", names[1]));
		CHECK(holds("t/LOWER.TXT", names[2]));
		CHECK(holds("t/\xc3\x91" "AND\xc3\x9a \xe6\x97\xa5\xe6\x9c\xac.DAT",
			    names[5]));
		CHECK(holds("t/readme.txt.", names[1]));
		EXPECT(again(disk), 0);
	}
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "t/Readme.Txt",
		      O_CREAT | O_EXCL | O_RDWR, 0644), EEXIST);
	/* A name that was not there, asked for one way and made another. */
	CHECK(!exists("t/newname"));
	CHECK(make("t/NewName", "new"));
	CHECK(holds("t/newname", "new"));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/NEWNAME", 0), 0);
	CHECK(!exists("t/NewName"));
	CHECK(!exists("t/newname"));
	EXPECT(listed("t", "NewName"), 0);
	/* What FAT cannot write. */
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "t/a:b", O_CREAT | O_RDWR, 0644),
		   EINVAL);
	EXPECT_ERR(S3(SYS_mkdirat, AT_FDCWD, "t/what?", 0755), EINVAL);

	/* Many alike, in a directory that has to grow. */
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/Many files here", 0755), 0);
	for (i = 0; i < MANY; i++)
	{
		path[0] = '\0';
		rt_cat(path, sizeof(path), "t/Many files here/the same start ");
		rt_catn(path, sizeof(path), i);
		CHECK(make(path, path));
	}
	EXPECT(again(disk), 0);
	for (i = 0; i < MANY; i++)
	{
		path[0] = '\0';
		rt_cat(path, sizeof(path), "t/Many files here/the same start ");
		rt_catn(path, sizeof(path), i);
		CHECK(holds(path, path));
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, path, 0), 0);
	}
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/Many files here", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* Long names are kept as written, and their case does not tell files apart. */
int fs_vfat_names(void)
{
	const char *disk = fat_disk();

	if (!disk)
		return CONF_TCONF;
	EACH_SHAPE(disk, names_on);
	return CONF_PASS;
}

static void fill_pattern(int seed)
{
	int i;

	for (i = 0; i < PATTERN_LEN; i++)
		pattern[i] = (char)(i * 7 + (i >> 8) + seed);
}

static int is_pattern(long fd, long at, int seed)
{
	fill_pattern(seed);
	rt_fill(back, 0, PATTERN_LEN);
	return S4(SYS_pread64, fd, back, PATTERN_LEN, at) == PATTERN_LEN &&
	       rt_memeq(back, pattern, PATTERN_LEN);
}

static int is_zero(long fd, long at, long len)
{
	long i;

	rt_fill(back, 1, PATTERN_LEN);
	if (S4(SYS_pread64, fd, back, len, at) != len)
		return 0;
	for (i = 0; i < len; i++)
		if (back[i] != 0)
			return 0;
	return 1;
}

static long free_blocks(void)
{
	struct statfs st;

	return S2(SYS_statfs, "t", &st) == 0 ? (long)st.f_bfree : -1;
}

static int data_on(const char *disk, const struct shape *s)
{
	struct stat st;
	long before;
	long fd[2];
	long n;
	int i;
	int turn;

	(void)s;
	before = free_blocks();
	CHECK(before > 0);
	/* Two files whose clusters alternate. */
	OK(fd[0], conf_creat("t/one", 0));
	OK(fd[1], conf_creat("t/two", 0));
	for (i = 0; i < 40; i++)
	{
		fill_pattern(i);
		EXPECT(S4(SYS_pwrite64, fd[i & 1], pattern, PATTERN_LEN,
			  (i >> 1) * PATTERN_LEN), PATTERN_LEN);
		if (i % 8 == 7)
			EXPECT(S1(SYS_fsync, fd[i & 1]), 0);
	}
	for (turn = 0; turn < 2; turn++)
	{
		for (i = 0; i < 40; i++)
			CHECK(is_pattern(fd[i & 1], (i >> 1) * PATTERN_LEN, i));
		EXPECT(S1(SYS_close, fd[0]), 0);
		EXPECT(S1(SYS_close, fd[1]), 0);
		EXPECT(again(disk), 0);
		OK(fd[0], S4(SYS_openat, AT_FDCWD, "t/one", O_RDWR, 0));
		OK(fd[1], S4(SYS_openat, AT_FDCWD, "t/two", O_RDWR, 0));
	}
	/* What is cut and comes back is zeros, and so is what was skipped. */
	EXPECT(S2(SYS_ftruncate, fd[0], 100), 0);
	EXPECT(S2(SYS_ftruncate, fd[0], 9000), 0);
	CHECK(is_zero(fd[0], 100, 4000));
	EXPECT(S4(SYS_pwrite64, fd[0], "end", 3, 30000), 3);
	CHECK(is_zero(fd[0], 26000, 4000));
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S1(SYS_close, fd[1]), 0);
	EXPECT(again(disk), 0);
	OK(fd[0], S4(SYS_openat, AT_FDCWD, "t/one", O_RDWR, 0));
	EXPECT(S2(SYS_fstat, fd[0], &st), 0);
	EXPECT(st.st_size, 30003);
	CHECK(is_zero(fd[0], 100, 4000));
	CHECK(is_zero(fd[0], 26000, 4000));

	/* A full disk gives what it has, and gets it back. */
	EXPECT_ERR(S2(SYS_ftruncate, fd[0], 20L << 20), ENOSPC);
	EXPECT(S2(SYS_fstat, fd[0], &st), 0);
	EXPECT(st.st_size, 30003);
	EXPECT_ERR(S4(SYS_pwrite64, fd[0], "x", 1, 1L << 32), EFBIG);
	EXPECT(S1(SYS_close, fd[0]), 0);
	OK(fd[0], conf_creat("t/big", 0));
	while ((n = S3(SYS_write, fd[0], pattern, PATTERN_LEN)) > 0)
		;
	EXPECT(n, -ENOSPC);
	EXPECT(free_blocks(), 0);
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/big", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/one", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/two", 0), 0);
	EXPECT(free_blocks(), before);
	/* Counted again from the table. */
	EXPECT(again(disk), 0);
	EXPECT(free_blocks(), before);
	return CONF_PASS;
}

/* Contents survive an unmount; a hole is zeros; the space comes back. */
int fs_vfat_data(void)
{
	const char *disk = fat_disk();

	if (!disk)
		return CONF_TCONF;
	EACH_SHAPE(disk, data_on);
	return CONF_PASS;
}

static int rename_on(const char *disk, const struct shape *s)
{
	struct stat st;
	struct stat moved;
	long fd;
	long gone;
	long dir;

	(void)s;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/first directory", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/second directory", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/first directory/inside", 0755), 0);
	OK(fd, conf_creat("t/first directory/inside/a long file name", "one"));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD,
		  "t/first directory/inside/a long file name", AT_FDCWD,
		  "t/second directory/another long file name"), 0);
	/* It is the same file, with the number it had. */
	EXPECT(S2(SYS_fstat, fd, &moved), 0);
	EXPECT(moved.st_ino, st.st_ino);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD,
		  "t/second directory/another long file name", &moved, 0), 0);
	EXPECT(moved.st_ino, st.st_ino);
	/* And one that takes the place it left has another. */
	CHECK(make("t/first directory/inside/a long file name", "new"));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD,
		  "t/first directory/inside/a long file name", &moved, 0), 0);
	CHECK(moved.st_ino != st.st_ino);
	EXPECT(S4(SYS_pwrite64, fd, "three", 5, 0), 5);
	CHECK(holds("t/second directory/another long file name", "three"));
	CHECK(holds("t/first directory/inside/a long file name", "new"));

	/* Over an open file, which lives on until it is closed. */
	OK(gone, conf_creat("t/in the way", "old"));
	EXPECT(S4(SYS_renameat, AT_FDCWD,
		  "t/second directory/another long file name", AT_FDCWD,
		  "t/in the way"), 0);
	CHECK(holds("t/in the way", "three"));
	EXPECT(S4(SYS_pread64, gone, back, 3, 0), 3);
	CHECK(rt_memeq(back, "old", 3));
	EXPECT(S2(SYS_fstat, gone, &moved), 0);
	EXPECT(moved.st_nlink, 0);
	EXPECT(S1(SYS_close, gone), 0);
	EXPECT(S1(SYS_close, fd), 0);

	/* A directory takes along what it holds, and knows its new parent. */
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/second directory", &st, 0), 0);
	EXPECT(st.st_nlink, 2);
	OK(dir, S4(SYS_openat, AT_FDCWD, "t/first directory/inside",
		   O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "t/first directory/inside", AT_FDCWD,
		  "t/second directory/moved"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/second directory", &st, 0), 0);
	EXPECT(st.st_nlink, 3);
	EXPECT(S4(SYS_newfstatat, dir, "a long file name", &moved, 0), 0);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "t/second directory", AT_REMOVEDIR),
		   ENOTEMPTY);
	EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, "t/second directory", AT_FDCWD,
		      "t/second directory/moved/x"), EINVAL);
	EXPECT(again(disk), 0);
	CHECK(holds("t/second directory/moved/a long file name", "new"));
	CHECK(holds("t/in the way", "three"));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/second directory", &st, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/second directory/moved/..", &moved,
		  0), 0);
	EXPECT(moved.st_ino, st.st_ino);
	return CONF_PASS;
}

/* A file that moves keeps its number, its users and its contents. */
int fs_vfat_rename(void)
{
	const char *disk = fat_disk();

	if (!disk)
		return CONF_TCONF;
	EACH_SHAPE(disk, rename_on);
	return CONF_PASS;
}

/* One of several at work on the same volume: its files are as it left them. */
static int crowd_member(int who, long until)
{
	char path[48];
	char other[48];
	int turn = 0;
	long fd;

	while (rt_now_ms() < until || turn < CROWD_TURNS)
	{
		int seed = who * 16 + turn;

		path[0] = '\0';
		rt_cat(path, sizeof(path), "t/common/a file of the crowd ");
		rt_catn(path, sizeof(path), who);
		other[0] = '\0';
		rt_cat(other, sizeof(other), turn & 1 ? "t/moved to " : "t/common/moved to ");
		rt_catn(other, sizeof(other), who);
		fill_pattern(seed);
		fd = conf_creat(path, 0);
		if (fd < 0 || S3(SYS_write, fd, pattern, PATTERN_LEN) != PATTERN_LEN ||
		    S4(SYS_renameat, AT_FDCWD, path, AT_FDCWD, other) != 0)
			return 1;
		if (S4(SYS_pwrite64, fd, pattern, PATTERN_LEN, PATTERN_LEN) !=
			    PATTERN_LEN || (turn % 4 == 0 && S1(SYS_fsync, fd) != 0) ||
		    S1(SYS_close, fd) != 0)
			return 2;
		fd = S4(SYS_openat, AT_FDCWD, other, O_RDONLY, 0);
		if (fd < 0 || !is_pattern(fd, 0, seed) ||
		    !is_pattern(fd, PATTERN_LEN, seed) ||
		    listed("t/common", "never there") != 0)
			return 3;
		if (S3(SYS_unlinkat, AT_FDCWD, other, 0) != 0 ||
		    !is_pattern(fd, 0, seed) || S1(SYS_close, fd) != 0)
			return 4;
		turn++;
	}
	return 0;
}

static int crowd_on(const char *disk, const struct shape *s)
{
	long before = free_blocks();
	long pid[CROWD];
	int status;
	int bad = 0;
	int i;

	(void)s;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/common", 0755), 0);
	for (i = 0; i < CROWD; i++)
	{
		pid[i] = rt_fork();
		if (pid[i] == 0)
			rt_exit(crowd_member(i, rt_now_ms() + CROWD_MS));
	}
	for (i = 0; i < CROWD; i++)
	{
		status = -1;
		if (pid[i] < 0 || rt_wait(pid[i], &status, 0) != pid[i] || status != 0)
		{
			rt_diag("status", status);
			bad++;
		}
	}
	EXPECT(bad, 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/common", AT_REMOVEDIR), 0);
	EXPECT(free_blocks(), before);
	EXPECT(again(disk), 0);
	EXPECT(free_blocks(), before);
	return CONF_PASS;
}

/* Several write, rename and remove at once, and no cluster is lost. */
int fs_vfat_crowd(void)
{
	const char *disk = fat_disk();

	if (!disk)
		return CONF_TCONF;
	EACH_SHAPE(disk, crowd_on);
	return CONF_PASS;
}

/* FAT keeps one bit of a mode and no owner: what else is said is EPERM. */
int fs_vfat_attributes(void)
{
	const struct timespec times[2] = { { 1000000000, 0 }, { 1000000001, 0 } };
	const char *disk = fat_disk();
	struct statfs fs;
	struct stat st;

	if (!disk)
		return CONF_TCONF;
	CHECK(format(disk, FAT32_SHAPE));
	EXPECT_ERR(mount_vfat(disk, "nonsense=1"), EINVAL);
	EXPECT_ERR(mount_vfat(disk, "uid=x"), EINVAL);
	EXPECT(mount_vfat(disk, "uid=7,gid=8,fmask=0133,dmask=0022"), 0);
	EXPECT(S2(SYS_statfs, "t", &fs), 0);
	EXPECT(fs.f_type, 0x4d44);
	CHECK(make("t/file", "x"));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/dir", 0700), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/file", &st, 0), 0);
	EXPECT(st.st_mode, S_IFREG | 0644);
	EXPECT(st.st_uid, 7);
	EXPECT(st.st_gid, 8);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/dir", &st, 0), 0);
	EXPECT(st.st_mode, S_IFDIR | 0755);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "t/file", 0444), 0);
	EXPECT_ERR(S3(SYS_fchmodat, AT_FDCWD, "t/file", 0600), EPERM);
	EXPECT_ERR(S5(SYS_fchownat, AT_FDCWD, "t/file", 1, 1, 0), EPERM);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "t/file", 7, 8, 0), 0);
	EXPECT(S4(SYS_utimensat, AT_FDCWD, "t/file", times, 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	EXPECT(mount_vfat(disk, "umask=0,quiet"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "t/file", &st, 0), 0);
	EXPECT(st.st_mode, S_IFREG | 0555);
	/* Two seconds is the step of a FAT time; a day, that of the last use. */
	EXPECT(st.st_mtime, 1000000000);
	EXPECT(st.st_atime, 1000000000 / 86400 * 86400);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "t/file", 1, 1, 0), 0);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	CHECK(format(disk, FAT16_SHAPE));
	return CONF_PASS;
}

/* The slot of the short name @name in the root of FAT16, in sector[]. */
static int root_slot(long fd, const char *name)
{
	int at;

	if (!get_sector(fd, root_sector(FAT16_SHAPE)))
		return -1;
	for (at = 0; at < SECTOR; at += DOTS_SLOT)
		if (rt_memeq(sector + at, name, 11))
			return at;
	return -1;
}

/*
 * Damage on a FAT16: a file whose chain turns in circles, one that begins
 * past the end, one larger than its chain, a directory that begins at a free
 * cluster, and a long name without its short one. Each is an error or is not
 * there, and none stops the kernel.
 */
int fs_vfat_damaged(void)
{
	const struct shape *s = FAT16_SHAPE;
	const char *disk = fat_disk();
	unsigned int first;
	struct stat st;
	long fd;
	long n;
	int at;

	if (!disk)
		return CONF_TCONF;
	CHECK(format(disk, s));
	EXPECT(mount_vfat(disk, 0), 0);
	fill_pattern(1);
	OK(fd, conf_creat("t/CIRCLE", 0));
	EXPECT(S3(SYS_write, fd, pattern, PATTERN_LEN), PATTERN_LEN);
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(make("t/WILD", "wild"));
	CHECK(make("t/SHORT", "short"));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/DIR", 0755), 0);
	CHECK(make("t/a long name to be lost", "x"));
	CHECK(make("t/GOOD", "good"));
	EXPECT(S2(SYS_umount2, "t", 0), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, disk, O_RDWR, 0));
	at = root_slot(fd, "CIRCLE     ");
	CHECK(at >= 0);
	first = sector[at + 26];
	put(at + 28, 0x00100000, 4);
	at = root_slot(fd, "WILD       ");
	CHECK(at >= 0);
	put(at + 26, 0xfff0, 2);
	CHECK(put_sector(fd, root_sector(s)));
	at = root_slot(fd, "SHORT      ");
	CHECK(at >= 0);
	put(at + 28, 0x00100000, 4);
	CHECK(put_sector(fd, root_sector(s)));
	at = root_slot(fd, "DIR        ");
	CHECK(at >= 0);
	put(at + 26, 0x1000, 2);
	CHECK(put_sector(fd, root_sector(s)));
	at = root_slot(fd, "GOOD       ");
	CHECK(at >= DOTS_SLOT);
	/* The one before it is the short entry of the long name. */
	sector[at - DOTS_SLOT] = 0xe5;
	CHECK(put_sector(fd, root_sector(s)));
	/* The two clusters of CIRCLE lead to each other. */
	CHECK(get_sector(fd, s->reserved));
	put((int)(first + 1) * 2, first, 2);
	CHECK(put_sector(fd, s->reserved));
	EXPECT(S1(SYS_close, fd), 0);

	EXPECT(mount_vfat(disk, 0), 0);
	CHECK(holds("t/GOOD", "good"));
	CHECK(!exists("t/a long name to be lost"));
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/WILD", O_RDWR, 0));
	EXPECT_ERR(S3(SYS_read, fd, back, PATTERN_LEN), EIO);
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/SHORT", O_RDONLY, 0));
	EXPECT_ERR(S4(SYS_pread64, fd, back, PATTERN_LEN, 512 * 1024), EIO);
	EXPECT(S1(SYS_close, fd), 0);
	/* The circle reads for as long as the size says, and no longer. */
	OK(fd, S4(SYS_openat, AT_FDCWD, "t/CIRCLE", O_RDWR, 0));
	while ((n = S3(SYS_read, fd, back, PATTERN_LEN)) > 0)
		;
	CHECK(n == 0 || n == -EIO);
	(void)S4(SYS_pwrite64, fd, "x", 1, 0x00200000);
	EXPECT(S1(SYS_close, fd), 0);
	(void)S4(SYS_newfstatat, AT_FDCWD, "t/CIRCLE", &st, 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "t/CIRCLE", 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "t/WILD", 0);
	(void)listed("t/DIR", "x");
	(void)make("t/DIR/x", "x");
	(void)S3(SYS_unlinkat, AT_FDCWD, "t/DIR", AT_REMOVEDIR);
	CHECK(holds("t/GOOD", "good"));
	EXPECT(S2(SYS_umount2, "t", 0), 0);

	/* A boot sector that says nothing possible. */
	OK(fd, S4(SYS_openat, AT_FDCWD, disk, O_RDWR, 0));
	CHECK(get_sector(fd, 0));
	put(13, 3, 1);
	CHECK(put_sector(fd, 0));
	EXPECT_ERR(mount_vfat(disk, 0), EINVAL);
	put(13, 4, 1);
	put(19, 40, 2);
	CHECK(put_sector(fd, 0));
	EXPECT_ERR(mount_vfat(disk, 0), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(format(disk, s));
	return CONF_PASS;
}
