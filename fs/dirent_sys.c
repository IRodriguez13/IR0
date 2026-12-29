/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dirent_sys.c
 * Description: getdents/getdents64 dirent encoding and scratch buffers.
 */

#include "fs_syscalls_internal.h"

/* Linux getdents (NR 78) — legacy filldir layout: d_type at reclen-1. */
struct linux_dirent {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  char d_name[];
};

#define LINUX_DIRENT_NAME_OFF ((size_t)offsetof(struct linux_dirent, d_name))

/* Linux getdents64 struct linux_dirent64 (NR 217). d_type precedes d_name. */
struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

#define LINUX_DIRENT64_NAME_OFF ((size_t)offsetof(struct linux_dirent64, d_name))

/*
 * The backends list a directory from its first entry, so every call reads
 * the listing again and resumes at the fd's cookie. The listing goes on
 * the heap (each vfs_dirent carries a path-sized name), starting at
 * GETDENTS_LIST_FIRST entries and doubling while the backend fills it, up
 * to GETDENTS_LIST_MAX entries (about 1 MiB).
 */
#define GETDENTS_LIST_FIRST 64
#define GETDENTS_LIST_MAX 4096
#define GETDENTS_RESOLVED_MAX 512
#define GETDENTS_DOT_PATH_MAX 256

/* Directory entry types (Linux DT_* subset) */
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12

static int getdents_skip_name(const char *name)
{
  size_t name_len;

  if (!name || name[0] == '\0')
    return 1;
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    return 1;
  if ((unsigned char)name[0] <= ' ')
    return 1;
  if (strchr(name, '/'))
    return 1;

  name_len = strlen(name) + 1;
  if (name_len <= 1 || name_len >= 256)
    return 1;

  return 0;
}

/*
 * d_ino and d_type of @ent: what stat(2) says where the backend does not.
 * @seq stands for the number of an entry that went meanwhile.
 */
static void getdents_entry_meta(const char *dir_path, const struct vfs_dirent *ent,
                                int seq, uint64_t *ino, uint8_t *dtype)
{
  char full_path[512];
  size_t path_len = strlen(dir_path);
  stat_t st;

  *ino = ent->ino ? ent->ino : (uint64_t)(seq + 1);
  *dtype = ent->type ? ent->type : DT_REG;
  if (ent->ino && ent->type)
    return;

  snprintf(full_path, sizeof(full_path), "%s%s%s", dir_path,
           path_len > 0 && dir_path[path_len - 1] == '/' ? "" : "/", ent->name);
  if (vfs_stat(full_path, &st) < 0)
    return;
  if (!ent->ino && st.st_ino)
    *ino = (uint64_t)st.st_ino;
  if (!ent->type && (st.st_mode & S_IFMT))
    *dtype = S_DT(st.st_mode);
}

/*
 * Linux dcache_readdir() emits "." and ".." first; IR0 backends do not list
 * them, so the syscall synthesizes them as the first two cookies.
 */
#define GETDENTS_DOT_ENTRIES 2

static void getdents_dot_meta(const char *dir_path, const stat_t *dir_st,
                              int dotdot, uint64_t *ino, uint8_t *dtype)
{
  char parent[GETDENTS_DOT_PATH_MAX];
  const char *slash;
  stat_t parent_st;

  *dtype = DT_DIR;
  *ino = dir_st->st_ino ? (uint64_t)dir_st->st_ino : 1U;
  if (!dotdot)
    return;

  slash = strrchr(dir_path, '/');
  if (!slash || slash == dir_path ||
      (size_t)(slash - dir_path) >= sizeof(parent))
  {
    parent[0] = '/';
    parent[1] = '\0';
  }
  else
  {
    memcpy(parent, dir_path, (size_t)(slash - dir_path));
    parent[slash - dir_path] = '\0';
  }
  if (vfs_stat(parent, &parent_st) >= 0 && parent_st.st_ino)
    *ino = (uint64_t)parent_st.st_ino;
}

/*
 * Position cookies (d_off and the fd offset). "." and ".." are 1 and 2.
 * When the backend gives each entry a stable cookie (vfs_dirent.off,
 * growing along the list) an entry's cookie is 2 + off: removing names
 * already read does not move the ones after them, so a walk that unlinks
 * what it reads (rm -rf, LTP tst_rmdir) still sees every entry. Otherwise
 * the cookie is the entry's index after the dots, as before.
 */
