# VFS inodes and dentries

> **Status:** stages A to D done (inodes, super_block, dentry cache,
> namei over dentries, special files, devtmpfs and named inodes for the
> pseudo filesystems); stage E, one contract, in progress
> **Linux model:** `fs/inode.c` (`iget_locked`, `iput`, `evict`),
> `fs/dcache.c`, `fs/namei.c`, `mm/filemap.c` (`address_space`)

The IR0 VFS was keyed by path: an open file kept a path string and every
read went back through the name. A name is not a file, so a file that lost
its name (unlink, rename over it) lost its data for every open fd, hard
links had one page cache per name, and special files lived in side tables
keyed by path. This note fixes the object model and the order in which the
VFS moves to it.

## Object model

| Object | Owner of | Identity | Lifetime |
|--------|----------|----------|----------|
| `struct inode` | one file of one filesystem | (`i_fs`, `i_ino`) | `i_count` references; evicted at the last `iput` |
| `struct dentry` | one name in one directory | (`d_parent`, `d_name`) | `d_count` references; negative dentries may be dropped any time |
| `struct vfs_file` | one open-file description | pointer | `ref_count`; holds one inode reference |
| page cache (`struct filemap`) | the pages of one inode | the inode | holds one inode reference while it exists |

- `i_sb` is the mount's `struct super_block` (bind mounts share it);
  `s_fs_info` is the backend's state for that mount, set by
  `file_system_type.fill_super`. A super_block with any cached inode is busy:
  umount fails with `EBUSY`, as in Linux.
- The backend stays authoritative for metadata (`mode`, `nlink`, `uid`,
  `gid`, `size`, times): `struct inode` caches only what cannot change
  (`i_ino`, the file type). Caching the rest is a later optimization, not a
  correctness need.
- A backend that can address its files by number fills
  the tables of `<ir0/vfs_backend.h>` (`inode_operations`: `lookup`, `stat`, `read`,
  `write`, `truncate`, `evict`). `lookup(dir, name)` resolves one name
  in a directory inode (Linux `inode_operations.lookup`); `stat` works on
  directories and mount roots too.
- `struct dentry` (`<ir0/dcache.h>`, `fs/dcache.c`) is one name: parent,
  name, inode or NULL (negative), `d_count`. A child holds its parent, a
  positive dentry its inode, and the hash holds every hashed dentry.

## Reference and lifetime rules

1. `iget(fs, ino)` returns the cached inode with one more reference, or a
   new one. `iput()` drops a reference.
2. A looked-up name is a referenced dentry, which holds its inode, so no
   unlink frees the file between the walk of `vfs_open()` and its `ihold()`.
3. Unlink and rename-over drop a name. When the backend's link count
   reaches 0 it calls `inode_orphan(fs, ino)`: if the VFS holds the inode,
   the inode is marked orphan and the backend keeps its blocks; otherwise
   the backend frees them at once, as before.
4. The last `iput()` of an orphan calls `s_op->evict_inode(ino)`, which frees
   the on-disk inode and its blocks (Linux `evict()` with `i_nlink == 0`). No orphan list is written to disk: a
   crash with an open unlinked file leaks the inode until fsck, as on
   ext2 without the orphan feature.
5. The page cache of an inode holds a reference, so a mapped file outlives
   its last name and its last close; reclaim of an unmapped cache drops it.

## Path walk (`fs/vfs_namei.c`)

`filename_lookup(dir, name, flags, &path)` resolves a name component by
component (Linux `link_path_walk()`). Its whole state is the mount and the
dentry it is at; there is no name to go stale. It takes the lock of a directory
only for a name that is not cached:

- it begins at `dir`, a `struct path`: the open directory of an `*at()` call,
  whatever that is called by now; `TASK_PATH` for a name of the calling task
  (its root for `/name`, else its cwd); `NULL` for the kernel's own absolute
  names, in the root of the namespace;

- a name comes from the dentry cache, else from `i_op->lookup` and is
  cached, positive or negative; at most `DCACHE_MAX` hashed dentries
  stay, the least recently used unused one goes first;
- `..` is the parent dentry, and in a mount root the parent of the mount
  point (`path_dotdot()`); a mount point continues in the
  mount's root dentry (`vfs_mount.mnt_root`; a bind mount shows the
  source's dentry: one tree per super_block);
- a symlink in the middle, or last with `LOOKUP_FOLLOW`, is followed
  from the directory holding it, `VFS_MAXSYMLINKS` (40) per walk, then
  `ELOOP`; an absolute target starts at the process root (chroot), and
  `..` of the process root is the root (Linux `nd_jump_root()`,
  `follow_dotdot()`);
