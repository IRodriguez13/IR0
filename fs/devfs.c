/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: devfs.c
 * Description: /dev core — registry, init, path lookup and node lifecycle.
 */

#include "devfs_internal.h"

#include <ir0/console.h>
#include <ir0/audio.h>
#include <ir0/net.h>
#include <ir0/blockdev.h>
#include <ir0/kmem.h>
#include <ir0/partition.h>
#include <string.h>
#include <ir0/clock.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/klog.h>
#include <ir0/serial_io.h>
#include <ir0/ipc.h>
#include <ir0/bluetooth.h>
#include <ir0/copy_user.h>
#include <ir0/input.h>
#include <ir0/cred.h>
#include <ir0/fb.h>
#include <ir0/ktm/userdev.h>
#include <ir0/io_async.h>
#include <linux/kd.h>
#include <linux/keyboard.h>
#include <linux/vt.h>
#include "vfs.h"
#include <ir0/devfs.h>
#include <ir0/spinlock.h>

pid_t devfs_current_pid(void)
{
    return ir0_current_pid();
}

/* Device registry — room for builtins + dense disk/part topology */
#define MAX_DEV_NODES 224
static devfs_node_t *dev_nodes[MAX_DEV_NODES];
static int num_dev_nodes = 0;
/* Guards dev_nodes[], num_dev_nodes and every node's ref_count. */
static ir0_spinlock_t devfs_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

/*
 * devtmpfs (Linux drivers/base/devtmpfs.c): /dev is a tmpfs the kernel
 * fills with one node per registered device, owned by root, with the
 * node's Linux number. Opening it reaches the driver through st_rdev;
 * everything else in /dev (FIFOs, sockets, symlinks) is plain tmpfs.
 */
#define DEVTMPFS_ROOT "/dev"

static int devtmpfs_mounted;

static int devtmpfs_node_path(const devfs_node_t *node, char *out, size_t size)
{
    int n = snprintf(out, size, DEVTMPFS_ROOT "/%s", node->entry.name);

    return n > 0 && (size_t)n < size ? 0 : -ENAMETOOLONG;
}

/* S_IFBLK for a node that says so; every other one is a character device. */
static mode_t devfs_node_type(const devfs_node_t *node)
{
    return (node->entry.mode & S_IFMT) == S_IFBLK ? S_IFBLK : S_IFCHR;
}

void devtmpfs_create_node(devfs_node_t *node)
{
    char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!path)
        return;
    char *slash;

    if (!devtmpfs_mounted || !node || !node->entry.name ||
        devtmpfs_node_path(node, path, VFS_PATH_MAX) != 0)
        return;
    /* Linux create_path(): the directories of a nested name. */
    for (slash = strchr(path + sizeof(DEVTMPFS_ROOT), '/'); slash;
         slash = strchr(slash + 1, '/'))
    {
        *slash = '\0';
        (void)vfs_kern_mknod(path, S_IFDIR | 0755, 0, 0, 0);
        *slash = '/';
    }
    if (vfs_kern_mknod(path, devfs_node_type(node) | (node->entry.mode & 07777),
                       node->entry.rdev, node->entry.uid,
                       node->entry.gid) != 0)
        klog_error("DEVFS", "DEVTMPFS_NODE_FAIL");
}

void devtmpfs_delete_node(devfs_node_t *node)
{
    char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!path)
        return;
    stat_t st;

    if (!devtmpfs_mounted || !node || !node->entry.name ||
        devtmpfs_node_path(node, path, VFS_PATH_MAX) != 0)
        return;
    /* Linux dev_mynode(): only the node this device made goes. */
    if (vfs_stat(path, &st) == 0 && (st.st_mode & S_IFMT) == devfs_node_type(node) &&
        st.st_rdev == node->entry.rdev)
        (void)vfs_kern_unlink(path);
}