static int getdents_stable_cookies(const struct vfs_dirent *entries,
                                   int entry_count)
{
  uint64_t last = 0;

  for (int i = 0; i < entry_count; i++)
  {
    if (getdents_skip_name(entries[i].name))
      continue;
    if (entries[i].off <= last || entries[i].off > INT64_MAX - 3)
      return 0;
    last = entries[i].off;
  }
  return 1;
}

static uint64_t getdents_cookie(const struct vfs_dirent *ent, int visible_idx,
                                int stable)
{
  if (stable)
    return ent->off + GETDENTS_DOT_ENTRIES;
  return (uint64_t)visible_idx + 1;
}

/* Linux filldir: ALIGN(name_off + strlen(name) + 2, 8) — +2 = NUL + d_type byte. */
static size_t linux_dirent_reclen(size_t name_len_with_nul)
{
  size_t namlen = name_len_with_nul - 1U;

  return (LINUX_DIRENT_NAME_OFF + namlen + 2U + 7U) & ~((size_t)7U);
}

/* Linux filldir64: ALIGN(name_off + strlen(name) + 1, 8). */
static size_t linux_dirent64_reclen(size_t name_len_with_nul)
{
  size_t namlen = name_len_with_nul - 1U;

  return (LINUX_DIRENT64_NAME_OFF + namlen + 1U + 7U) & ~((size_t)7U);
}

static const char *file_dir_path(const struct file *f, char *buf, size_t bufsz)
{
  const char *path = file_path(f);

  if (path[0] == '\0')
    return NULL;
  if (is_absolute_path(path))
  {
    if (normalize_path(path, buf, bufsz) != 0)
      return NULL;
    return buf;
  }

  /* A relative name is below the current directory. */
  if (ir0_resolve_kpath_at(NULL, path, buf, bufsz) != 0)
    return NULL;
  return buf;
}

#define GETDENTS_KBUF_MAX 4096

/*
 * Directory listing scratch, on the heap rather than on the stack.
 *
 * These three buffers made sys_getdents_common's frame 11 KiB. A getdents
 * over virtio-9p reaches hs_readdir and virtio_9p_readdir, each with a 4 KiB
 * frame of its own, so a single `ls` on a 9p directory spent 20 KiB of a
 * 32 KiB kernel stack. An interrupt landing on top of that chain ran into
 * the guard page, and the resulting fault escalated to a double fault: that
 * is what a `find` over the host share hit. Off the stack the chain costs a
 * few hundred bytes and leaves the interrupt room to run.
 */
struct getdents_scratch
{
  char resolved_dir[GETDENTS_RESOLVED_MAX];
  char kernel_buf[GETDENTS_KBUF_MAX];
};

/*
 * getdents_list - Read the whole listing of @dir_path into a heap array.
 * Returns the entry count with *@out set (the caller kfree()s it), or
 * -errno with *@out NULL.
 */
static int getdents_list(const char *dir_path, struct vfs_dirent **out)
{
  int cap = GETDENTS_LIST_FIRST;

  *out = NULL;
  for (;;)
  {
    struct vfs_dirent *ents = kcalloc((size_t)cap, sizeof(*ents));
    int n;

    if (!ents)
      return -ENOMEM;
    n = vfs_readdir(dir_path, ents, cap);
    if (n < 0)
    {
      kfree(ents);
      return n;
    }
    if (n < cap || cap >= GETDENTS_LIST_MAX)
    {
      *out = ents;
      return n;
    }
    kfree(ents);
    cap *= 2;
  }
}

static int64_t getdents_emit(struct vfs_file *vf, void *dirent, size_t count,
                             int legacy_layout, struct getdents_scratch *scr,
                             const char *dir_path, const stat_t *dir_st,
                             const struct vfs_dirent *entries,
                             int entry_count);

static int64_t getdents_scratch(struct file *f, void *dirent, size_t count,
                                int legacy_layout,
                                struct getdents_scratch *scr)
{
  struct vfs_file *vf = file_vfs(f);
  struct vfs_dirent *entries;
  const char *dir_path;
  int entry_count;
  int cached = 0;
  int may_cache;
  int64_t version = 0;
  stat_t st;
  int64_t rc;

