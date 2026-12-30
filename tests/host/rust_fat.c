/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — FAT on the host
 *
 * File: rust_fat.c
 * Description: The kernel's vfat over an image in memory, called as the VFS
 *              calls it. test_rust_fat.py makes the images with the tools of
 *              Linux and gives them what this wrote.
 *
 *   list <image> <dir>          write what the image holds under <dir>
 *   work <image> <dir> <seed>   change it at random, checked against a model
 *   damage <image> <seed>       the same over an image with bytes changed
 */

#include <errno.h>
#include <fs/vfs.h>
#include <ir0/cred.h>
#include <ir0/inode.h>
#include <ir0/mutex.h>
#include <ir0/statfs.h>
#include <ir0/vfs_backend.h>
#include <string.h>

int printf(const char *format, ...);
int snprintf(char *out, unsigned long size, const char *format, ...);
void *malloc(unsigned long size);
void *calloc(unsigned long count, unsigned long size);
void free(void *p);
void abort(void) __attribute__((noreturn));
void exit(int code) __attribute__((noreturn));
int atoi(const char *text);
unsigned int alarm(unsigned int seconds);
int open(const char *path, int flags, ...);
int close(int fd);
long read(int fd, void *buf, unsigned long len);
long write(int fd, const void *buf, unsigned long len);
int mkdir(const char *path, unsigned int mode);

#define HOST_RDONLY 0
#define HOST_RDWR 2
#define HOST_CREATE (1 | 0100 | 01000)

#define IMAGE_MAX (80UL << 20)
#define FILES 60
#define DIRS 8
#define FILE_MAX 70000
#define ENTRIES 600
#define PATH 700
#define ROUNDS 1500
#define DAMAGE_ROUNDS 150
/* A run that takes longer turns in circles. */
#define LIMIT_S 40

extern struct file_system_type vfat_fs_type;

static unsigned char *image;
static size_t image_len;
static uint64_t rng;
static int damaged;

#define CHECK(cond)                                                          \
	do                                                                   \
	{                                                                    \
		if (!(cond))                                                 \
		{                                                            \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond); \
			exit(1);                                             \
		}                                                            \
	} while (0)
/* What only a disk that nobody damaged keeps. */
#define SOUND(cond) CHECK(damaged || (cond))

static unsigned int rnd(unsigned int below)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (unsigned int)((rng >> 16) % below);
}

/* The kernel that fs/fat has around it. */

int bdev_read(dev_t dev, uint64_t pos, void *buf, size_t len)
{
	(void)dev;
	if (pos > image_len || len > image_len - pos)
		return -EIO;
	memcpy(buf, image + pos, len);
	return 0;
}

int bdev_write(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	(void)dev;
	if (pos > image_len || len > image_len - pos)
		return -EIO;
	memcpy(image + pos, buf, len);
	return 0;
}

int bdev_read_direct(dev_t dev, uint64_t pos, void *buf, size_t len)
{
	return bdev_read(dev, pos, buf, len);
}

int bdev_write_direct(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	return bdev_write(dev, pos, buf, len);
}

int sync_blockdev(dev_t dev)
{
	(void)dev;
	return 0;
}

int lookup_bdev(const char *source, struct vfs_bdev *bdev)
{
	(void)source;
	bdev->dev = 1;
	return 0;
}

void *kmalloc(size_t size)
{
	return malloc(size);
}

void ir0_rust_kfree(void *p)
{
	free(p);
}

void mutex_lock(struct mutex *m)
{
	/* One task: a mutex that is taken would wait for ever. */
	CHECK(m->owner.counter == 0);
	m->owner.counter = 1;
}

void mutex_unlock(struct mutex *m)
{
	CHECK(m->owner.counter == 1);
	m->owner.counter = 0;
}

uint64_t ktime_get_real_ns(void)
{
	return UINT64_C(1700000000) * 1000000000;
}

const struct ir0_task_cred *ir0_current_cred(void)
{
	static const struct ir0_task_cred cred = { .umask = 022 };

	return &cred;
}

void ir0_rust_klog_error(const char *component, const char *text)
{
	(void)component;
	(void)text;
	SOUND(0);
}

void ir0_rust_panic(const char *text)
{
	printf("PANIC %s\n", text);
	abort();
}

/* The inodes in use, as fs/inode.c has them. */

static struct super_block sb;
static struct inode *cached[4096];

static struct inode **slot_of(ino_t ino)
{
	struct inode **free_slot = NULL;
	unsigned int i;

