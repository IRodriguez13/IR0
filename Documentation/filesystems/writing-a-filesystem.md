# Writing a filesystem

A filesystem gives the VFS one `struct file_system_type` and three tables of
operations. The VFS never names a filesystem, and a filesystem never knows
where it is mounted, who calls it or that the others exist.

`fs/simplefs/` is the smallest one that writes: read it next to this page. The
contract of each operation is the comment on it in `includes/ir0/vfs_backend.h`;
this page does not repeat it.

## Steps

1. Create `fs/<name>/` with the files below.
2. Add `scripts/make/fs/<name>.mk`: its objects in `fs-obj-$(CONFIG_...)` and
   its type in `fs-type-$(CONFIG_...)`, as `simplefs.mk` does. Add `<name>` to
   `FILESYSTEMS` in `scripts/make/fs.mk`. Nothing else registers it.
3. Add `ENABLE_FS_<NAME>` to `setup/Kconfig` and the default configurations.
4. Add conformance cases (see [Tests](#tests)).

## Files

Only those it needs, with these names and one responsibility each:

| File | Holds |
|------|-------|
| `super.c` | `fill_super`, `kill_sb`, options, `statfs`, the device, the type |
| `balloc.c` | free blocks and free inodes |
| `inode.c` | an inode on disk and in memory, `stat`, `setattr`, `evict_inode` |
| `namei.c` | `lookup` and every operation that makes, moves or removes a name |
| `dir.c` | the entries of a directory: find, add, remove, `readdir` |
| `file.c` | contents: `read`, `write`, `truncate`, the map from offset to block |
| `xattr.c` | extended attributes and ACLs |

What they share is in one header of the directory. No file outside it
includes that header.

## Mounting

```c
static int foofs_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	struct foofs_sb *fs = kcalloc(1, sizeof(*fs));

	if (!fs)
		return -ENOMEM;
	sb->s_fs_info = fs;		/* kill_sb frees it, on error too */
	sb->s_root_ino = FOOFS_ROOT_INO;
	return foofs_read_super(fs, fc->source, fc->options);
}

static void foofs_kill_sb(struct super_block *sb)
{
	kfree(sb->s_fs_info);		/* NULL when fill_super got nowhere */
}

static const struct super_operations foofs_super_ops = {
	.evict_inode = foofs_evict_inode,
	.statfs = foofs_statfs,
};

struct file_system_type foofs_fs_type = {
	.name = "foofs",
	.fs_flags = FS_REQUIRES_DEV,
	.s_op = &foofs_super_ops,
	.i_op = &foofs_inode_ops,
	.io_op = &foofs_io_ops,
	.fill_super = foofs_fill_super,
	.kill_sb = foofs_kill_sb,
};
```

- The three tables are always there, even if one is empty. An operation may be
  left out: the comment on it says what the caller gets.
- State of a mount goes in `s_fs_info`, never in a global: the same type can be
  mounted many times.
- An option that is not known is `-EINVAL`.

## Inodes

- An inode number names one file of one mount, for as long as the file exists.
  All the names of a hard link have the same one.
- `lookup` gives the number and the attributes; the VFS makes the
  `struct inode`, caches it and counts who holds it. Only a filesystem that
  must keep something for each open inode has `open_inode` and `free_inode`.
- `unlink` of the last name of a file that somebody has open must not free it:
  call `inode_orphan()`, and free the blocks in `evict_inode`.
- The VFS has already checked permissions, read-only mounts, that a new name is
  free and that the arguments make sense. Do not check them again, but do check
  what comes from the disk: a number, a length or a name there can be anything.

## Generated files

A filesystem whose files the kernel makes up (proc, sysfs, cgroup) names them
by path with the helpers of `<ir0/libfs.h>`: `simple_name_lookup`,
`simple_name_open_inode`, `simple_name_release`.

## What it may use

- Disk: `<ir0/blockdev.h>` through the buffer cache, `<ir0/buffer.h>`.
- Memory: `kmalloc()` for structures; `mm_alloc_frame(GFP_NOFS)` for pages, so
  that reclaim does not come back into a filesystem.
- Locks: set `own_locks` in the inode operations and in the I/O operations. The
  VFS then holds only the `i_data_sem` of the directory whose names change, or
  of the file whose data does, so give what several files share a lock of its
  own: free space, link counts, an index in memory. Two calls can be about the
  same file under two names. Without `own_locks` there is one
  call at a time on the whole filesystem: right to start with, slow after. `smp_link_storm`,
  `smp_tree_storm` and `smp_fs_scale` are the cases to pass.
- Not syscalls, `copy_to_user()`, the current process, nor another filesystem.
  `make arch-guard` fails on a reference to another one.

## Tests

- Conformance, on Linux first and then on IR0: see
  [conformance.md](../conformance.md). The `fs_*` cases take most of the
  contract; a new filesystem adds those of what is its own.
- A filesystem with a disk format also gets a host test that mounts an image
  made by the tools of Linux and has `fsck` check what it wrote, as
  `tests/host/test_ext2_driver.py` does.
