/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: user_namespace.c
 * Description: User namespaces and the capabilities a task has over them
 *              (Linux kernel/user_namespace.c, security/commoncap.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/capability.h>
#include <ir0/errno.h>
#include <ir0/fs_struct.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/process.h>
#include <ir0/process_domains.h>
#include <ir0/user_namespace.h>
#include <linux/securebits.h>
#include <string.h>

/* Linux create_user_ns(): how deep they nest. */
#define USER_NS_MAX_LEVEL 32
#define USER_NS_MAX_DEFAULT 4096

int max_user_namespaces = USER_NS_MAX_DEFAULT;
static atomic_t nr_user_ns = ATOMIC_INIT(0);

/* Guards the writing of maps and of setgroups_allowed. */
static DEFINE_MUTEX(userns_state_mutex);

/* Every id but (uint32_t)-1 is itself. */
static struct uid_gid_extent identity = { 0, 0, UINT32_MAX };

struct user_namespace init_user_ns = {
	.count = { ATOMIC_INIT(1) },
	.ns = { .inum = PROC_USER_INIT_INO, .ops = &userns_operations },
	.uid_map = { &identity, ATOMIC_INIT(1) },
	.gid_map = { &identity, ATOMIC_INIT(1) },
	.setgroups_allowed = true,
	.parent_could_setfcap = true,
};

struct user_namespace *get_user_ns(struct user_namespace *ns)
{
	if (ns != &init_user_ns)
		refcount_inc(&ns->count);
	return ns;
}

/* At most USER_NS_MAX_LEVEL deep, as each lets go of its parent. */
void put_user_ns(struct user_namespace *ns)
{
	if (!ns || ns == &init_user_ns || !refcount_dec_and_test(&ns->count))
		return;
	atomic_sub(1, &nr_user_ns);
	kfree(ns->uid_map.extent);
	kfree(ns->gid_map.extent);
	ns_common_free(&ns->ns);
	kfree(ns);
}

bool cred_ns_capable(const struct ns_cred *cred, const struct user_namespace *ns,
		     int cap)
{
	const struct user_namespace *own = cred->user_ns;

	if (!cap_valid(cap))
		return false;
	for (; ns; ns = ns->parent)
	{
		if (ns == own)
			return (cred->cap_effective & (1ULL << cap)) != 0;
		if (ns->level <= own->level)
			return false;
		if (ns->parent == own && ns->owner == cred->euid)
			return true;
	}
	return false;
}

bool task_ns_capable(const process_t *p, const struct user_namespace *ns,
		     int cap)
{
	const struct ns_cred cred = {
		.user_ns = p->user_ns,
		.euid = p->euid,
		.cap_effective = p->cap_effective,
	};

	return cred_ns_capable(&cred, ns, cap);
}

void ns_cred_get(struct ns_cred *cred)
{
	const process_t *p = process_get_current();

	cred->user_ns = get_user_ns(current_user_ns());
	cred->euid = p ? p->euid : ROOT_UID;
	cred->egid = p ? p->egid : ROOT_GID;
	cred->cap_effective = p ? p->cap_effective : CAP_VALID_MASK;
}

void ns_cred_put(struct ns_cred *cred)
{
	put_user_ns(cred->user_ns);
	cred->user_ns = NULL;
}

bool ns_capable(const struct user_namespace *ns, int cap)
{
	const process_t *p = process_get_current();

	/* Boot code before the first task runs with every capability. */
	return p ? task_ns_capable(p, ns, cap) : cap_valid(cap);
}

struct user_namespace *task_get_user_ns(process_t *p)
{
	unsigned long flags = task_lock(p);
	struct user_namespace *ns = get_user_ns(p->user_ns);

	task_unlock(p, flags);
	return ns;
}

struct user_namespace *current_user_ns(void)
{
	const process_t *p = process_get_current();

	return p ? p->user_ns : &init_user_ns;
}

static uint32_t map_down(const struct uid_gid_map *map, uint32_t id)
{
	return idmap_down(map->extent, (size_t)atomic_read_acquire(&map->nr),
			  id, 1);
}

static uint32_t map_up(const struct uid_gid_map *map, uint32_t id)
{
	return idmap_up(map->extent, (size_t)atomic_read_acquire(&map->nr), id);
}

static uint32_t munge(uint32_t id)
{
	return id == UINT32_MAX ? OVERFLOW_ID : id;
}

uint32_t make_kuid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_down(&ns->uid_map, id);
}

