# IR0 Filesystems (Backends)

| Field | Value |
|-------|-------|
| Version | 0.3 |
| IR0 phase | T0 |
| Status | stable |
| Depends on | vfs, syscalls, drivers |
| Man page | IR0-filesystems (section 7) |
| Primary sources | `fs/tmpfs/super.c`, `fs/devfs.c`, `fs/procfs.c`, `fs/pseudo_fs_registry.c`, `fs/minix/minix_fs.c`, `fs/9p/hostshare_9p.c`, `drivers/virtio/virtio_9p.c`, `includes/ir0/sysfs.h` |

## 1. Overview

IR0 exposes several filesystem backends with different routing and backing models.
Block-backed **minix** and in-memory **tmpfs** register as `file_system_type` drivers.
**virtio-9p hostshare** (`fstype "9p"`) mounts a QEMU `-virtfs` share for deep
tree ops (mkdir/readdir/rename/write-at/**symlink**/readlink). **procfs**,
**sysfs**, and **devfs** are primarily **syscall-side** namespaces (not full VFS
mounts). Static `/proc` and `/sys` nodes also use `pseudo_fs_registry.c` for
longest-prefix dispatch.

See IR0-vfs for the two-stage router diagram.

## 2. Internal architecture

| Backend | Router | Storage | Key file |
|---------|--------|---------|----------|
| minix | VFS mount | Block device (ATA/AHCI) | `fs/minix/minix_fs.c` |
| fat16 | VFS mount | Block device | `fs/fat16/fat16_disk.c` |
| ext2 | VFS mount (RO) | Block device | EXT2 backend |
| tmpfs | VFS mount | RAM inode tree | `fs/tmpfs/` |
| 9p hostshare | VFS mount | QEMU virtio-9p host dir | `fs/9p/hostshare_9p.c`, `drivers/virtio/virtio_9p.c` |
| procfs | Syscall + registry | Generated kernel text | `fs/procfs.c` |
| sysfs | Syscall + registry | Kernel/driver state | `includes/ir0/sysfs.h` |
| devfs | Syscall only | Node ops table | `fs/devfs.c` |

**devfs node:** `devfs_node_t` with `device_id`, `ref_count`, optional `ops`
(read/write/ioctl/can_read hooks). Registry max **224** nodes.

**pseudo_fs_registry:** separate tables for `/proc` and `/sys`; fd bases 1500 and 3500; max 64 static entries each, 16 dynamic matchers.

## 3. Data flow

```text
  open("/etc/passwd")     → VFS → minix → ir0_block → ATA
  open("/tmp/x")          → VFS → tmpfs → RAM inode
  open("/hostshare/...")  → VFS → 9p → virtio_9p_* (TSYMLINK/TREADLINK/…)
  open("/proc/meminfo")   → pseudo_fs_acquire_path → procfs reader
  open("/sys/...")        → pseudo_fs_acquire_path → registry ops
  open("/dev/console")    → devfs_find_node → console_ops → ir0_console_*
  open("/dev/fb0")        → devfs → fb mmap path in sys_mmap
```

**Endpoint classification:**

```text
  ┌─────────────┬──────────┬─────────────────────┐
  │ Prefix      │ Backing  │ Hardware?           │
  ├─────────────┼──────────┼─────────────────────┤
  │ / (minix)   │ disk     │ yes (ir0_block)     │
  │ /tmp tmpfs  │ RAM      │ no                  │
  │ /hostshare  │ virtio-9p│ yes (QEMU virtfs)   │
  │ /proc       │ generated│ no                  │
  │ /sys        │ mixed    │ sometimes (CPU info)│
  │ /dev/null   │ sink     │ no                  │
  │ /dev/fb0    │ driver   │ yes (framebuffer)   │
  │ /dev/events0│ input    │ yes (keyboard/mouse)│
  └─────────────┴──────────┴─────────────────────┘
```

## 4. Responsibilities

- **minix/tmpfs/9p:** implement `inode_operations`; enforce backend limits and permissions.
- **9p:** map VFS symlink/readlink/mkdir/rename onto `P9_TSYMLINK` / `TREADLINK` / etc.
- **procfs:** generate text at read time; per-process fd context where needed.
- **devfs:** register nodes at init; refcount on open/close; poll hooks per device.
- **Registry:** longest-prefix match; no duplicate full_path registration.

## 5. Subsystem boundaries

- Backends must not include syscalls or process-specific harness code (`vfs_backend.h`).
- procfs reads kernel state through `includes/ir0/*` facades, not raw driver headers in new code.
- devfs ioctl user copies whitelisted in `architecture_guard.py` for console/fb/audio.

## 6. Relations to other subsystems

| Neighbor | Interaction |
|----------|---------------|
| VFS | minix/tmpfs/9p registered in `vfs_init` |
| Drivers | devfs nodes for disk, net, fb, input; virtio-9p PCI |
| Process | proc pid directories; fd owner maps for pseudo fds |
| Block | minix LBA via `ir0/blockdev.h` |

## 7. Visual maps

```text
           syscall open path
                 │
     ┌───────────┼───────────┐
     ▼           ▼           ▼
  procfs      devfs        VFS mount table
     │           │           │
  registry    node ops    minix / tmpfs / 9p
     │           │           │
  kernel      drivers     block / RAM / virtfs
  state       facades
```

## 8. Important invariants

1. tmpfs: pages and inodes bounded by half of RAM per instance (Linux shmem defaults), **32 mount instances**.
2. `ramfs` fstype aliases to tmpfs at `vfs_mount`.
3. proc pseudo fds 1000–1999 with per-owner PID map; sysfs offsets 3000–3999.
4. ext2 is the default root (`CONFIG_ROOT_FILESYSTEM="ext2"`); a disk of another built-in type is mounted as what it is, and no mount formats a disk.
5. Negative errno throughout all backends.
6. 9p symlink requires backend `inode_operations.symlink` / `readlink` (see IR0-vfs).
7. 9p `statfs` asks the host and degrades instead of failing: `virtio_9p_statfs()` issues `Tstatfs` (opcode 8) against the root fid, and `vfs_statfs()` keeps its zeroed defaults if the server does not answer.

## 9. Debugging tips

- `/proc/mounts`, `/proc/filesystems`, `/proc/drivers` — live introspection.
- Hostshare tree smoke: `make smoke-hostshare-tree` — tags include
  `HOSTSHARE_SYMLINK_OK` (guest) and host `test -L` on probe path.
- devfs open fails `-ENOENT`: node not registered in `devfs_register_node`.
- tmpfs `-ENOSPC`: the instance's pages or inodes (half of RAM) are used up.
- No filesystem on the root disk → tmpfs fallback (serial from `vfs_init_root`).

## 10. Future roadmap

- Unified VFS registration for proc/dev/sys (today: dual router debt).
- FAT16 (RO + write audit), ext2 (RW), GPT, AHCI(+NCQ) have QEMU smokes; NVMe is Future F6.
- Richer permission model on pseudo nodes (future chmod semantics).
- Process-local mount namespaces — **not implemented**.
- 9p: more 9P2000.L ops (xattr, flock) — **not implemented**. `Tstatfs` (8) is
  implemented; `fsid` from `Rstatfs` is parsed over but discarded.

Legacy: `Documentation/FILESYSTEM.md`, `Documentation/VIRTUAL_FILESYSTEMS.md`.
