# IR0 TTY and Console

| Field | Value |
|-------|-------|
| Version | 0.3 |
| IR0 phase | T1–T2 |
| Status | stable |
| Depends on | drivers, syscalls, devfs |
| Man page | IR0-tty (section 7) |
| Primary sources | `includes/ir0/tty.h`, `drivers/tty/{tty_io,n_tty,tty_jobctrl,console,pty}.c`, `drivers/tty/vt/{keyboard,vt,vt_ioctl}.c` |

> **Last verified:** 2026-12-16

## 1. Overview

A terminal is a `struct tty_struct`: its termios, window size, input buffer,
session and foreground process group, behind one lock. There are nine: the
console and eight pseudo-terminal slaves. All are read, written, polled and
controlled through one `struct file_operations`, `tty_fops`, and one line
discipline, `n_tty.c`. What differs between them is `struct tty_operations`.

## 2. Files

| File | Role | Linux |
|------|------|-------|
| `drivers/tty/tty_io.c` | `tty_fops`, termios and winsize ioctls, serial ports | `tty_io.c`, `tty_ioctl.c` |
| `drivers/tty/n_tty.c` | Line discipline: canonical and raw input, echo, ONLCR | `n_tty.c` |
| `drivers/tty/tty_jobctrl.c` | Controlling terminal, foreground group, hangup | `tty_jobctrl.c` |
| `drivers/tty/console.c` | The console terminal and its nodes | `vt/vt.c` (tty half) |
| `drivers/tty/pty.c` | `/dev/ptmx` and `/dev/pts/N` | `pty.c` |
| `drivers/tty/vt/vt_ioctl.c` | `VT_*` and `KD*` (console_ioctl(2)) | `vt/vt_ioctl.c` |
| `drivers/tty/vt/keyboard.c` | Key events to bytes | `vt/keyboard.c` |

| Node | Device | Terminal |
|------|--------|----------|
| `/dev/console` | 5,1 | the console |
| `/dev/tty0`, `/dev/tty1` | 4,0 and 4,1 | the console |
| `/dev/tty` | 5,0 | the caller's controlling terminal, or `ENXIO` |
| `/dev/ptmx` | 5,2 | a new master at each open |
| `/dev/pts/0..7` | 136,N | the slave of master N, while it is open |
| `/dev/serial` | none | IR0 only: raw serial output for test markers |

## 3. Data flow

```text
  keyboard, serial RX, master write, TIOCSTI
        |
        v
  tty_receive_buf --> n_tty_receive_char: signals, echo, line editing
        |                                        | echo
        v                                        v
  ldata.read_buf (4096) --> read(2)      n_tty_output --> ops->write
                                                 ^
  write(2) --------------------------------------+
                console: console_backend (screen + serial mirror)
                pty:     ring of 4096 bytes --> master read(2)
```

## 4. Invariants

1. `tty->lock` guards every field of the terminal and, for a pty, of the pair.
   It is never held across a signal, a user copy or a sleep. `n_tty_*`
   functions run with it held.
2. `tty->write_lock` (a mutex) keeps one `write(2)` whole; it is taken first.
3. A byte is consumed or refused, never dropped in silence, when its writer
   can wait: a master's write blocks or returns `EAGAIN` while the slave's
   input is full, and a slave's write does while its output is.
4. `poll(2)` in raw mode counts bytes against VMIN when VTIME is 0.
5. A pty number is free again only when its master and every open of its slave
   are closed. The slave's node exists from the open of the master to its
   close.
6. Closing a master hangs the slave up: reads return 0, writes `EIO`, and the
   session leader and the foreground group get SIGHUP and SIGCONT.
7. A session leader that exits gives its terminal back, with SIGHUP and
   SIGCONT to the foreground group. The console also goes back to its default
   termios.

## 5. Not implemented

SIGTTIN and SIGTTOU for background groups, VSUSP, VKILL and VWERASE, ECHOCTL,
TIOCNOTTY, TIOCPKT, and devpts as a filesystem of its own (`/dev/pts` is part
of devtmpfs, with eight slaves).

## 6. Debugging tips

- Conformance: the `fd_pty_*` and `smp_pty_*` cases of `tests/conformance`,
  which also run on a Linux host.
- Console contract: `make ir0-selftest-tty-abi-x86` and `-arm64`.
- `python3 scripts/linux_abi_audit.py --contract pty_multiplex`.
- Interactive ash: `Documentation/fase58e-ash-interactive-console.md`.
- Session soak with relogin: `python3 tests/smoke/smoke_session_soak.py --relogin-every 3`
  (needs an ISD-built disk).
- Characters that repeat on a line come from the i8042 path, not from echo: see
  IR0-input.
