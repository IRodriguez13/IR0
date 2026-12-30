# IR0 Filesystem Architecture

> **Last verified:** 2026-10-18  
> **Source of truth:** `fs/vfs_namei.c`, `fs/vfs_mount.c`, `fs/filesystems.c`,
> `scripts/make/fs.mk`, `fs/tmpfs/`, `fs/minix/`, `fs/simplefs/`, `fs/fat/`,
> `fs/ext2/`, `fs/9p/`, `drivers/storage/ata/`, `includes/ir0/blockdev.h`,
> [`BACKLOG_REMAINING.md`](BACKLOG_REMAINING.md)

IR0 uses a VFS-first design where policy is centralized and backend filesystems
provide concrete operations.

## Active Layers

1. `fs/vfs*.c`: VFS core and backend dispatch (`vfs.c`), mount table
   (`vfs_mount.c`), open files (`vfs_file.c`), path walk and path
   operations (`vfs_namei.c`); inode and dentry caches (`inode.c`,
   `dcache.c`).
2. Backend filesystems, one directory each (`fs/<name>/`):
   - on a block device: `minix`, **vfat** (`fs/fat/`, Rust), **EXT2**
   - in-memory: `tmpfs` (also `ramfs`), `simplefs`
   - host share: `9p` (`fs/9p/`)
   - pseudo: `procfs`, `devfs`, `sysfs`, **`/heart`** (`fs/heartfs.c`)
3. Storage via `ir0_block_*` facade (`includes/ir0/blockdev.h`); ATA and **AHCI**
   register backends (both by DMA, one command at a time per IDE channel or AHCI port).

## Filesystem registry and isolation

- Each filesystem defines one `struct file_system_type` (`minix_fs_type`,
  `tmpfs_fs_type`, ...) in `fs/<name>/` and registers nothing itself.
- `scripts/make/fs.mk` lists the filesystems in registration order
  (`FILESYSTEMS`) and includes `scripts/make/fs/<name>.mk`, which adds the
  objects and the type under the filesystem's own `CONFIG_ENABLE_FS_*`.
  The build writes `<generated/filesystems.h>`; `fs/filesystems.c` turns it
  into `vfs_builtin_filesystems[]`, which `vfs_init()` registers after
  `proc`. `/proc/filesystems` prints the registered types in that order.
- A type carries its own `statfs`, `alias` (tmpfs: `ramfs`) and `fs_flags`
  (`FS_REQUIRES_DEV`, `FS_NOSUID_DEFAULT`); the VFS core never compares
  filesystem names or tests `CONFIG_ENABLE_FS_*`.
- Block filesystems resolve their mount source with `lookup_bdev()`: a
  registered block device by name, or partition *n* of one. A source that is
  not a block device fails like Linux (`-ENOENT`, `-ENOTBLK`).
- `make arch-guard` `[domain-isolation]`: a filesystem includes no header of
  another, uses no symbol another defines and tests no other filesystem's
  CONFIG symbol; the core tests none.
- Adding a filesystem: `fs/<name>/`, `scripts/make/fs/<name>.mk`, a Kconfig
  symbol and an entry in `FILESYSTEMS`.

## Inodes and open files

Design and migration stages: [`ai_driven_dev/vfs-inodes.md`](ai_driven_dev/vfs-inodes.md).

- `fs/inode.c` keeps `struct inode` (`<ir0/inode.h>`) in a cache keyed by
  (super_block, inode number). `vfs_open()` pins the inode of a regular file;
  read, write, `fstat`, `ftruncate` and `mmap` of an open file go through it.
- A backend that fills `struct inode_operations` is addressed
  by inode number: MINIX, tmpfs, ext2, simplefs, vfat (number = the
  directory slot, unless a file in use has it) and 9p (number = folded qid; the inode holds a fid in
  `i_private`, filled by `s_op->open_inode`). Its unlink calls
  `inode_orphan()`; a file still held keeps its blocks until `s_op->evict_inode`
  at the last `iput()`, so an unlinked or renamed-over open file stays
  readable and writable. Every name of a hard link reaches one inode.
- proc, sysfs, cgroup, mqueue and heart have named inodes
  (`<ir0/libfs.h>`): a fresh, uncached inode per lookup that keeps its
  path; `mmap` of their files fails with `ENODEV`.
- Symlinks, FIFOs, sockets and device nodes are inodes of the filesystem
  that holds them (`inode_operations.symlink`, `inode_operations.mknod`): ext2, MINIX and
  tmpfs store them; the others answer `EPERM`, as Linux does without the
  operation. A FIFO opens an end of its inode's pipe, a device node the
  devfs driver of its device number (`ENXIO` when none), a socket is
  `ENXIO`; AF_UNIX `connect` finds the socket by inode. MINIX, tmpfs and
  ext2 rename directories.
- `i_op->rename` replaces what the new name had. The name is at no time
  missing: after a failure it refers to the old file or the new one
  (`tests/host/ext2_stress.c` cuts the disk after each write).
- Paths are walked component by component over the dentry cache
  (`fs/dcache.c`, `vfs_path_walk()` in `fs/vfs_namei.c`): `i_op->lookup`
  fills a missed name, `..` and mount points are physical, symlinks are
  followed up to 40 per lookup (then `ELOOP`), and search permission is
  checked on every directory, symlink targets included. The walk enters
  every filesystem, `/proc` and `/sys` included, and `..` in a name the
  syscall layer resolves is the walk's, never a lexical cut.