	for (i = 0; i < sizeof(cached) / sizeof(cached[0]); i++)
	{
		if (cached[i] && cached[i]->i_ino == ino &&
		    !(cached[i]->i_state & I_ORPHAN))
			return &cached[i];
		if (!cached[i] && !free_slot)
			free_slot = &cached[i];
	}
	CHECK(free_slot != NULL);
	return free_slot;
}

struct inode *inode_orphan(struct super_block *of, ino_t ino)
{
	struct inode *inode = *slot_of(ino);

	CHECK(of == &sb);
	if (inode)
		inode->i_state |= I_ORPHAN;
	return inode;
}

static struct inode *get(struct inode *dir, const char *name)
{
	stat_t st = { .st_ino = sb.s_root_ino, .st_mode = S_IFDIR };
	struct inode **slot;
	struct inode *inode;

	if (dir && sb.i_op->lookup(dir, name, &st) != 0)
		return NULL;
	CHECK(st.st_ino != 0);
	slot = slot_of(st.st_ino);
	if (!*slot)
	{
		inode = calloc(1, sizeof(*inode));
		inode->i_sb = &sb;
		inode->i_ino = st.st_ino;
		inode->i_mode = st.st_mode & S_IFMT;
		if (sb.s_op->open_inode(inode, dir, name) != 0)
		{
			SOUND(0);
			free(inode);
			return NULL;
		}
		*slot = inode;
	}
	SOUND(((*slot)->i_mode & S_IFMT) == (st.st_mode & S_IFMT));
	(*slot)->i_count.refs.counter++;
	return *slot;
}

static void put(struct inode *inode)
{
	unsigned int i;

	if (!inode || --inode->i_count.refs.counter > 0)
		return;
	for (i = 0; cached[i] != inode; i++)
		;
	cached[i] = NULL;
	if (inode->i_state & I_ORPHAN)
		sb.s_op->evict_inode(inode);
	sb.s_op->free_inode(inode);
	free(inode);
}

static struct inode *root;

static int mount_image(void)
{
	const struct fs_context fc = { .source = "image" };
	int ret;

	memset(&sb, 0, sizeof(sb));
	sb.s_op = vfat_fs_type.s_op;
	sb.i_op = vfat_fs_type.i_op;
	sb.io_op = vfat_fs_type.io_op;
	ret = vfat_fs_type.fill_super(&sb, &fc);
	if (ret != 0)
	{
		vfat_fs_type.kill_sb(&sb);
		return ret;
	}
	root = get(NULL, "");
	return root ? 0 : -EIO;
}

static void unmount_image(void)
{
	unsigned int i;

	put(root);
	for (i = 0; i < sizeof(cached) / sizeof(cached[0]); i++)
		CHECK(cached[i] == NULL);
	vfat_fs_type.kill_sb(&sb);
}

/* list: the tree as files of the host. */

static void copy_out(struct inode *file, const char *path)
{
	static char buf[65536];
	size_t done;
	off_t at = 0;
	int fd = path ? open(path, HOST_CREATE, 0644) : -1;
	int ret;

	CHECK(!path || fd >= 0);
	do
	{
		ret = sb.io_op->read(file, buf, sizeof(buf), &done, at);
		SOUND(ret == 0);
		if (path)
			CHECK(write(fd, buf, done) == (long)done);
		at += (off_t)done;
		/* A damaged size may be of 4 GiB. */
	} while (ret == 0 && done > 0 && (!damaged || at < (1L << 20)));
	if (path)
		close(fd);
}

static void walk(struct inode *dir, const char *path, int depth)
{
	struct vfs_dirent *list = calloc(ENTRIES, sizeof(*list));
	int n = sb.i_op->readdir(dir, list, ENTRIES);
	char name[PATH];
	stat_t st;
	int i;

	SOUND(n >= 0);
	for (i = 0; i < n; i++)
	{
		struct inode *child = get(dir, list[i].name);

		SOUND(child != NULL);
		if (!child)
			continue;
		SOUND(list[i].ino == 0 || list[i].ino == child->i_ino);
		SOUND(sb.i_op->stat(child, &st) == 0);
		if (path)
			snprintf(name, sizeof(name), "%s/%s", path, list[i].name);
		if (list[i].type == DT_DIR && depth > 0)
		{
			if (path)
				CHECK(mkdir(name, 0755) == 0);
			walk(child, path ? name : NULL, depth - 1);
		}
		else if (list[i].type != DT_DIR)
			copy_out(child, path ? name : NULL);
		put(child);
	}
	free(list);
}

/* work: the same changes to the volume and to a model of it. */

struct file
{
	int used;
	int dir;
	char name[80];
	unsigned int size;
	unsigned char *data;
	struct inode *open; /* somebody has it for a while */
};

