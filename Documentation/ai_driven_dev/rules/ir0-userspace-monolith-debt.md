<!-- IR0 AI dev rule: ir0-userspace-monolith-debt -->
<!-- alwaysApply: true -->
<!-- description: IR0 userspace path — monolith split targets, facade rules, no syscalls.c bloat -->

# IR0 Userspace Architecture Constraints

Apply to all fixes toward real userspace (init, musl, BusyBox, syscalls, exec, readback).

## Monolith split (debt — do not expand)

- Done (Q2): `kernel/syscalls/` and the old `kernel/syscalls.c` monolith are
  gone. Each syscall lives with its owner:
  - `fs/{open,rw,meta,dirent,path,io,epoll}_sys.c`
  - `kernel/process/syscalls.c`, `kernel/time/time_sys.c`
  - `mm/{map,mm,brk}_sys.c`, `mm/swap/swap_sys.c`
  - `net/socket_sys.c`
  - `kernel/entry/syscall_dispatch.c` (entry and dispatch only)
- **New logic**: prefer small helpers in `includes/ir0/*` or the owner's
  `<x>_sys.c`; never recreate a shared syscall directory.

## Scheduler / context switch

- Tend toward `kernel/sched/` (`core.c`, `context_switch.c`, `wait.c`, `sleep.c`).
- Arch backend only in `arch/x86_64/switch_x64.asm` + arch facade.

## Facade rule (mandatory)

Subsystems communicate via callbacks/facades, not hard cross-deps:

| Path | Facade |
|------|--------|
| open/read/write | `linux_open_flags_to_ir0` → `vfs_*` → `fs->ops` |
| mmap/brk | mm facade → arch paging |
| schedule/switch | sched core → arch context switch |
| user copy | `access_ok` + `copy_*_user`; `copy_*_user_mm` with an explicit root |

**Never** assume `active_cr3` when the target is another process (pipes, wake, cross-task copy).

## Generic fixes (current baseline)

- Linux open flags: translate in syscall/ABI layer only (`includes/ir0/open_flags.*`).
- VFS: generic create/truncate semantics; backends implement path ops only.
- MINIX/tmpfs/etc.: backend only; no Linux ABI flags.
- User copies: `copy_to_user_mm(root, …)` when the target is not the current mm.

## Oleada discipline

- No massive refactor unless user approves a split oleada.
- Continue vertical slices (e.g. cat/readback) with minimal diffs + CTR gates.
