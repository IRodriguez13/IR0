/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: procfs.c
 * Description: Minimal /proc filesystem dispatcher, readdir and legacy fds.
 */

#include "procfs_internal.h"
#include "vfs_internal.h"
#include <ir0/inode.h>

#define PROC_MAX_LINKS      8
#define PROC_LINK_NAME_MAX  32
#define PROC_LINK_DEST_MAX  128

/*
 * Links at the top of /proc that other subsystems add at boot (Linux
 * proc_symlink()), such as device-tree. Written before userspace runs,
 * then only read.
 */
struct proc_link
{
    char name[PROC_LINK_NAME_MAX];
    char dest[PROC_LINK_DEST_MAX];
};

static struct proc_link proc_links[PROC_MAX_LINKS];
static int proc_link_count;

/* Check if path is in /proc (mount root or under it). */
struct pid_namespace *proc_pid_ns(void)
{
    struct vfs_mount *m = vfs_find_mount("/proc");

    if (m && strcmp(m->path, "/proc") == 0 && m->sb && m->sb->s_fs_info &&
        m->fs && strcmp(m->fs->name, "proc") == 0)
        return m->sb->s_fs_info;
    return task_active_pid_ns(process_get_current());
}

bool is_proc_path(const char *path)
{
    if (!path)
        return false;
    if (strcmp(path, "/proc") == 0 || strcmp(path, "/proc/") == 0)
        return true;
    return strncmp(path, "/proc/", 6) == 0;
}

int proc_symlink(const char *name, const char *dest)
{
    struct proc_link *l;

    if (!name || !dest || !name[0] || strchr(name, '/') ||
        strlen(name) >= PROC_LINK_NAME_MAX || strlen(dest) >= PROC_LINK_DEST_MAX)
        return -EINVAL;
    if (proc_link_count >= PROC_MAX_LINKS)
        return -ENOSPC;
    l = &proc_links[proc_link_count];
    strcpy(l->name, name);
    strcpy(l->dest, dest);
    proc_link_count++;
    return 0;
}

/* The link @path ("/proc/<name>") names, or NULL. */
static const struct proc_link *proc_link_find(const char *path)
{
    if (!path)
        return NULL;

    int i;

    if (strncmp(path, "/proc/", 6) != 0)
        return NULL;
    for (i = 0; i < proc_link_count; i++)
    {
        if (strcmp(path + 6, proc_links[i].name) == 0)
            return &proc_links[i];
    }
    return NULL;
}

const char *proc_link_target(const char *path)
{
    const struct proc_link *l = proc_link_find(path);

    return l ? l->dest : NULL;
}

static int proc_readdir_add(struct vfs_dirent *entries, int max_entries, int n,
                            const char *name, uint8_t type)
{
    if (n < 0 || n >= max_entries || !name || !name[0])
        return n;

    strncpy(entries[n].name, name, sizeof(entries[n].name) - 1);
    entries[n].name[sizeof(entries[n].name) - 1] = '\0';
    entries[n].type = type;
    return n + 1;
}

static int proc_readdir_fill_pid_subdir(struct vfs_dirent *entries, int max_entries,
					int in_task)
{
	const struct proc_pid_entry *e;
	size_t i;
	int n = 0;

	for (i = 0; (e = proc_pid_entry_at(i)) != NULL; i++)
		if (e->in & (in_task ? PROC_IN_TASK : PROC_IN_PID))
			n = proc_readdir_add(entries, max_entries, n, e->name,
					     e->type);
	return n;
}

/* /proc/<pid>/task: one directory per live thread of the group. */
static int proc_readdir_fill_tasks(struct vfs_dirent *entries, int max_entries,
                                   pid_t tgid)
{
    const struct pid_namespace *ns = proc_pid_ns();
    uint64_t flags = process_registry_lock();
    process_t *p;
    int n = 0;

    for (p = process_list; p && n < max_entries; p = p->next)
    {
        pid_t nr = task_pid_nr_ns(p, ns);
        char tid[16];

        if (p->tgid != tgid || !process_is_alive(p) || !nr)
            continue;
        if (snprintf(tid, sizeof(tid), "%d", (int)nr) <= 0)
            continue;
        n = proc_readdir_add(entries, max_entries, n, tid, DT_DIR);
    }
    process_registry_unlock(flags);
    return n;
}

/* One directory per process; its threads are in its task/, as on Linux. */
static int proc_readdir_fill_pids(struct vfs_dirent *entries, int max_entries)
{
	const struct pid_namespace *ns = proc_pid_ns();
	uint64_t flags = process_registry_lock();
	process_t *p;
	int n = 0;

	for (p = process_list; p && n < max_entries; p = p->next)
	{
		char pid[16];
		/* The mounter's numbers: a task its pid namespace lacks is not here. */
		pid_t nr = task_pid_nr_ns(p, ns);

		if (p->task.pid != p->tgid || !nr)
			continue;
		snprintf(pid, sizeof(pid), "%d", (int)nr);
		n = proc_readdir_add(entries, max_entries, n, pid, DT_DIR);
	}
	process_registry_unlock(flags);
	return n;
}

/*
 * Path-based readdir for /proc mounts (no virtual fds).
 * /proc          — thread-group PIDs first, then self, then registry children
 * /proc/pid      — one dirent per live PID
 * /proc/pid/N    — status, cmdline, stat
 *
 * Digit PIDs come first so a caller that fills @entries to @max_entries still
 * sees them: process listers scan only the numeric dirents (proc(5)), then
 * open /proc/N/stat.
 */