int devtmpfs_mount(void)
{
    int ret;
    int i;

    ensure_devfs_init();
    ret = vfs_mkdir(DEVTMPFS_ROOT, 0755);
    if (ret != 0 && ret != -EEXIST)
        klog_warn("DEVTMPFS", "no /dev directory on the root filesystem");
    ret = vfs_mount("devtmpfs", DEVTMPFS_ROOT, "devtmpfs");
    if (ret != 0)
        return ret;
    devtmpfs_mounted = 1;
    for (i = 0; i < num_dev_nodes; i++)
        devtmpfs_create_node(dev_nodes[i]);
    /*
     * The links every Linux /dev has (udev, systemd static nodes):
     * /dev/fd and the standard streams name the caller's descriptors.
     */
    (void)vfs_kern_symlink("/proc/self/fd", DEVTMPFS_ROOT "/fd");
    (void)vfs_kern_symlink("/proc/self/fd/0", DEVTMPFS_ROOT "/stdin");
    (void)vfs_kern_symlink("/proc/self/fd/1", DEVTMPFS_ROOT "/stdout");
    (void)vfs_kern_symlink("/proc/self/fd/2", DEVTMPFS_ROOT "/stderr");
    /* POSIX shm (shm_open(3)) is a tmpfs on /dev/shm, as Linux mounts it. */
    if (vfs_kern_mknod(DEVTMPFS_ROOT "/shm", S_IFDIR | 01777, 0, 0, 0) != 0 ||
        vfs_mount("tmpfs", DEVTMPFS_ROOT "/shm", "tmpfs") != 0)
        klog_warn("DEVTMPFS", "tmpfs mount at /dev/shm failed");
    return 0;
}

#if CONFIG_ENABLE_NETWORKING
static int devfs_net_can_read(devfs_entry_t *entry, pid_t pid)
{
    (void)entry;
    return dev_net_pid_has_echo_result(pid);
}
#endif

static int devfs_poll_default(int (*hook)(devfs_entry_t *, pid_t),
                              devfs_node_t *node, pid_t pid)
{
    if (node && node->ops && hook)
        return hook(&node->entry, pid);
    return 1;
}

int devfs_fd_can_read(uint32_t device_id, pid_t pid)
{
    devfs_node_t *node = devfs_find_node_by_id(device_id);

    return devfs_poll_default(
        node && node->ops ? node->ops->can_read : NULL, node, pid);
}

static const devfs_ops_t net_ops = {
    .read = dev_net_read,
    .write = dev_net_write,
    .ioctl = dev_net_ioctl,
#if CONFIG_ENABLE_NETWORKING
    .can_read = devfs_net_can_read,
#endif
};

static const devfs_ops_t disk_ops = {
    .read = dev_disk_read,
    .write = dev_disk_write,
    .ioctl = dev_disk_ioctl,
};

static devfs_node_t dev_net = {
    .entry = { .name = "net", .mode = 0660, .device_id = 8 },
    .ops = &net_ops,
    .ref_count = 0
};

devfs_node_t dev_disk = {
    .entry = { .name = "disk", .mode = 0660, .device_id = 9 },
    .ops = &disk_ops,
    .ref_count = 0
};

/* The node of @device_id, or NULL. Caller holds devfs_lock. */
static devfs_node_t *devfs_lookup_id(uint32_t device_id)
{
    for (int i = 0; i < num_dev_nodes; i++)
    {
        if (dev_nodes[i]->entry.device_id == device_id)
            return dev_nodes[i];
    }
    return NULL;
}

/**
 * devfs_register_node - Registra un nodo pre-asignado en devfs
 * @node: Nodo con entry y ops ya configurados
 *
 * Para dispositivos con struct estática. Para dispositivos dinámicos usar
 * devfs_register_device.
 */
int devfs_register_node(devfs_node_t *node)
{
    unsigned long irq_flags;
    int ret = 0;

    if (!node)
        return -1;
    irq_flags = ir0_spin_lock_irqsave(&devfs_lock);
    if (num_dev_nodes >= MAX_DEV_NODES)
        ret = -1;
    else if (devfs_lookup_id(node->entry.device_id))
        ret = -EEXIST;
    else
    {
        /* A node with no Linux number gets one from the local-use majors. */
        if (node->entry.rdev == 0)
            node->entry.rdev = IR0_MKDEV(DEVFS_DYN_MAJOR +
                                         (node->entry.device_id >> 8),
                                         node->entry.device_id & 0xFFu);
        dev_nodes[num_dev_nodes++] = node;
    }
    ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);
    if (ret == -EEXIST)
        klog_error("DEVFS", "DEVFS_DUP_DEVICE_ID");
    if (ret != 0)
        return ret;
    devtmpfs_create_node(node);
    return 0;
}