static struct file files[FILES];
static struct
{
	int used;
	int parent;
	char name[80];
} dirs[DIRS];
static unsigned int serial;

static struct inode *dir_get(int dir)
{
	struct inode *parent;
	struct inode *inode;

	if (dir == 0)
	{
		root->i_count.refs.counter++;
		return root;
	}
	parent = dir_get(dirs[dir].parent);
	inode = parent ? get(parent, dirs[dir].name) : NULL;
	put(parent);
	SOUND(inode != NULL);
	return inode;
}

static int any_dir(void)
{
	int dir;

	do
		dir = (int)rnd(DIRS);
	while (dir != 0 && !dirs[dir].used);
	return dir;
}

static void new_name(char *out)
{
	static const char *const shape[] = {
		"F%u", "FILE%u.TXT", "f%u.c", "a file with a long name %u.text",
		"\xc3\xb1" "and\xc3\xba %u", "x.y.z.%u", ".dot%u",
		"exactly thirteen or more units in this name, number %u",
	};

	snprintf(out, 80, shape[rnd(sizeof(shape) / sizeof(shape[0]))], serial++);
}

static void check_file(struct file *f)
{
	static unsigned char buf[FILE_MAX + 100];
	struct inode *dir = dir_get(f->dir);
	struct inode *inode = dir ? get(dir, f->name) : NULL;
	size_t done = 0;
	stat_t st;

	SOUND(inode != NULL);
	if (inode)
	{
		SOUND(sb.io_op->read(inode, buf, sizeof(buf), &done, 0) == 0);
		SOUND(done == f->size && memcmp(buf, f->data, done) == 0);
		SOUND(sb.i_op->stat(inode, &st) == 0 && st.st_size == f->size);
		SOUND(!f->open || f->open == inode);
	}
	put(inode);
	put(dir);
}

static void write_some(struct file *f)
{
	static unsigned char buf[20000];
	unsigned int at = rnd(FILE_MAX - sizeof(buf));
	unsigned int len = 1 + rnd(sizeof(buf));
	struct inode *dir = dir_get(f->dir);
	struct inode *inode = dir ? get(dir, f->name) : NULL;
	size_t done = 0;
	unsigned int i;
	int ret;

	SOUND(inode != NULL);
	if (inode && rnd(4) == 0)
	{
		ret = sb.io_op->truncate(inode, at);
		SOUND(ret == 0 || ret == -ENOSPC);
		if (ret == 0)
		{
			if (at > f->size)
				memset(f->data + f->size, 0, at - f->size);
			f->size = at;
		}
	}
	else if (inode)
	{
		for (i = 0; i < len; i++)
			buf[i] = (unsigned char)rnd(256);
		ret = sb.io_op->write(inode, buf, len, &done, at);
		SOUND(ret == 0 || ret == -ENOSPC);
		if (ret == 0)
		{
			CHECK(done > 0 && done <= len);
			if (at > f->size)
				memset(f->data + f->size, 0, at - f->size);
			memcpy(f->data + at, buf, done);
			if (at + done > f->size)
				f->size = at + (unsigned int)done;
		}
	}
	put(inode);
	put(dir);
}

static void drop_file(struct file *f)
{
	free(f->data);
	put(f->open);
	memset(f, 0, sizeof(*f));
}

static void change_file(struct file *f)
{
	struct inode *dir = dir_get(f->dir);
	struct file *over = &files[rnd(FILES)];
	struct inode *to;
	char name[80];
	int into;
	int ret;

	if (!dir)
		return;
	switch (rnd(6))
	{
	case 0:
		ret = sb.i_op->unlink(dir, f->name);
		SOUND(ret == 0);
		if (ret == 0)
			drop_file(f);
		break;
	case 1:
		if (f->open)
		{
			put(f->open);
			f->open = NULL;
		}
		else
			f->open = get(dir, f->name);
		break;
	case 2:
		if (over != f && over->used)
		{
			into = over->dir;
			memcpy(name, over->name, sizeof(name));
		}
		else
		{
			over = NULL;
			into = any_dir();
			new_name(name);
		}
		to = dir_get(into);
		if (!to)
			break;
		ret = sb.i_op->rename(dir, f->name, to, name);
		put(to);
		SOUND(ret == 0 || ret == -ENOSPC);
		if (ret == 0)
		{
			if (over)
				drop_file(over);
			f->dir = into;
			memcpy(f->name, name, sizeof(name));
		}
		break;
	default:
		write_some(f);
	}
	put(dir);
}

