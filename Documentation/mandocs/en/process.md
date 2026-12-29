# IR0 Process Model

| Field | Value |
|-------|-------|
| Version | 0.1 |
| IR0 phase | T1 |
| Status | stable |
| Depends on | scheduler, memory, syscalls, elf_loader |
| Man page | IR0-process (section 7) |
| Primary sources | `kernel/process/*.c`, `includes/ir0/process.h`, `fs/exec.c`, `fs/binfmt_elf.c`, `kernel/process/credentials.c` |

## 1. Overview

A **process** wraps a schedulable `task_t`, isolated user page tables (except idle),
fd table, credentials, cwd, signal state, and mmap list. Creation paths include
**spawn** (fresh address space), **fork** (full memory copy), and **exec**
(replace image). POSIX musl userspace depends on fork/execve and wait4.

## 2. Internal architecture

**`process_t` highlights:**

```text
  task_t task          (offset 0 — ASM contract)
  page_directory, owns_page_directory
  fd_table[64]
  cwd[256], comm[16]
  uid/gid/euid/egid/umask
  mmap_list
  signal_pending, signal_handlers[], signal_mask
  syscall_frame (pt_regs of the current syscall)
  state: READY | RUNNING | BLOCKED | ZOMBIE
```

| API | File | Use |
|-----|------|-----|
| `spawn_user` | `process/create.c` + elf_loader | New ELF process |
| `fork` | `process/fork.c` | POSIX fork |
| `process_exec_close_cloexec` | `fs/exec.c` | CLOEXEC on execve |
| `process_exit` / `process_destroy` | `process/exit.c` | zombie then reap teardown |
| `process_wait` / reap | `process/wait.c` | wait4 / reparent |
| `process_release_fds` | `process/fdtable.c` | FD lifecycle |
| MM helpers | `process/mm.c` | unmap / PML4 |
| default-fatal signals | `kernel/signals/default_action.c` | SIGTERM/SIGKILL → exit |
| `exec_replace_current` | elf_loader.c | execve in-place |
| `kexecve` | elf_loader.c | Kernel-initiated load |

### Teardown ownership

| Phase | Owner | Releases |
|-------|-------|----------|
| `process_exit` | dying task | FDs; reparent; mark zombie — **not** PML4/stack/`process_t` |
| `process_destroy` | reaper | FDs (idempotent), user pages, page tables, mmap_list, kstack, PML4 |
| after destroy | reaper | `kfree(process_t)` via `process_reap_zombie_child` |

### ptrace

`kernel/process/ptrace.c` (Linux `kernel/ptrace.c`). A traced task has a
`struct ptrace_state` (`includes/ir0/ptrace.h`) naming its tracer's tgid.

| Stop | Where | Status a tracer's wait gets |
|------|-------|-----------------------------|
| signal delivery | `get_signal()` takes each signal first; the tracer's resume signal is queued again | `sig << 8 \| 0x7f` |
| syscall entry / exit (`PTRACE_SYSCALL`) | `syscall_dispatch()` / `exit_to_user_mode()`; number and arguments are read again after the entry stop | `SIGTRAP` (`\| 0x80` with `PTRACE_O_TRACESYSGOOD`) |
| exec | `exec_enter()` (`fs/exec.c`) after a successful execve | `PTRACE_EVENT_EXEC` with `PTRACE_O_TRACEEXEC`, else `SIGTRAP` |
| fork / vfork / clone | `exit_to_user_mode()`; vfork in `vfork_process()`, then `PTRACE_EVENT_VFORK_DONE` | `PTRACE_EVENT_FORK`/`VFORK`/`CLONE` with `PTRACE_O_TRACEFORK`/`VFORK`/`CLONE`; message: the child's pid |
| new traced child | `ret_from_fork_to_user()`, before its first instruction | `SIGSTOP`; `PTRACE_EVENT_STOP` when seized |

wait matches a tracee as a child of its tracer and reports its stops
without `WUNTRACED`. Registers come from the task's syscall frame
(`PTRACE_GETREGSET` `NT_PRSTATUS`, x86 `PTRACE_GETREGS`); memory goes
through `access_process_vm()` with `FOLL_FORCE`: pages are faulted in as
the tracee would, and a write to read-only code or data goes to a private
copy (breakpoints). A child is traced too when its
parent's tracer follows its kind (exit signal `SIGCHLD`: fork; another:
clone) or `CLONE_PTRACE` asks; `CLONE_UNTRACED` stops it. Not yet:
`PTRACE_SINGLESTEP`, FP regsets, `PTRACE_INTERRUPT`/`LISTEN` and the
tracer's wait on a non-child that exits.