uint32_t make_kgid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_down(&ns->gid_map, id);
}

uint32_t from_kuid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_up(&ns->uid_map, id);
}

uint32_t from_kgid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_up(&ns->gid_map, id);
}

uint32_t from_kuid_munged(const struct user_namespace *ns, uint32_t id)
{
	return munge(from_kuid(ns, id));
}

uint32_t from_kgid_munged(const struct user_namespace *ns, uint32_t id)
{
	return munge(from_kgid(ns, id));
}

int current_make_kuid(uint32_t *id)
{
	if (*id == UINT32_MAX)
		return 0;
	*id = make_kuid(current_user_ns(), *id);
	return *id == UINT32_MAX ? -EINVAL : 0;
}

int current_make_kgid(uint32_t *id)
{
	if (*id == UINT32_MAX)
		return 0;
	*id = make_kgid(current_user_ns(), *id);
	return *id == UINT32_MAX ? -EINVAL : 0;
}

static const struct uid_gid_map *map_of(const struct user_namespace *ns,
					enum userns_map which)
{
	return which == USERNS_UID_MAP ? &ns->uid_map : &ns->gid_map;
}

int userns_map_show(const struct user_namespace *ns, enum userns_map which,
		    char *buf, size_t count)
{
	const struct uid_gid_map *map = map_of(ns, which);
	const struct user_namespace *reader = current_user_ns();
	size_t nr = (size_t)atomic_read_acquire(&map->nr);
	size_t off = 0;
	size_t i;

	/* From inside, the outer ids are those of the parent. */
	if (reader == ns && ns->parent)
		reader = ns->parent;
	for (i = 0; i < nr && off < count; i++)
	{
		const struct uid_gid_extent *e = &map->extent[i];
		uint32_t lower = which == USERNS_UID_MAP ?
					 from_kuid(reader, e->lower_first) :
					 from_kgid(reader, e->lower_first);

		off += (size_t)snprintf(buf + off, count - off,
					"%10u %10u %10u\n", e->first, lower,
					e->count);
	}
	return (int)(off < count ? off : count);
}

/*
 * Linux verify_root_map(): with the parent's root in the map, files get
 * capabilities that count there, which takes CAP_SETFCAP over the parent.
 */
static bool map_root_permitted(const struct user_namespace *ns,
			       const struct ns_cred *opener,
			       const struct uid_gid_extent *map, size_t nr)
{
	size_t i;

	for (i = 0; i < nr && map[i].lower_first != 0; i++)
		;
	if (i == nr)
		return true;
	return opener->user_ns == ns ?
		       ns->parent_could_setfcap :
		       cred_ns_capable(opener, ns->parent, CAP_SETFCAP);
}

/* Linux new_idmap_permitted(): the outer ids of @map are the parent's. */
static bool map_permitted(const struct user_namespace *ns, enum userns_map which,
			  const struct ns_cred *opener,
			  const struct uid_gid_extent *map, size_t nr)
{
	int cap = which == USERNS_UID_MAP ? CAP_SETUID : CAP_SETGID;

	if (which == USERNS_UID_MAP && !map_root_permitted(ns, opener, map, nr))
		return false;
	/*
	 * Who made the namespace may map itself. Its group only once nobody
	 * in there can leave a group: leaving one can also give access.
	 */
	if (nr == 1 && map[0].count == 1 && ns->owner == opener->euid)
	{
		if (which == USERNS_UID_MAP &&
		    make_kuid(ns->parent, map[0].lower_first) == opener->euid)
			return true;
		if (which == USERNS_GID_MAP && !ns->setgroups_allowed &&
		    make_kgid(ns->parent, map[0].lower_first) == opener->egid)
			return true;
	}
	return ns_capable(ns->parent, cap) &&
	       cred_ns_capable(opener, ns->parent, cap);
}

