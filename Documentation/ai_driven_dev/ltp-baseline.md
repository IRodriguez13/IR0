# LTP syscalls baseline (SMP entry gate, criterion 4)

Measured on dev 9639017d, 361 listed tests (x86_64 242 + 119 in two disks,
arm64 241 + 120), `--test-timeout 30`, LTP 20260930 static musl, one QEMU at
a time. Data: `scripts/smp_entry_gate/ltp_results.tsv`. Every non-PASS row is
triaged below by cause; the fixed causes of the previous measurement have
their red cases in `tests/selftests/kernel/linux_abi_ltp.c`
(`make ir0-selftest-ltp-abi-{x86,arm64}`).

uname now reports release `6.6.0-ir0` and sysname `Linux` (maintainer
decision), so LTP's "Kernel is older than minimal supported" warning is gone
and the TWARN column is empty.

| ISA | PASS | TWARN | FAIL | BROK | TCONF | PANIC/HANG |
|---|---|---|---|---|---|---|
| x86_64 | 229 | 0 | 27 | 93 | 12 | 0 |
| x86_64 before (dev 98073405) | 26 | 188 | 29 | 114 | 4 | 0 |
| arm64 | 230 | 0 | 25 | 94 | 12 | 0 |
| arm64 before (dev 98073405) | 13 | 0 | 0 | 345 | 3 | 0 |

The runner prints `LTP_PROBE <test> R= S= Z= T= X= memfree=` after every
result and names each task that is not asleep; a full run leaves no task
behind. Only pipe13 (both ISAs) and signal06 (x86_64) still reach the 30 s
kill.

## Fixed since dev 98073405

fchmodat/faccessat 3 arguments (345 arm64 BROK), open(O_DIRECTORY) on a FIFO
(6 hangs), x86_64 rcx/r11 across an IRQ-delivered signal (times03 hang),
wait(WUNTRACED) stop reporting (waitpid08/13 hangs), tmpfs utimensat,
clock_getres, get/setpriority PRIO_PGRP/PRIO_USER, ITIMER_VIRTUAL/PROF, a
fatal tick signal killing the running task (guest stop in setitimer01), the
arm64 RSS walk over a kernel thread's root (/proc/<kthread>/stat panic), and
SIGKILL/exit_group ending every thread (leaked threads stalled every test
after kill10).

## Root causes (tests per cause, both ISAs unless marked)

Kernel/ABI causes:

| Cause | Tests | Syscall / area |
|---|---|---|
| `fallocate` ENOSYS on `test_dev.img`, then "Failed to acquire device" (no loop device) | 28 | fallocate, loop device |
| prctl PR_SET_TIMERSLACK EINVAL; no CHILD_SUBREAPER/AMBIENT/capget (prctl02, 03, 07 TCONF) | 6 + 3 | prctl, capget |
| core dump bit not reported (waitpid01, kill11) | 2 | wait status |
| `readv`/`writev` iov validation (readv01, readv02, writev01) | 3 | readv, writev |
| pipe2 flags, F_SETPIPE_SZ, FIONREAD ioctl (pipe2_01, pipe2_04, pipe12) | 3 | pipe2, fcntl, ioctl |
| fcntl locks (fcntl05 F_GETLK, fcntl09), FIFO `select` (select01), select03 | 4 | fcntl, select |
| `creat()` failure (dup06, dup203, dup205), getcwd01 ERANGE, getcwd03 ENOTDIR | 5 | creat, getcwd |
| times03: stime stays 0 (syscalls run with interrupts off, no tick lands in one) | 1 | times |
| pipe13: 100 forks + checkpoint + state wait exceed 30 s (about 0.4 s per child) | 1 | fork, futex, procfs |
| gettid02: threads report the parent's ID (x86_64 FAIL; arm64 clone08 FAIL instead) | 1 | clone, gettid |
| other single-test divergences (execve06 argc, gettimeofday01, madvise01, mprotect05, open01 sticky, open13, pwrite04, sbrk01, socketpair01, tgkill02, unlink07, waitpid04, chown02, fchown02, lstat01) | ~16 | individual |

Environment causes (not kernel bugs, or bound to the LTP disk):

| Cause | Tests |
|---|---|
| `getpwnam(nobody)`/`getpwuid` ENOENT (no /etc/passwd entry on the LTP disk) | 23 |
| `Cannot parse kernel .config` (no /proc/config.gz, /boot/config) | 10 |
| `Failed to copy resource 'execve_child'`, `execlp(setpgid03_child)` ENOENT | 4 |
| TCONF: libaio (eventfd06), Intel only (fork05), signal06, writev03, fork14, futex_wake04, getcwd04, getrusage03, openat03 | 9 |

## Harness notes

- Chunk budget is capped to smoke_autokill's 3600 s ceiling.
- `--only-chunk N` keeps the chunk's own number in its log name.
- A boot-time death is charged to the first unreached test.
- `LTP_PROBE` lines are ignored by `ltp_harness.py results`.

## Triage classes (criterion 4)

Each non-PASS row carries one class in the triage column:

- `env:<reason>`: the test environment, not the kernel. Counts as triaged
  when `<reason>` is listed in `scripts/smp_entry_gate/ltp_env.tsv` (one
  line per reason with its fix plan, all harness changes).
- `gap:<id>`: a kernel gap or bug, grouped by root cause in
  `scripts/smp_entry_gate/ltp_gaps.tsv` (cause, tests, owner area, plan
  starting `small` or `large`). A gap row stays untriaged for the gate until
  it is replaced by `red:<path>` (a failing case exists) or `approved:`.
- `red:` / `approved:` as before; no existing test in `tests/` reproduces
  any current row (`linux_abi_ltp.c` covers only the fixed causes).

Rows per class (x86_64 / arm64): env 74 / 74, gap 58 / 57.