- `LOOKUP_PERM` checks search permission on every directory entered,
  symlink targets included (Q3, `may_lookup()`).

Coherence: every create, mkdir, link, symlink, unlink, rmdir and rename
drops the cached name and the names below it (`vfs_dcache_invalidate()`
in `vfs_make()`, `vfs_drop()`, `vfs_move()` and `vfs_link_inode()`); umount prunes the super_block's names
before its busy check (the mount root holds one inode). A filesystem
that can change behind the VFS (9p, `FS_NO_DCACHE`) keeps no dentry
beyond the walk. The operations on names resolve the directory with the
walk and hand the backend its inode and one name. System calls get both with
`user_name_get()`, or the file itself with `user_path_at()`. A global name is
made on request with `d_absolute_path()`, to be shown.

Every mount has a root dentry: the walk enters every filesystem.
proc, sysfs, cgroup, mqueue and heart number no files: their inodes keep
the backend path (`simple_name_*()`, `fs/libfs.c`) and their `stat` reports
`st_ino` 0, so `iget()` makes a fresh, uncached inode per lookup (Linux
`new_inode()` for proc's pid entries), numbered by a hash of the path.
They are `FS_NO_DCACHE`. `/proc/self` is an ordinary symlink to the walk.
`/proc/<pid>/fd/<n>`, `exe`, `cwd`, `root` and `ns/*` are magic links: their
`i_op->jump_link()` gives the place or the open file itself (Linux
`nd_jump_link()`), and the text of the link is only to be read.

A relative name is walked from the current directory or the one of a dirfd, as
given: `..` is the parent of the directory the walk reached, never a lexical
cut of the name. An open(2) walks once: `vfs_open()` finds the file, and one
that opens its own way (a device, a FIFO, what a magic link led to) comes back
in `struct vfs_special`.

`openat2(2)` gives the walk `LOOKUP_NO_SYMLINKS`, `LOOKUP_NO_XDEV`,
`LOOKUP_BENEATH` and so on for its `RESOLVE_*`. A scoped walk has the directory
it begins at as `nd->root`, where `..` stops. A rename can take the directory
the walk is in out of the scope, so a `..` in one is `-EAGAIN` if
`dcache_seq` or `mount_seq` moved since the walk began.

## Walk without references

`vfs_path_walk()` first goes as an RCU reader (`LOOKUP_RCU`, Linux rcu-walk):
no lock, no count written. It is valid while neither `dcache_seq` (a rename)
nor `mount_seq` (a mount, an umount) moves. `nd_end()` takes the references of
what it ends in and then looks at both; `nd_unlazy()` takes those of the
directories it stands in, to go on where something may sleep: a name that is
not cached, a link, a permission to ask for. Either says `-ECHILD` when
something moved, and the walk starts again with references.

- Dentries, inodes, mounts and super_blocks are freed after a grace period, so
  a reader may look at one that is gone: its fixed fields are still true.
- `inode_search_all()`: anyone may search that directory. Known only for a
  filesystem with `own_locks`, and forgotten by `inode_setattr()` and
  `inode_setxattr()`. A filesystem that changes a mode by another way must not
  have `own_locks`, or must say so there.
- In a reader nothing sleeps: `schedule()` panics.

## Locking (SMP-ready, one owner per structure)

| Structure | Guard |
|-----------|-------|
| inode hash, `i_state` | `icache_lock` (spinlock, IRQ-safe, never held across I/O) |
| `i_count` | atomic; the last reference goes under `icache_lock`, so what the hash holds has one |
| data and size of a file | its `i_data_sem`: shared to read, exclusive to change |
| names of a directory | its `i_data_sem`: shared for `lookup` and `readdir`, exclusive to make, remove or move one |
| attributes, and the check before their change | `i_mutex` (`inode_lock()`) |
| what the files of a filesystem share | the filesystem's own locks, or `super_block.s_ops_lock` around each call without `own_locks` |
| read-only or writable | `mnt_want_write()` counts writers in the mount and the superblock; a remount holds them off |
| dentry hash, LRU, `d_flags`, names | `dcache_lock` to change them (spinlock, IRQ-safe, never held across backend calls, `iput()` or `kmalloc()`); RCU and `dcache_seq` to read them |
| `d_count` | atomic; from RCU only `dget_rcu()`, which refuses a count of zero |
| mount tables | `mount_lock` or RCU and `mount_seq` to read; a change has `namespace_lock()`, and `mount_write_lock()` for the change itself |
| root and current directory of a task | `fs_struct_lock`; the task itself reads them with RCU and `fs_struct.seq` |
| pages of a mapped file, list of the caches | `filemap_lock`; I/O without it, with the `i_data_sem` of the file |
| making and dropping the cache of a file | its `i_map_mutex` |
| `inode->i_pipe`, pipe end counts | `pipe_lock` (spinlock; `ihold`/`iput` outside it) |

Order: `namespace_lock()`, `i_mutex` of a file, `mmap_lock`, `i_map_mutex`,
`s_ops_lock`, `i_data_sem` (a directory before those below it), the
filesystem's own, then `icache_lock`,
`dcache_lock` or `filemap_lock`; the spinlocks are never nested. A rename
between two directories takes `s_vfs_rename_mutex` first, then the ancestor
before the other. With a directory locked nothing takes `namespace_lock()`,
drops the last reference to an inode or a mount, or tells inotify: that waits
for the unlock (`vfs_name_unlock()`). What a detached mount leaves is freed by
`vfs_reap_later()`, which never waits: if the namespace is locked, its owner
does it. `evict` runs with no directory locked. The new
globals are rows of `tests/tools/smp_entry_gate/global_state.tsv` (SMP-0).

## Migration

- **A (inodes, done):** `struct inode` and the inode cache; an open file
  pins its inode; MINIX and tmpfs address files by inode and keep orphans
  until the last close; the page cache belongs to the inode, so hard links
  share it. Proof: `fs_unlink_open_file`, `fs_rename_over_open_file`,
  `fs_link_shared_mapping`, `fs_tmpfs_inode_lifetime`. tmpfs numbers its
  inodes uniquely across mounts; backends without `iops` keep a
  path-named inode (it follows renames) until they gain inode operations.
- **B (dentries):** `struct super_block` per mount (done; umount of a
  busy filesystem is `EBUSY`); ext2 and simplefs get `iops` (done).
  FAT16 and 9p keep per-file backend state in `i_private`
  (`s_op->open_inode`/`free_inode`): vfat the place of its entry and
  its clusters (st_ino is the slot, or a spare number when a file that moved
  has it), 9p a fid (st_ino is the folded qid.path). The
  path-named inode is gone (done): a pseudo-filesystem file has no inode
  until stage D. Every inode filesystem has `lookup`, the dentry cache
  exists and namei walks dentries (done). Proof: conformance
  `fs_rename_cached_names`, `fs_negative_name_created` (green/green),
  `fs_dotdot_mount_point`, `fs_symlink_search_permission`,
  `fs_symlink_loop_limit` (red/green, checked on Linux). Left: backend
  path operations take (dentry, name) instead of strings, and 9p/FAT16
  per-file state comes from the parent in `lookup` instead of
  `open_inode(path)`.
- **C (special files, done):** symlinks, FIFOs, sockets and device nodes
  are inodes made by `symlink`/`mknod`/`mkfifo`/`bind` through
  `inode_operations.symlink` and `mknod` on the filesystems that store
  them: ext2 (fast and slow symlinks; device numbers in `i_block`),
  MINIX v1 (device number in `i_zone[0]`, 16 bits) and tmpfs. Without
  the operation the call is `EPERM` (FAT16, simplefs, 9p, heartfs, the
  pseudo filesystems), as in Linux `vfs_mknod()`/`vfs_symlink()`.
  `open` of a FIFO inode gets an end of `inode->i_pipe` (made at the
  first open, freed with the last close, Linux `fifo_open()` with
  `r/w_counter`); of a device node the devfs node owning its `st_rdev`
  (`ENXIO` when none); of a socket `ENXIO`. A bound AF_UNIX socket holds
  its inode, and `connect` finds the socket by the inode the path names
  (`unix_find_bsd()`). MINIX and tmpfs rename directories. The `named_*`
  tables are gone. Proof: conformance `fs_fifo_ext2`, `fs_fifo_tmpfs`,
  `fs_socket_rename_connect`, `fs_mknod_chr_ext2`,
  `fs_symlink_ext2_remount`, `fs_symlink_chroot_absolute`,
  `fs_rename_dir`, `fs_rename_dir_tmpfs`, `fs_fat_mknod_eperm` (red/green,
  checked on Linux; `e2fsck -fn` of the ext2 scratch clean). Left: backend
  path operations take (dir, name) instead of strings; FAT16 and 9p take
  their per-file state from the parent in `lookup` instead of
  `open_inode(path)`; ext2 directory rename; 9p `mknod` (Tmknod).
- **D (pseudo filesystems, done):** `/dev` is devtmpfs, a tmpfs type
  (`devtmpfs_fs_type`) mounted at boot by `devtmpfs_mount()`
  (`fs/devfs.c`) and filled with one root-owned character node per
  registered devfs device, numbered with its Linux `dev_t` (local-use
  majors 240-254 when it has none). Registering and unregistering a
  device adds and removes its node (`vfs_kern_mknod()`,
  `vfs_kern_unlink()`, Linux `init_mknod()`); opening one is the stage C
  special-inode path. FIFOs, sockets (`/dev/log`) and symlinks in `/dev`
  are plain tmpfs; `/dev/fd` and `/dev/std{in,out,err}` are links to
  `/proc/self/fd`, whose `<n>` is a magic link: `open()` reaches the
  open file (a new end of the same pipe, the same device, `ENXIO` for a
  socket). A tmpfs on `/dev/shm` holds POSIX shm, which is
  open/unlink there. proc, sysfs and heart have named inodes (see the
  walk). `fs/path_routed.c`, the shm prefix route, `pseudo_bind_dir_fd`,
  `sysfs_alias_*`, `is_pseudo` and the lexical `..` are gone; ext2
  renames directories. Proof: conformance `fs_proc_self_walk`,
  `fs_pseudo_namei`, `fs_dev_log_socket`, `fs_dev_fifo_symlink`,
  `fs_dev_mknod_driver`, `fs_shm_tmpfs`, `fs_proc_dotdot`,
  `fs_rename_dir_ext2` (red/green, checked on Linux); `/proc` and `/sys`
  trees identical but for `/proc/mounts` (the real devtmpfs and
  `/dev/shm` mounts, proc listed once) and `/proc/filesystems`
  (`devtmpfs`). Left: backend path operations take (dir, name); FAT16 and
  9p per-file state from lookup; 9p `mknod`; a second
  devtmpfs mount elsewhere is an empty tmpfs; disks stay character
  nodes.

- **E (one contract, maintainer 2026-12-28):** the operations are those of
  Linux and every filesystem fills the same tables.
  1. *Done:* names and attributes only through inode operations
     (`setattr` with the times, xattrs, `link`, `rename`, swap map). The
     path versions are gone from ext2, MINIX, tmpfs, simplefs, FAT16 and
     9p.
  2. *Done:* the files the kernel generates (proc, sysfs, cgroup, mqueue,
     heart) are inodes too, on the helpers of `<ir0/libfs.h>`: an inode for
     each lookup, numbered by its name. `open`, `poll` and `read_done` are
     hooks of the inode; the VFS core no longer asks for sysfs or for the
     mount tables by path.
  3. *Done:* a filesystem does not know where it is mounted.
     `fill_super(sb, fc)` reads it from `fc->source` into `sb->s_fs_info`
     and says the number of its root, `kill_sb(sb)` lets it go; `mount`,
     `umount`, `parse_options`, every table of mounts by path and
     the `stat` by path are gone. `open_inode` gets the directory inode and the
     name. A mount has no names either: it hangs from a dentry of the mount
     it is on (`mnt_parent`, `mnt_mountpoint`), as in Linux, so it follows
     when a directory above it is renamed. `/proc/<pid>/mountinfo` makes the
     names when it is read. `d_mounted` of a dentry says whether a walk has
     to look for a mount at all. The mountpoint has to exist: the boot makes
     `/proc`, `/heart` and `/sys` if the root has none and can be written.
  4. *Done:* the tables have the names of Linux. A `file_system_type`
     gives `super_operations` (statfs, remount, the life of an inode),
     `inode_operations` (names and attributes) and `inode_io_operations`
     (contents), none NULL; a mount copies them to its `super_block`.
     The contract of each call is its comment in `<ir0/vfs_backend.h>`.
  5. *Done:* every filesystem has the same files, those it needs, one
     responsibility each: `super.c`, `balloc.c`, `inode.c`, `namei.c`,
     `dir.c`, `file.c`, `xattr.c`.
  6. *Done:* [writing-a-filesystem.md](../filesystems/writing-a-filesystem.md)
     is the guide: the steps, the files and the contract.

Each step builds on both ISAs and keeps fs-abi, mm-abi and conformance
green; a behaviour change carries a red/green conformance case checked on
Linux.