int userns_map_write(struct user_namespace *ns, enum userns_map which,
		     const struct ns_cred *opener, const char *text, size_t len)
{
	const struct uid_gid_extent *outer;
	struct uid_gid_extent *parsed;
	struct uid_gid_extent *extent = NULL;
	struct uid_gid_map *map;
	int nr;
	int ret = -EPERM;

	if (!ns->parent ||
	    (opener->user_ns != ns && opener->user_ns != ns->parent))
		return -EPERM;
	map = which == USERNS_UID_MAP ? &ns->uid_map : &ns->gid_map;
	outer = map_of(ns->parent, which)->extent;
	parsed = kmalloc(UID_GID_MAP_MAX_EXTENTS * sizeof(*parsed));
	if (!parsed)
		return -ENOMEM;
	mutex_lock(&userns_state_mutex);
	if (atomic_read(&map->nr) != 0 ||
	    !cred_ns_capable(opener, ns, CAP_SYS_ADMIN))
		goto out;
	ret = nr = idmap_parse(text, len, parsed, UID_GID_MAP_MAX_EXTENTS);
	if (nr < 0)
		goto out;
	ret = -EPERM;
	if (!map_permitted(ns, which, opener, parsed, (size_t)nr))
		goto out;
	ret = idmap_compose(parsed, (size_t)nr, outer,
			    (size_t)atomic_read_acquire(
				    &map_of(ns->parent, which)->nr));
	if (ret != 0)
		goto out;
	extent = kmalloc((size_t)nr * sizeof(*extent));
	ret = -ENOMEM;
	if (!extent)
		goto out;
	memcpy(extent, parsed, (size_t)nr * sizeof(*extent));
	map->extent = extent;
	atomic_set_release(&map->nr, nr);
	ret = 0;
out:
	mutex_unlock(&userns_state_mutex);
	kfree(parsed);
	return ret;
}

int userns_setgroups_write(struct user_namespace *ns,
			   const struct ns_cred *opener, const char *text,
			   size_t len)
{
	bool allow = len >= 5 && memcmp(text, "allow", 5) == 0;
	size_t i = allow ? 5 : 4;
	int ret = 0;

	if (!allow && (len < 4 || memcmp(text, "deny", 4) != 0))
		return -EINVAL;
	while (i < len && (text[i] == ' ' || (text[i] >= '\t' && text[i] <= '\r')))
		i++;
	if (i != len)
		return -EINVAL;
	if (!cred_ns_capable(opener, ns, CAP_SYS_ADMIN))
		return -EPERM;
	mutex_lock(&userns_state_mutex);
	/* Never allowed again, nor denied after gid_map was judged by it. */
	if (allow)
		ret = ns->setgroups_allowed ? 0 : -EPERM;
	else if (atomic_read(&ns->gid_map.nr) != 0)
		ret = -EPERM;
	else
		ns->setgroups_allowed = false;
	mutex_unlock(&userns_state_mutex);
	return ret;
}

bool userns_may_setgroups(const struct user_namespace *ns)
{
	bool ret;

	mutex_lock(&userns_state_mutex);
	ret = atomic_read(&ns->gid_map.nr) != 0 && ns->setgroups_allowed;
	mutex_unlock(&userns_state_mutex);
	return ret;
}