### Namespaces

`kernel/nsproxy/nsproxy.c` (Linux `kernel/nsproxy.c`): each task points
at a refcounted `struct nsproxy` (`includes/ir0/nsproxy.h`) holding one
namespace of each kind; tasks in the same namespaces share it.
`clone(2)`, `clone3(2)` and `unshare(2)` make new ones with
`CLONE_NEWUTS`, `CLONE_NEWIPC`, `CLONE_NEWNS`, `CLONE_NEWPID` and
`CLONE_NEWNET`; every one needs `CAP_SYS_ADMIN` over the user namespace of the caller.

| Kind | Where | What is per namespace |
|------|-------|-----------------------|
| UTS | `kernel/sys/utsname.c` | nodename, domainname |
| IPC | `ipc/namespace.c`, `ipc/mqueue.c` | the System V message queues, semaphore sets and shared memory segments (an attached segment keeps its namespace); the POSIX message queues and the `/proc/sys/fs/mqueue` limits, shown by an `mqueue` mount of the namespace |
| mount | `fs/vfs_mount.c`, `fs/pnode.c` | the mount table, `/proc/<pid>/mounts`, `mountinfo`; mounts and umounts propagate between peers and to slaves |
| pid | `kernel/process/pid_namespace.c` | the numbers: `task.pid` is the initial one, `pid_nrs[]` those of the levels below; the caller's numbers go in and out of every syscall; `si_pid` is the sender's own number, 0 for a receiver that does not see it; `/proc` shows its mounter's |
| network | `net/net_namespace.c`, `net/netns.rs` | devices (lo starts down), addresses, routes, neighbours, ports and sockets, abstract `AF_UNIX` names, netlink port ids and events, `/proc/<pid>/net`; `/sys/class/net` shows its mounter's |

The first task of a pid namespace is its pid 1: orphans go to it (a
subreaper above the namespace takes none), it drops signals it has no
handler for unless it blocks them (but `SIGKILL`/`SIGSTOP` from an
ancestor namespace), and when it exits `zap_pid_ns_processes()` kills
and reaps the rest. `/proc/<pid>/ns/{ipc,mnt,net,pid,pid_for_children,uts}`
read as `<kind>:[inum]`; opened or followed by `stat(2)`, they are nsfs
files (`fs/nsfs.c`) that `setns(2)` joins; a pidfd and a set of
`CLONE_NEW*` kinds joins those of its task at once. `mount --bind` of one
on a file, as `ip netns add` does, keeps the namespace with no task in it;
a mount namespace cannot be bound in itself or in a newer one.

A socket keeps the network namespace it was made in, wherever its owner
goes. The last task, socket, connection or nsfs file of one leaves it to
the `net_rx` thread, which returns its hardware devices to the initial
namespace and frees it.

A pidfd (`kernel/process/pidfd.c`: `pidfd_open(2)`, `CLONE_PIDFD`) holds
its task: it polls readable once the task exited and hung up once it was
reaped, `waitid(P_PIDFD)` waits for it, `pidfd_send_signal(2)` and
`pidfd_getfd(2)` reach it, and its fdinfo shows `Pid:` and `NSpid:`.

A mount or umount on a directory of a shared mount happens on its peers
in every namespace and on its slaves (Linux `propagate_mnt()`,
`propagate_umount()`); `mount(2)` takes `MS_BIND` and `MS_REC`, which
leaves out unbindable mounts. Peers share a filesystem: the same backend
path is the same place under each. The tables hold paths, so where the
place is taken or covered by a mount below the peer no copy is made.

A user namespace (`CLONE_NEWUSER`, `kernel/nsproxy/user_namespace.c`, the
maps in `idmap.rs`) needs no capability to make. The kernel keeps ids of the
initial namespace only; `make_kuid()` and `from_kuid_munged()` translate where
one meets a program, by `/proc/<pid>/uid_map` and `gid_map`. A task has every
capability in the namespace it makes and none outside:

- `capable()` asks over the initial namespace, so a check is closed to the
  others until it is changed to `ns_capable()` with the namespace of the
  object: the task, the UTS, IPC, net, pid or mount namespace.
- Over a file a capability counts when its user and its group both have an id
  in the namespace (`capable_wrt_inode()`).