int proc_readdir(const char *path, struct vfs_dirent *entries, int max_entries)
{
    pid_t pid;
    const char *filename;
    int n;

    if (!path || !entries || max_entries <= 0)
        return -EINVAL;

    if (strcmp(path, "/proc") == 0 || strcmp(path, "/proc/") == 0)
    {
        n = proc_readdir_fill_pids(entries, max_entries);
        n = proc_readdir_add(entries, max_entries, n, "self", DT_LNK);
        for (int i = 0; i < proc_link_count; i++)
            n = proc_readdir_add(entries, max_entries, n, proc_links[i].name, DT_LNK);
        if (n < max_entries)
        {
            int reg;

            reg = pseudo_fs_collect_registry_children("/proc", entries,
                                                     max_entries, n);
            if (reg < 0)
                return reg;
            n = reg;
        }
        return n;
    }

    if (strcmp(path, "/proc/self") == 0 || strcmp(path, "/proc/self/") == 0)
    {
        if (!process_get_current())
            return -ENOENT;
        pid = process_get_current()->task.pid;
        if (!process_find_by_pid(pid))
            return -ENOENT;
        return proc_readdir_fill_pid_subdir(entries, max_entries, 0);
    }

    filename = proc_resolve_path(path, &pid);
    if (!filename)
        return -ENOENT;

    if (strcmp(filename, "task_dir") == 0)
    {
        if (!process_find_by_pid(pid))
            return -ENOENT;
        return proc_readdir_fill_tasks(entries, max_entries, pid);
    }

    if (strcmp(filename, "pid_subdir") == 0)
    {
        if (!process_find_by_pid(pid))
            return -ENOENT;
        return proc_readdir_fill_pid_subdir(entries, max_entries,
                                            strstr(path, "/task/") != NULL);
    }

    if (strcmp(filename, "ns_dir") == 0)
    {
        const struct proc_ns_operations *ops;
        size_t i;

        if (!process_find_by_pid(pid))
            return -ENOENT;
        n = 0;
        for (i = 0; (ops = ns_entry_at(i)) != NULL; i++)
            n = proc_readdir_add(entries, max_entries, n, ops->name, DT_LNK);
        return n;
    }

    if (strcmp(filename, "fd_dir") == 0 || strcmp(filename, "fdinfo_dir") == 0)
    {
        uint8_t type = strcmp(filename, "fd_dir") == 0 ? DT_LNK : DT_REG;
        process_t *proc __free(put_task) = proc_get_task(pid);
        files_struct_t *files = proc ? get_files_struct(proc) : NULL;
        int i;

        if (!proc)
            return -ENOENT;
        if (!files)
            return 0;

        n = 0;
        for (i = files_next_fd(files, 0); i >= 0 && n < max_entries;
             i = files_next_fd(files, i + 1))
        {
            char fd_name[16];

            snprintf(fd_name, sizeof(fd_name), "%d", i);
            n = proc_readdir_add(entries, max_entries, n, fd_name, type);
        }
        files_put(files);
        return n;
    }

    return -ENOTDIR;
}

/* Get stat for /proc file */
int proc_stat(const char *path, stat_t *st)
{
    const struct proc_pid_entry *entry;
    pid_t pid;
    const char *filename;
    uid_t owner_uid;
    gid_t owner_gid;
    int owner_rc;

    if (!st || !is_proc_path(path))
        return -EINVAL;

    if (proc_link_find(path))
    {
        memset(st, 0, sizeof(stat_t));
        st->st_mode = S_IFLNK | 0777;
        st->st_nlink = 1;
        st->st_size = (off_t)strlen(proc_link_find(path)->dest);
        pseudo_fs_stat_now(st);
        return 0;
    }

    if (strcmp(path, "/proc") == 0 || strcmp(path, "/proc/") == 0)
    {
        memset(st, 0, sizeof(stat_t));
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
        pseudo_fs_stat_now(st);
        return 0;
    }

    filename = proc_parse_path(path, &pid);
    entry = filename ? proc_pid_entry_of(path, &pid) : NULL;
    if (entry || (filename && pid > 0 && (strcmp(filename, "pid_subdir") == 0 ||
                                          strcmp(filename, "self_link") == 0)))
    {
        /* Not of the table: the directory of the task, and /proc/self. */
        mode_t mode = strcmp(filename, "self_link") == 0 ? S_IFLNK | 0777
                                                         : S_IFDIR | 0555;

        if (entry)
            mode = entry->mode | (entry->type == DT_DIR ? S_IFDIR :
                                  entry->type == DT_LNK ? S_IFLNK : S_IFREG);
        owner_rc = proc_pid_get_owner(pid, &owner_uid, &owner_gid);
        if (owner_rc != 0)
            return owner_rc;
        memset(st, 0, sizeof(stat_t));
        st->st_mode = mode;
        st->st_nlink = S_ISDIR(mode) ? 2 : 1;
        st->st_uid = owner_uid;
        st->st_gid = owner_gid;
        pseudo_fs_stat_now(st);
        return 0;
    }

    {
        const pseudo_fs_entry_t *pf;
        int st_rc;

        pf = pseudo_fs_lookup(path);
        if (pf && pf->ops && pf->ops->stat)
            return pf->ops->stat(pf->ctx, st);

        st_rc = pseudo_fs_stat_path(path, st);
        if (st_rc == 0)
            return 0;
        if (st_rc != -ENOENT)
            return st_rc;
    }

    if (!filename)
        return -ENOENT;

    /*
     * Intermediate registry directories (e.g. /proc/net, /proc/bluetooth):
     * no exact node, but they contain registered leaves. Report them as real
     * directories with a live timestamp instead of ENOENT so `stat`/`ls -ld`
     * behave like Linux.
     */
    if (pseudo_fs_path_has_children(path))
    {
        memset(st, 0, sizeof(stat_t));
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
        pseudo_fs_stat_now(st);
        return 0;
    }

    /* File not found */
    return -ENOENT;
}