- Every mount has a `struct super_block` (bind mounts share it); the
  inode cache is keyed by (super_block, inode number). umount of a
  filesystem with an open, mapped or orphaned file fails with `EBUSY`.
- The page cache (`mm/filemap`) belongs to the inode and holds a reference
  on it, so hard links share mapped pages and a mapped file outlives its
  names.

- Disks are read and written through `drivers/block/buffer.c` (`bdev_read()`,
  `bdev_write()`, `<ir0/buffer.h>`) by byte position, in 4 KiB pages shared by
  the filesystems and `/dev/hd*`. A write stays in memory until `sync(2)`, `fsync(2)`,
  `umount(2)` or the `flusher` thread (5 s); a writer waits for the disk when
  more than 1/32 of RAM is dirty. The cache takes the RAM nobody uses, down to
  the last 1/64, and gives clean pages back to reclaim. Power off and reboot sync;
  a machine that stops dead loses the last seconds, as on Linux. Swap goes
  past the cache.

## Current Filesystem Set

- Root filesystem: `vfs_init_root()` mounts the root disk as
  `CONFIG_ROOT_FILESYSTEM` (ext2) or, when that type says the disk is not its
  own, as the built-in type that takes it, so a MINIX disk still boots. A mount
  never formats: with no filesystem on the disk the root is an empty tmpfs.
- Images are made on the host with `scripts/rootfs/image.py` (`--format`, put a
  file, `--hardlink`, `--chown`, `--verify`). Each filesystem is a module in
  that directory; an existing image says which one it has.
- Swap files (`swapon FILE`) work on ext2 and MINIX; a file with holes is
  `EINVAL`, and a page in pieces on the disk is left out, as on Linux.
- `procfs` / `sysfs`: pseudo mounts with named inodes, served from the
  pseudo-fs registry.
- `devtmpfs` on `/dev`: a tmpfs the kernel fills with one node per
  registered device (its Linux `dev_t`), plus a 1777 `/dev/shm` for POSIX
  shm; init mounts its own tmpfs there, as on Linux.
- `devpts`: a view of devtmpfs's `/dev/pts` (Linux's single instance),
  for the `mount -t devpts` every init does.
- `/heart`: IR0 facade reexporting proc/sys + kernel meta + embedded sources.
- `tmpfs`: volatile files and directories with uid/gid and umask behavior.
- `minix`: disk-backed baseline filesystem (rw path audited via vfs-write bundle).
- `vfat`: FAT12, FAT16 and FAT32 with long names on any registered block
  device or partition, in Rust (`fs/fat/` over `rust/kernel/fs.rs`, the trait
  for any filesystem in Rust). Judged by `fsck.fat` and `mcopy` over images on
  the host (`tests/host/test_rust_fat.py`, damaged ones too) and by the
  `fs_vfat_*` conformance cases. A whole disk is mounted only if it has a FAT
  of its own: name the partition (`/dev/sda1`), as in Linux. The short alias
  of a long name (`LONGFI~1`) finds nothing.
- `simplefs`: in-memory flat store named by the mount source (any string).
- `ext2`: read-only mount smoke (`smoke-ext2-mount`).
- GPT partition probe: `smoke-gpt-partition`.

## Permission Model in Path

- Access checks are done against effective credentials (`euid`, `egid`).
- `chmod` policy: owner-or-root at syscall and VFS boundary.
- `chown` policy: root-only at syscall and VFS boundary.
- Backends (`tmpfs`, `minix`) also enforce policy to avoid bypasses.

## Semantics and Behavior

- Negative errno is returned consistently for failure paths.
- `O_TRUNC` is supported through VFS truncate operation dispatch.
- Relative paths are resolved against per-process `cwd`.
- `/proc` per-process contexts avoid pseudo-fd collisions across processes.

### MINIX directory names

The on-disk name field is `MINIX_NAME_LEN` (14) bytes and carries **no
terminator when the name fills it**. Treating it as a C string reads into the
following directory entry.

- `minix_dirent_name()` is the only sanctioned way to read the field: bounded
  copy into a `MINIX_NAME_LEN + 1` buffer.
- A component longer than the field is rejected with `-ENAMETOOLONG` by
  `minix_fs_split_path()`; it used to be truncated silently, so creating
  `abcdefghijklmno` wrote an entry named `abcdefghijklmn` and then reported
  `ENOENT` for the name the caller asked for, leaving a wrongly named file
  behind.
- Callers propagate the `split_path` return value instead of flattening it to
  `-EINVAL`, so the distinction reaches userspace.

Symptom before the fix: `du` walking the tree printed
`/usr/share/ash-completion<garbage>: Invalid argument`, because that name is
exactly 14 characters. Regression coverage lives in `smoke-session-walk`, which
round-trips 13-, 14- and 15-character names through create, `readdir` and
`stat`.

## Strengths

- Clear separation between VFS policy and backend implementation.
- Configurable root/backend composition via Kconfig and Makefile wiring.
- Good observability through pseudo-filesystem endpoints.
- Block layer spans ATA + AHCI.

## Weak Points

- Backend parity is still evolving for advanced Unix semantics.
- **NVMe** and richer FS features remain Future — see [`BACKLOG_REMAINING.md`](BACKLOG_REMAINING.md).
- Some metadata and edge-case behavior remains hobby-kernel grade.
- Heavy runtime correctness depends on broad integration testing.
- MINIX caps components at 14 bytes, so longer names cannot be created at all
  rather than being stored in a longer-name format.
