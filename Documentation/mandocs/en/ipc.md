# IR0 IPC and Pipes

| Field | Value |
|-------|-------|
| Version | 0.1 |
| IR0 phase | T0–T1 |
| Status | stable |
| Depends on | process, syscalls, scheduler |
| Man page | IR0-ipc (section 7) |
| Primary sources | `includes/ir0/pipe.c`, `fs/io_sys.c`, `fs/devfs.c` |

## 1. Overview

IR0 provides three IPC families used in bring-up: **kernel message channels**
via `/dev/ipc` ioctl, in-memory **pipes** via `pipe`/`pipe2`, and **AF_UNIX**
stream sockets (`socket` / `socketpair` / `bind` / `connect` / `send`/`recv`)
implemented in `net/sock_stream.c` + `socket_syscalls.c`. Pipes remain the
primary POSIX path for shell redirection. Channel IPC is experimental with
known wake-queue limitations documented below.

## 2. Internal architecture

| Mechanism | File | API |
|-----------|------|-----|
| Pipes | `includes/ir0/pipe.c` | `pipe_create`, `pipe_read/write`, refcounts |
| AF_UNIX stream | `net/sock_stream.c`, `socket_syscalls.c` | socket/socketpair/bind/connect/send/recv |
| Syscalls | `io_syscalls.c` / `socket_syscalls.c` | `sys_pipe`, `sys_pipe2`, socket family |


## 3. Data flow

**Pipe:**

```text
  sys_pipe2 → pipe_create → fd[read], fd[write] (path "/dev/pipe", is_pipe=true)
  read(fd)  → pipe_read → if empty: pipe_wait(BLOCKED) → idle poll wake
  write(fd)  → pipe_write → if atomic need unmet: pipe_wait(write_need)
                          → pipe_wake_all on data / close
  close(fd) → pipe_close_end → EOF readers when writers==0; wake waiters first
```

ASCII:

```text
  process A                    kernel                     process B
      │                    ┌─────────┐                        │
      ├──pipe write───────►│ ring 4K │◄────pipe read───────────┤
      │                    └─────────┘                        │
```

## 4. Responsibilities

- Pipes: byte stream, `O_NONBLOCK`/`O_CLOEXEC` in `pipe2`; `-EPIPE` if no readers.
- **Linux-strict write (2026-09-02):** writes of size ≤ `PIPE_BUF` (= `PIPE_SIZE`, 4 KiB)
  are atomic — if the ring lacks room for the whole request, `pipe_write` returns
  `-EAGAIN` and blocking `sys_write` waits with `write_need` (no short success).
  Larger writes may partial-fill then wait. No readers → queue `SIGPIPE` unless
  `SIG_IGN`, then `-EPIPE` (or short success if some bytes already written).
- Fork duplicates pipe ends with `pipe_acquire_end` refcount.

## 5. Subsystem boundaries

- Pipes are fd objects, not a real `/dev/pipe` VFS node (path string only).
- No SysV shm/msg/sem syscalls.

## 6. Relations to other subsystems

| Neighbor | Interaction |
|----------|---------------|
| Process | fd table `is_pipe`, `pipe_end`, `vfs_file` holds `pipe_t*` |
| Scheduler | block on empty/full; producers wake with `pipe_wake_all` |
| Syscalls | blocked read may resume via saved syscall frame |
| fs_syscalls | read/write branches before VFS |

## 7. Visual maps

```text
  pipe2()
     │
     ├─ fd[0] read end  ──► pipe_t.buf[4096] ◄── fd[1] write end
     │
  fork: duplicate fds + pipe_acquire_end both ends
  exec: FD_CLOEXEC closes pipe ends per process_exec_close_cloexec
```

## 8. Important invariants

1. `PIPE_SIZE = 4096`.
2. `MAX_PIPE_WAITERS = 32`.
4. EOF on read returns 0 when no writers remain.
5. Write with no readers → `-EPIPE`.

## 9. Debugging tips

- Tags: `[FASE49][PIPE]`, `[FASE50B][PIPE_WAKE]`, `[FASE48][IPC]`.
- Shell: `cmd_tr` and redirects use pipes via standard syscalls.

## 10. Future roadmap

- AF_UNIX: deepen credentials/`SCM_RIGHTS` edge cases; datagram sockets still absent.

See also: `IR0-process`, `IR0-syscalls`, `IR0-net`.