- Mounts: tmpfs, proc, sysfs and mqueue. What a less privileged mount
  namespace is given cannot be unmounted, moved or made writable there, and
  it sends nothing back (`fs/mnt_userns.c`).
- A map is judged by who opened the file as well as by who writes it
  (`struct ns_cred`, Linux `file->f_cred`).

Differences from Linux: `/proc/sys/user/max_user_namespaces` counts those of
the whole system, not of each user; the other kinds and the mounts have no
limit; `devpts` is mounted only by the initial namespace; a map applies to the
namespace the task is in when it is written, not when the file was opened; no
`NS_GET_USERNS` nor `NS_GET_PARENT`.

Not yet: `CLONE_NEWCGROUP`, `CLONE_NEWTIME` (`EINVAL`; it needs a
vDSO page per namespace and absolute timers in its clocks); `mq_notify`
with `SIGEV_THREAD` (`EINVAL`, it needs a netlink socket) and
`RLIMIT_MSGQUEUE`; a propagated mount does not stack or hide under
another one.

## 3. Data flow

**spawn / kexecve:**

```text
  vfs_open_exec(path), vfs_read_all() → validate ELF64
       → spawn_user → new PML4
       → elf_load_segments (map + copy under kernel CR3)
       → elf_setup_stack (argc/argv/envp)
       → sched_add → return pid
```

**fork:**

```text
  sys_fork → fork_process_create (memcpy process_t)
       → fork_child_mm_create (new PML4)
       → copy_process_memory (full copy, NO COW)
       → duplicate_fd_table (ref pipes/devfs/vfs)
       → child task.rax = 0, parent gets pid
```

**exec:**

```text
  sys_execve → exec_replace_current
       → load new ELF into current process
       → process_exec_close_cloexec()
       → on failure: exec_fail_kill()
```

## 4. Responsibilities

- Process layer owns lifecycle and fd table; scheduler owns RUNNING/READY transitions.
- ELF loader must finish mapping before re-adding to scheduler.
- Fork must duplicate mmap list and bump shared object refcounts.

## 5. Subsystem boundaries

- Do not schedule half-built user processes.
- Signal delivery interacts with saved syscall frames — arch-specific capture at entry.
- IPC pipes live in fd table via `pipe_t*` in `vfs_file` field.

## 6. Relations to other subsystems

| Neighbor | Interaction |
|----------|---------------|
| Scheduler | `sched_add/remove`, state BLOCKED on wait |
| MM | per-process PML4, mmap_list, brk bounds |
| VFS | cwd resolution, vfs_file in fd entries |
| Syscalls | fork/exec/wait/kill/signals |
| Credentials | `ir0_current_cred`, setuid syscalls |

## 7. Visual maps

```text
  fork                    exec
  parent ──► child         old image ──► new ELF
  (copy all RAM)          (same pid, new mappings)

  fd inheritance:
  spawn: fresh table (stdio 0-2 only)
  fork:  duplicate all fds + refcount shared objects
  exec:  close FD_CLOEXEC
```

Lifecycle:

```text
  spawn/fork ──► READY ──► RUNNING ──► exit ──► ZOMBIE ──► reap
                              │
                              └── block ──► BLOCKED ──► wake ──► READY
```

## 8. Important invariants

1. **No COW on fork** — full memory copy (documented in source).
2. `MAX_FDS_PER_PROCESS = 64`.
3. Idle process shares kernel CR3 (`owns_page_directory = 0`).
4. Child returns 0 from fork via `task.rax`; parent gets child pid.
5. CLOEXEC honored on exec via `process_exec_close_cloexec`.
6. **`wait4(pid, NULL, …)`** — parent may omit status pointer; kernel still blocks and resumes correctly.
7. **Blocking `wait4` (options=0)** — sleeps in `process_wait()` on its own kernel stack; a caught signal ends it with `-ERESTARTSYS`.

## 9. Debugging tips

- wait4 on zombie: ensure parent reaps or init adopts orphans.
- Segfault after exec: check PT_LOAD mapping and stack setup.
- musl init: `make build-init-musl`, then `make load-init`.

## 10. Future roadmap

- Copy-on-write fork — **not implemented**.
- Full job control / process groups — **not implemented**.
- futex robust list — syscall registered; depth limited.
- Thread clone (`CLONE_VM`) parity — partial `sys_clone`.
- Signal delivery to blocked syscalls — frame save path exists; completeness evolving.

Legacy: `Documentation/PROCESSES.md`.
