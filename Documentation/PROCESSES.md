# IR0 Process Model

> **Last verified:** 2026-11-20
> **Source of truth:** `kernel/process/exit.c`, `kernel/process/wait.c`,
> `kernel/process/syscalls.c`, `kernel/signals/signals.c`,
> `kernel/signals/syscalls.c`, `kernel/process/domains.c`,
> `includes/ir0/files_struct.h`,
> [`uaccess.md`](uaccess.md),
> [`releases/PROCESS_LIFECYCLE_SPEC.md`](releases/PROCESS_LIFECYCLE_SPEC.md)

IR0 process handling centers on practical lifecycle management plus incremental
Unix credential semantics.

## Core Areas

- Lifecycle split under `kernel/process/` (`exit.c`, `wait.c`, fork/create, …).
- Syscall integration in `kernel/process/syscalls.c` (and related).
- Scheduler handoff through scheduler API.
- Signal and wait/reap paths integrated with process state transitions.

## Process Data Highlights

- PID/PPID and process list linkage.
- Address-space and task/context metadata.
- File descriptor table and working directory. The table has 64
  slots and `expand_files()` doubles it, up to `RLIMIT_NOFILE` (1024, and 4096
  at most for who may not raise it) and `/proc/sys/fs/nr_open` (1048576).
  `get_unused_fd_flags()` reserves the lowest free descriptor and
  `fd_install()` gives it its file. `fget()` takes no lock: the table and the
  open files are freed after an RCU grace period. A system call uses
  `fdget()`, which takes no reference when no other task shares the table.
  Past `/proc/sys/fs/file-max` a new file is `ENFILE`, but for
  `CAP_SYS_ADMIN`.
- Credentials: `uid/gid/euid/egid` and `umask`.
- Pending signal state and termination metadata. The handler table is a
  `sighand_struct`. `clone(CLONE_SIGHAND)` shares it; without the flag the
  child gets a copy. Linux rejects `CLONE_SIGHAND` without `CLONE_VM`
  (`-EINVAL` in `sys_clone`). Pending signals and the blocked mask stay
  per task. Ignoring a signal drops it from every task that holds the table
  (`process_sighand_flush`). `exec` keeps `SIG_IGN` and calls
  `process_signals_unshare()` and copies the table when more than one task
  still uses it.
- The interrupted user context is not kept in the kernel. Delivery writes a
  `struct sigframe` on the user stack, and that frame carries the Linux
  `ucontext`. The handler edits the `ucontext`; `rt_sigreturn(2)` imports it
  back onto the private `sigcontext`. On arm64 the `mcontext` is the
  `sigcontext` itself (one copy). On x86-64 the private `sigcontext` and the
  936-byte Linux `ucontext` are separate.

## Signal return context

`handle_signal()` / `signals_deliver_from_irq_frame()`
(`kernel/signals/signals.c`) build the handler frame on the user stack;
`sys_sigreturn()` (`kernel/signals/syscalls.c`) copies it back and
validates it, and a frame that cannot be read or does not validate ends in
SIGSEGV. Handlers nest as in Linux: a signal that is not blocked while a
handler runs gets its own frame below the running handler's.

`signal_enter_pending` (separate field) gates syscall exit into the handler frame; see `kernel/entry/syscall_dispatch.c` and `kernel/signals/signals.c`.

Signal frame / `siginfo` setup **must** use `copy_to_user_mm`
(never CR3 + `memcpy` to the user stack). Contract and fault tags:
[`uaccess.md`](uaccess.md).

## Exit, reparent, wait

On `process_exit()` (`kernel/process/exit.c`):

`process_publish_exit_notify()` does it in one registry-lock section, so a
`wait4` on another CPU never reaps a task that still has children to settle:

1. Mark the dying task `PROCESS_ZOMBIE` until its parent `wait`s it.
2. **`process_reparent_children`**, once the last thread of the process ends:
   the nearest `PR_SET_CHILD_SUBREAPER` ancestor adopts the children, zombies
   included; otherwise init adopts the live ones and the zombies are released.
3. Notify the parent (`SIGCHLD` / wait wake), drop the lock, put the released
   tasks, then schedule away.

Edge case: without a live PID 1, orphans are detached with **`ppid = 0`**. The
exit of init itself is a panic, as on Linux. ISD/runit does not implement
userspace adoption; it relies on this kernel path.

## Current Credential Semantics

- Effective credentials are used in permission-critical checks.
- Identity syscall surface includes:
  - `getuid/geteuid/getgid/getegid`
  - `setuid/setgid`
  - `umask`
- Minimal user model exists for root/user separation workflows.

## Strengths

- Clear process lifecycle with explicit wait/reap handling.
- Orphan reparent to init matches classical Unix expectations.
- Credential fields are now actively used in policy decisions.
- Better alignment with Unix-like ownership and permission flow.

## Weak Points

- Full account/session model remains intentionally lightweight.
- Some advanced fork/exec/credential edge cases are still maturing.
- Thread-level model is not a primary focus yet.
- PID 1 must `wait` reparented zombies; runit is not a full systemd-style reaper.