  dir_path = file_dir_path(f, scr->resolved_dir, GETDENTS_RESOLVED_MAX);
  if (!dir_path || !vf || vfs_stat(dir_path, &st) < 0 ||
      !S_ISDIR(st.st_mode))
    return -ENOTDIR;

  /*
   * The open file keeps the listing while no name of the directory changes:
   * the next getdents of it does not read the directory again. i_version,
   * taken before the listing, tells; the times, in seconds, only what changes
   * behind the VFS. Times of zero mean that the filesystem does not stamp the
   * directory (proc), so that listing is read every time.
   */
  may_cache = vf->inode && !(vf->inode->i_sb->s_flags & SB_NOCACHE) &&
              (st.st_mtime != 0 || st.st_ctime != 0);
  if (may_cache)
    version = atomic64_read(&vf->inode->i_version);
  if (vf->dirents && may_cache && vf->dirent_version == version &&
      vf->dirent_mtime == st.st_mtime && vf->dirent_ctime == st.st_ctime)
  {
    entries = vf->dirents;
    entry_count = vf->dirent_count;
    cached = 1;
  }
  else
  {
    entry_count = getdents_list(dir_path, &entries);
    if (entry_count < 0)
      return entry_count;
    kfree(vf->dirents);
    vf->dirents = NULL;
    vf->dirent_count = 0;
    if (may_cache && entry_count < GETDENTS_LIST_MAX)
    {
      vf->dirents = entries;
      vf->dirent_count = entry_count;
      vf->dirent_version = version;
      vf->dirent_mtime = st.st_mtime;
      vf->dirent_ctime = st.st_ctime;
      cached = 1;
    }
  }

  rc = getdents_emit(vf, dirent, count, legacy_layout, scr, dir_path,
                     &st, entries, entry_count);
  if (!cached)
    kfree(entries);
  return rc;
}

static int64_t sys_getdents_common(int fd, void *dirent, size_t count, int legacy_layout)
{
  struct fd f_fd __free(fdput) = fdget(fd);
  struct file *f = fd_file(f_fd);
  struct getdents_scratch *scr;
  int64_t rc;

  if (!f || (f->flags & IR0_O_PATH))
    return -EBADF;
  if (!dirent || count == 0)
    return -EINVAL;
  scr = kmalloc(sizeof(*scr));
  if (!scr)
    return -ENOMEM;
  mutex_lock(&f->f_pos_lock);
  rc = getdents_scratch(f, dirent, count, legacy_layout, scr);
  mutex_unlock(&f->f_pos_lock);
  kfree(scr);
  return rc;
}

