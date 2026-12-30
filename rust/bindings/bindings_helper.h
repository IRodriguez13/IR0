/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Headers bindgen turns into rust/bindings. Only public facades and the
 * Rust helper entry points. Driver-private headers stay out; the NIC table's
 * is what every NIC driver fills in.
 */
#include <drivers/net/net_drivers.h>
#include <errno.h>
#include <fs/vfs.h>
#include <ir0/blockdev.h>
#include <ir0/boot_memory.h>
#include <ir0/capability.h>
#include <ir0/cgroup.h>
#include <ir0/buffer.h>
#include <ir0/io.h>
#include <ir0/clock.h>
#include <ir0/completion.h>
#include <ir0/cred.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/device.h>
#include <ir0/drm/drm_drv.h>
#include <ir0/drm/drm_gem.h>
#include <ir0/drm/virtgpu.h>
#include <ir0/driver.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/idle.h>
#include <ir0/inode.h>
#include <ir0/input.h>
#include <ir0/io_async.h>
#include <ir0/iomap.h>
#include <ir0/irq.h>
#include <ir0/kmem.h>
#include <ir0/msi.h>
#include <ir0/net.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <ir0/mman.h>
#include <ir0/mutex.h>
#include <ir0/partition.h>
#include <ir0/pci.h>
#include <ir0/pmm.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/pseudo_fs.h>
#include <ir0/random.h>
#include <ir0/resource_registry.h>
#include <ir0/rtc.h>
#include <ir0/rtnetlink.h>
#include <ir0/rust_helpers.h>
#include <ir0/serial_io.h>
#include <ir0/sock_proc.h>
#include <ir0/statfs.h>
#include <ir0/socket.h>
#include <ir0/timekeeping.h>
#include <ir0/timer.h>
#include <ir0/uio.h>
#include <ir0/version.h>
#include <ir0/vfs_backend.h>
#include <ir0/virtio.h>
#include <ir0/virtio_9p.h>
#include <ir0/vma.h>
#include <ir0/wait.h>
#include <net/sock.h>

/* Its structs with the kernel's timespec, not the C library's. */
#ifndef __KERNEL__
#define __KERNEL__
#include <sound/asound.h>
#undef __KERNEL__
#else
#include <sound/asound.h>
#endif