static void change_dir(void)
{
	int dir = 1 + (int)rnd(DIRS - 1);
	struct inode *parent;
	struct inode *self;
	int i;
	int ret;
	int empty = 1;

	if (!dirs[dir].used)
	{
		int in = any_dir();
		char name[80];

		parent = dir_get(in);
		if (!parent)
			return;
		new_name(name);
		ret = sb.i_op->mkdir(parent, name, 0755);
		SOUND(ret == 0 || ret == -ENOSPC);
		if (ret == 0)
		{
			dirs[dir].used = 1;
			dirs[dir].parent = in;
			memcpy(dirs[dir].name, name, sizeof(name));
		}
		put(parent);
		return;
	}
	for (i = 0; i < FILES; i++)
		empty &= !files[i].used || files[i].dir != dir;
	for (i = 1; i < DIRS; i++)
		empty &= !dirs[i].used || dirs[i].parent != dir;
	parent = dir_get(dirs[dir].parent);
	self = parent ? get(parent, dirs[dir].name) : NULL;
	if (parent)
	{
		ret = sb.i_op->rmdir(parent, dirs[dir].name);
		SOUND(ret == (empty ? 0 : -ENOTEMPTY));
		if (ret == 0 && empty)
			dirs[dir].used = 0;
	}
	put(self);
	put(parent);
}

static void work(int rounds)
{
	struct ir0_statfs st;
	int i;

	for (i = 0; i < rounds; i++)
	{
		struct file *f = &files[rnd(FILES)];

		if (rnd(12) == 0)
			change_dir();
		else if (f->used)
			change_file(f);
		else
		{
			int in = any_dir();
			struct inode *dir = dir_get(in);
			int ret;

			if (!dir)
				continue;
			new_name(f->name);
			ret = sb.i_op->create(dir, f->name, 0644);
			SOUND(ret == 0 || ret == -ENOSPC);
			put(dir);
			if (ret == 0)
			{
				f->used = 1;
				f->dir = in;
				f->data = calloc(1, FILE_MAX);
			}
		}
		f = &files[rnd(FILES)];
		if (f->used)
			check_file(f);
	}
	SOUND(sb.s_op->statfs(&sb, &st) == 0);
	for (i = 0; i < FILES; i++)
	{
		if (files[i].used)
			check_file(&files[i]);
		put(files[i].open);
		files[i].open = NULL;
	}
}

static void forget(void)
{
	int i;

	for (i = 0; i < FILES; i++)
		if (files[i].used)
			drop_file(&files[i]);
	memset(dirs, 0, sizeof(dirs));
}

static void damage(const unsigned char *good, int round)
{
	/* The boot sector, the tables and what follows, where names are. */
	const size_t zone[] = { 96, 4096, 200000, 1000000 };
	unsigned int changes = 1 + rnd(40);

	memcpy(image, good, image_len);
	while (changes-- > 0)
	{
		size_t at = rnd((unsigned int)zone[round % 4 == 0 ? 0 : 1 + rnd(3)]);

		/* A number that is nearly right finds more than any other. */
		if (rnd(2))
			image[at] = (unsigned char)rnd(256);
		else
			image[at] = (unsigned char)(image[at] + rnd(5) - 2);
	}
}

int main(int argc, char **argv)
{
	unsigned char *good;
	int i;
	int fd;
	int mounted = 0;

	if (argc < 4)
		return 2;
	alarm(LIMIT_S);
	fd = open(argv[2], HOST_RDWR);
	CHECK(fd >= 0);
	image = malloc(IMAGE_MAX);
	image_len = (size_t)read(fd, image, IMAGE_MAX);
	close(fd);
	if (argv[1][0] == 'l')
	{
		CHECK(mount_image() == 0);
		walk(root, argv[3], 16);
		unmount_image();
		return 0;
	}
	rng = 0x9e3779b97f4a7c15u * (uint64_t)(unsigned int)atoi(argv[argc - 1]);
	if (argv[1][0] == 'w')
	{
		CHECK(mount_image() == 0);
		work(ROUNDS);
		walk(root, argv[3], 16);
		unmount_image();
		fd = open(argv[2], HOST_CREATE, 0644);
		CHECK(write(fd, image, image_len) == (long)image_len);
		close(fd);
		return 0;
	}
	damaged = 1;
	good = malloc(image_len);
	memcpy(good, image, image_len);
	for (i = 0; i < DAMAGE_ROUNDS; i++)
	{
		damage(good, i);
		if (mount_image() != 0)
			continue;
		mounted++;
		walk(root, NULL, 6);
		work(60);
		forget();
		unmount_image();
	}
	printf("%d of %d damaged images mounted\n", mounted, DAMAGE_ROUNDS);
	return 0;
}