/* Encode the entries from the position of @vf on and copy them to @dirent. */
static int64_t getdents_emit(struct vfs_file *vf, void *dirent, size_t count,
                             int legacy_layout, struct getdents_scratch *scr,
                             const char *dir_path, const stat_t *dir_st,
                             const struct vfs_dirent *entries,
                             int entry_count)
{
  int stable;
  uint64_t start_cookie;
  uint64_t last_cookie;
  size_t user_budget;
  size_t user_off;
  char *const kernel_buf = scr->kernel_buf;
  size_t buf_offset;
  int64_t copy_size;

  stable = getdents_stable_cookies(entries, entry_count);
  start_cookie = (uint64_t)vf->pos;

  buf_offset = 0;

  {
    int visible_idx = 0;

    /* i < 0 walks the synthesized "." (-2) and ".." (-1). */
    for (int i = -GETDENTS_DOT_ENTRIES; i < entry_count; i++)
    {
      const char *name;
      size_t name_len;
      size_t reclen;
      uint64_t ino;
      uint64_t cookie;
      uint8_t dtype;

      if (i < 0)
        name = (i == -GETDENTS_DOT_ENTRIES) ? "." : "..";
      else if (getdents_skip_name(entries[i].name))
        continue;
      else
        name = entries[i].name;

      if (i < 0)
        cookie = (uint64_t)(i + GETDENTS_DOT_ENTRIES + 1);
      else
        cookie = getdents_cookie(&entries[i], visible_idx, stable);
      if (cookie <= start_cookie)
      {
        visible_idx++;
        continue;
      }

      name_len = strlen(name) + 1;
      if (i < 0)
        getdents_dot_meta(dir_path, dir_st, i == -1, &ino, &dtype);
      else
        getdents_entry_meta(dir_path, &entries[i], visible_idx, &ino, &dtype);

      if (legacy_layout)
        reclen = linux_dirent_reclen(name_len);
      else
        reclen = linux_dirent64_reclen(name_len);

      if (buf_offset + reclen > GETDENTS_KBUF_MAX)
        break;

      if (legacy_layout)
      {
        struct linux_dirent *dent =
            (struct linux_dirent *)(kernel_buf + buf_offset);

        memset(dent, 0, reclen);
        dent->d_ino = ino;
        dent->d_off = (int64_t)cookie;
        dent->d_reclen = (unsigned short)reclen;
        memcpy(dent->d_name, name, name_len);
        ((char *)dent)[reclen - 1U] = (char)dtype;
      }
      else
      {
        struct linux_dirent64 *dent =
            (struct linux_dirent64 *)(kernel_buf + buf_offset);

        memset(dent, 0, reclen);
        dent->d_ino = ino;
        dent->d_off = (int64_t)cookie;
        dent->d_reclen = (unsigned short)reclen;
        dent->d_type = dtype;
        memcpy(dent->d_name, name, name_len);
      }

      buf_offset += reclen;
      visible_idx++;
    }
  }

  if (buf_offset == 0)
    return 0;

  user_budget = count;
  user_off = 0;
  while (user_off < buf_offset)
  {
    unsigned short dent_reclen;
    size_t min_reclen;

    if (legacy_layout)
    {
      struct linux_dirent *dent =
          (struct linux_dirent *)(kernel_buf + user_off);

      dent_reclen = dent->d_reclen;
      min_reclen = LINUX_DIRENT_NAME_OFF + 2U;
    }
    else
    {
      struct linux_dirent64 *dent =
          (struct linux_dirent64 *)(kernel_buf + user_off);

      dent_reclen = dent->d_reclen;
      min_reclen = LINUX_DIRENT64_NAME_OFF + 2U;
    }

    if ((size_t)dent_reclen < min_reclen ||
        user_off + (size_t)dent_reclen > buf_offset)
      return -EIO;
    if ((size_t)dent_reclen > user_budget)
      break;
    user_off += (size_t)dent_reclen;
    user_budget -= (size_t)dent_reclen;
  }

  if (user_off == 0)
    return -EINVAL;

  copy_size = (int64_t)user_off;
  if (copy_to_user(dirent, kernel_buf, (size_t)copy_size) != 0)
    return -EFAULT;

  /* The next call resumes after the last record the caller received. */
  {
    size_t pos = 0;

    last_cookie = start_cookie;
    while (pos < user_off)
    {
      unsigned short dent_reclen;
      size_t min_reclen;

      if (legacy_layout)
      {
        struct linux_dirent *dent =
            (struct linux_dirent *)(kernel_buf + pos);

        dent_reclen = dent->d_reclen;
        min_reclen = LINUX_DIRENT_NAME_OFF + 2U;
      }
      else
      {
        struct linux_dirent64 *dent =
            (struct linux_dirent64 *)(kernel_buf + pos);

        dent_reclen = dent->d_reclen;
        min_reclen = LINUX_DIRENT64_NAME_OFF + 2U;
      }

      if ((size_t)dent_reclen < min_reclen ||
          pos + (size_t)dent_reclen > user_off)
        break;
      /* d_off sits at the same offset in both layouts. */
      last_cookie = (uint64_t)((const struct linux_dirent64 *)(kernel_buf +
                                                               pos))->d_off;
      pos += (size_t)dent_reclen;
    }
    vf->pos = (off_t)last_cookie;
  }

  return copy_size;
}

int64_t sys_getdents(int fd, void *dirent, size_t count)
{
  /* NR 78: struct linux_dirent, d_type in the last byte of the record. */
  return sys_getdents_common(fd, dirent, count, 1);
}

int64_t sys_getdents64(int fd, void *dirent, size_t count)
{
  return sys_getdents_common(fd, dirent, count, 0);
}