/*
 * devfs_unregister_node - Remove a node registered with devfs_register_node.
 * Lookups stop finding it; descriptors already open keep their node pointer.
 */
void devfs_unregister_node(devfs_node_t *node)
{
    unsigned long irq_flags;
    int i;

    if (!node)
        return;
    devtmpfs_delete_node(node);
    irq_flags = ir0_spin_lock_irqsave(&devfs_lock);
    for (i = 0; i < num_dev_nodes; i++)
    {
        if (dev_nodes[i] == node)
        {
            dev_nodes[i] = dev_nodes[num_dev_nodes - 1];
            dev_nodes[num_dev_nodes - 1] = NULL;
            num_dev_nodes--;
            break;
        }
    }
    ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);
}

static int devfs_register_node_checked(devfs_node_t *node)
{
    int rc = devfs_register_node(node);

    if (rc != 0)
        klog_error("DEVFS", "DEVFS_INIT_REGISTER_FAIL");
    return rc;
}

int devfs_init(void)
{
    if (devfs_register_node_checked(&dev_null) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_zero) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_console) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_tty) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_tty0) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_tty1) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_kmsg) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_audio) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_net) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_disk) != 0)
        return -1;
    devfs_register_disk_topology();
    if (devfs_register_node_checked(&dev_random) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_urandom) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_full) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_fb0) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_serial) != 0)
        return -1;
    if (devfs_register_node_checked(&dev_ptmx) != 0)
        return -1;
    devfs_pty_register_nodes();
    if (devfs_register_node_checked(&dev_ipc) != 0)
        return -1;
#if CONFIG_ENABLE_BLUETOOTH
    if (devfs_register_node_checked(&dev_bluetooth_hci0) != 0)
        return -1;
#endif
    ktm_userdev_register();

    return 0;
}

int64_t devfs_open_node(devfs_node_t *node, int flags)
{
    int64_t rc;

    if (!node)
        return -EINVAL;

    if (node->ops && node->ops->open)
    {
        rc = node->ops->open(&node->entry, flags);
        if (rc < 0)
            return rc;
    }

    devfs_node_get(node);
    return 0;
}

void devfs_node_get(devfs_node_t *node)
{
    unsigned long irq_flags = ir0_spin_lock_irqsave(&devfs_lock);

    node->ref_count++;
    ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);
}

int64_t devfs_close_node(devfs_node_t *node)
{
    int64_t rc;
    unsigned long irq_flags;
    int ref_after;

    if (!node)
        return -EINVAL;

    irq_flags = ir0_spin_lock_irqsave(&devfs_lock);
    if (node->ref_count == 0)
    {
        ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);
        return -EBADF;
    }

    node->ref_count--;
    ref_after = node->ref_count;
    ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);

    rc = 0;
    if (node->ops && node->ops->close)
    {
        /* Last-close teardown only; per-open state uses fops->release. */
        if (ref_after == 0)
            rc = node->ops->close(&node->entry);
    }

    return rc;
}

devfs_node_t *devfs_find_node(const char *path)
{
    devfs_node_t *found = NULL;
    unsigned long irq_flags;

    if (!path || strncmp(path, "/dev/", 5) != 0)
        return NULL;

    irq_flags = ir0_spin_lock_irqsave(&devfs_lock);
    for (int i = 0; i < num_dev_nodes && !found; i++)
    {
        if (strcmp(dev_nodes[i]->entry.name, path + 5) == 0)
            found = dev_nodes[i];
    }
    ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);
    return found;
}

devfs_node_t *devfs_find_node_by_id(uint32_t device_id)
{
    unsigned long irq_flags = ir0_spin_lock_irqsave(&devfs_lock);
    devfs_node_t *node = devfs_lookup_id(device_id);

    ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);
    return node;
}

devfs_node_t *devfs_find_node_by_rdev(uint32_t rdev)
{
    devfs_node_t *found = NULL;
    unsigned long irq_flags;

    if (rdev == 0)
        return NULL;

    irq_flags = ir0_spin_lock_irqsave(&devfs_lock);
    for (int i = 0; i < num_dev_nodes && !found; i++)
    {
        if (dev_nodes[i]->entry.rdev == rdev)
            found = dev_nodes[i];
    }
    ir0_spin_unlock_irqrestore(&devfs_lock, irq_flags);
    return found;
}

