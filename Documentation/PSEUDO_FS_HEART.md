# IR0 — Pseudo-FS, `/heart`, and fd_table lifecycle

> **Last verified:** 2026-07-10  
> **Source of truth:** `fs/pseudo_fs_registry.c`, `fs/heartfs.c`, `fs/procfs.c`,  
> `fs/open_sys.c`, `Documentation/releases/IR0_SYSCALL_PSEUDOFS_MAP.md`,  
> `make kernel-tests`, `make ctr`

## Architecture

```text
open/stat/getdents
  → VFS path walk (fs/vfs_namei.c): every mount has a root dentry
      → /proc|/sys|/heart  → named inodes (simple_name_iops) → pseudo_fs_registry
      → /dev               → devtmpfs (tmpfs); device nodes open devfs by st_rdev
      → else               → VFS backends (MINIX/tmpfs/ext2/FAT16/…)
```

A `/proc`/`/sys`/`/heart` open is an ordinary VFS open (`vfs_file`, I/O by
name). Userspace never receives global virtual fds (`1001`/`1150`/
`PSEUDO_FS_*_FD_BASE`). The `is_pseudo` binds of ARCH-3 below are gone (stage D,
`Documentation/ai_driven_dev/vfs-inodes.md`).

## `/heart` (IR0-only facade)

| Path | Behavior |
|------|----------|
| `/heart/README` | Static identity text |
| `/heart/MANIFESTO` | Brief “what is IR0” for guests |
| `/heart/proc/…` | Alias → same ops/ctx as `/proc/…` |
| `/heart/sys/…` | Alias → same ops/ctx as `/sys/…` |
| `/heart/kernel/{version,build,features}` | IR0 metadata |
| `/heart/src/…` | Build-time embedded sources (`scripts/gen_heart_src_blob.py`) |

`/heart` does **not** replace `/proc` or `/sys`. No `heart_syscalls.c`; no new
`FD_*_BASE` for heart.

**Gate:** `make IR0_LEGACY_SMOKE=1 smoke-heart` → tags `HEART_OK`, mirrors, `HEART_SRC_OK`, `HEART_DUP_OK`.

## ARCH-3 (2026-07-10) — legacy `/proc` virtual fds removed

| Before | After |
|--------|-------|
| `proc_open` → `1001`/`1010`/`1150`/`1151` | `pseudo_bind_file_fd` / `pseudo_bind_dir_fd` |
| `proc_getdents(1150)` | `proc_readdir(path)` via `ir0_getdents_path_routed` |
| I/O branches on `FD_PROC_BASE` | `is_pseudo` on `fd_table` |
| Legacy `FD_SYS_BASE` / `FD_DEV_BASE` I/O | **Removed** — `/sys` via `is_pseudo`; `/dev` via `is_devfs` only |

## Syscall module policy

Owner syscall files only (`fs/<x>_sys.c`, `mm/`, `net/`, `kernel/<owner>/`) (fs / process / mm / io / net / time /
dispatch). **Forbidden:** one `.c` per syscall. See
`~/.cursor/rules/kernel-linux/ir0-syscall-anti-fragmentation.mdc` and
[`IR0_SYSCALL_PSEUDOFS_MAP.md`](releases/IR0_SYSCALL_PSEUDOFS_MAP.md).

## Related gates

```bash
make agent-fast
make kernel-tests
```