int create_user_ns_check(void)
{
	const process_t *p = process_get_current();
	const struct user_namespace *ns = current_user_ns();

	if (ns->level > USER_NS_MAX_LEVEL ||
	    atomic_read(&nr_user_ns) >= max_user_namespaces)
		return -ENOSPC;
	/* CAP_SYS_CHROOT in the new one would let the caller out. */
	if (current_chrooted())
		return -EPERM;
	if (from_kuid(ns, p->euid) == UINT32_MAX ||
	    from_kgid(ns, p->egid) == UINT32_MAX)
		return -EPERM;
	return 0;
}

int create_user_ns(struct user_namespace **out)
{
	const process_t *p = process_get_current();
	struct user_namespace *parent = current_user_ns();
	struct user_namespace *ns = kcalloc(1, sizeof(*ns));
	int ret;

	if (!ns)
		return -ENOMEM;
	ret = ns_common_init(&ns->ns, &userns_operations, parent);
	if (ret != 0)
	{
		kfree(ns);
		return ret;
	}
	atomic_add(1, &nr_user_ns);
	refcount_set(&ns->count, 1);
	ns->parent = parent;
	ns->level = parent->level + 1;
	ns->owner = p->euid;
	ns->group = p->egid;
	ns->parent_could_setfcap = ns_capable(parent, CAP_SETFCAP);
	mutex_lock(&userns_state_mutex);
	ns->setgroups_allowed = parent->setgroups_allowed;
	mutex_unlock(&userns_state_mutex);
	*out = ns;
	return 0;
}

void set_task_user_ns(process_t *p, struct user_namespace *ns)
{
	const uint32_t kept = SECURE_ALL_UNPRIVILEGED |
			      SECURE_ALL_UNPRIVILEGED << 1;
	struct user_namespace *old = p->user_ns;
	const struct user_namespace *n;
	bool owned = false;
	uint64_t registry;
	unsigned long flags;

	for (n = ns; n->parent; n = n->parent)
		owned |= n->parent == old && n->owner == p->euid;
	/* Nobody attaches by the old credentials to a task with the new. */
	registry = process_registry_lock();
	flags = task_lock(p);
	/*
	 * @ns is below @old, whose capabilities made or joined it, and holds
	 * it: who read p->user_ns before this can go on using it.
	 */
	p->user_ns = ns;
	p->cap_inheritable = 0;
	p->cap_permitted = CAP_VALID_MASK;
	p->cap_effective = CAP_VALID_MASK;
	p->cap_bset = CAP_VALID_MASK;
	p->cap_ambient = 0;
	p->securebits &= kept;
	/* Linux cred_cap_issubset(): more than the task could do before. */
	if (!owned)
		p->dumpable = 0;
	task_unlock(p, flags);
	process_registry_unlock(registry);
	put_user_ns(old);
}

int copy_user_ns(unsigned long flags, process_t *child)
{
	struct user_namespace *ns;
	int ret;

	if (!(flags & CLONE_NEWUSER))
		return 0;
	ret = create_user_ns(&ns);
	if (ret == 0)
		set_task_user_ns(child, ns);
	return ret;
}

int setns_user_check(process_t *cur, const struct user_namespace *ns)
{
	/* Not to get back the capabilities the task gave up. */
	if (ns == cur->user_ns)
		return -EINVAL;
	if (process_unshare_check(cur, CLONE_THREAD) != 0 ||
	    (cur->fs && refcount_read(&cur->fs->users) > 1))
		return -EINVAL;
	if (current_chrooted() && !ns_capable(cur->user_ns, CAP_SYS_CHROOT))
		return -EPERM;
	return ns_capable(ns, CAP_SYS_ADMIN) ? 0 : -EPERM;
}

static struct ns_common *userns_get(process_t *task)
{
	return &task_get_user_ns(task)->ns;
}

static void userns_put(struct ns_common *ns)
{
	put_user_ns(ns_container(ns, struct user_namespace));
}

const struct proc_ns_operations userns_operations = {
	.name = "user",
	.type = CLONE_NEWUSER,
	.get = userns_get,
	.put = userns_put,
};
