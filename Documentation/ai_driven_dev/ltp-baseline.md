# LTP syscalls baseline (SMP entry gate, criterion 4)

Measured on dev 98073405 (branch test/ltp-remeasure), 361 listed tests (x86_64
242 + 119 in two disks, arm64 241 + 120), `--test-timeout 30`, LTP 20260930
static musl, one QEMU at a time. Data: `scripts/smp_entry_gate/ltp_results.tsv`.
Every non-PASS row is triaged below by cause; no row carries a `red:` tag
because no failing test for these causes exists in `tests/` yet.

TWARN counts tests whose only non-PASS line is LTP's
`Kernel is older than minimal supported` warning, or a warning from setup
(for example `test_dev.img: ENOSYS`); their checks passed.

| ISA | PASS | TWARN | FAIL | BROK | TCONF | PANIC/HANG |
|---|---|---|---|---|---|---|
| x86_64 | 26 | 188 | 29 | 114 | 4 | 0 |
| x86_64 before (feat/map-shared-files 4062d9d4) | 23 | 172 | 39 | 122 | 5 | 0 |
| arm64 | 13 | 0 | 0 | 345 | 3 | 0 |
| arm64 before (dev 98f3972f) | 0 | 0 | 0 | 0 | 0 | 2 (no root boot) |

arm64 now boots the vda MINIX root and runs the runner: all 361 tests produce a
result, no panic, no hang. The arm64 harness needed no change.
The arm64 PASS set: exit01, getrusage04, kill02, kill10, kill12, pipe04,
pipe05, pipe09, sched_yield01, setsid01, sigaction01, sigaction02,
sigprocmask01. TCONF: eventfd06 (libaio), fork05 (Intel only), signal06.

## Root causes (tests per cause, x86_64 unless marked)

Kernel/ABI causes:

| Cause | Tests | Syscall / area |
|---|---|---|
| arm64 `chmod()` on the test dir fails EINVAL (musl issues the 3-argument `fchmodat`; `sys_fchmodat` reads a 4th `flags` argument that Linux's `fchmodat` does not have; probable, not yet bisected) | 345 on arm64 (all BROK) | fchmodat |
| `utimensat`/time update ENOSYS ("Failed to update the access/modification time") | 13 | utimensat |
| test hangs until the 30 s kill (dup05, fcntl07, fsync03, lseek02, open06, pipe13, times03, waitpid08, waitpid13, write04) | 10 | mixed, individual |
| SIGSEGV in the test (clone04, open08, rt_sigaction01, rt_sigprocmask01) | 4 | signals, clone, open |
| `/proc/sys/*` and `/proc/self/maps` shape (pid_max close, kernel/tainted, pipe-user-pages-soft, net/ipv4 conf, maps parse) | 5 | procfs |
| `clock_getres` (MONOTONIC_COARSE) ENOSYS | 7 | clock_getres |
| `fallocate`/loop: `test_dev.img` ENOSYS, then "Failed to acquire device" | 27 | fallocate, loop device |
| get/setpriority EOPNOTSUPP (getpriority01/02, setpriority01) | 3 | priority |
| core dump bit not reported (waitpid01, kill11) | 2 | waitpid, kill |
| `readv`/`writev` iov validation (readv01, readv02, writev01) | 3 | readv, writev |
| pipe2 flags, F_SETPIPE_SZ, FIONREAD ioctl (pipe2_01, pipe2_04, pipe12) | 3 | pipe2, fcntl, ioctl |
| itimer EFAULT (getitimer02, setitimer02) | 2 | getitimer, setitimer |
| prctl: timerslack EINVAL (prctl08, prctl09), no CHILD_SUBREAPER/AMBIENT/capget (prctl02, 03, 07) | 5 | prctl, capget |
| `tst_checkpoint_wait` ETIMEDOUT (tgkill01, tgkill03; was 11) | 2 | futex through shared page |
| fcntl locks (fcntl05 F_GETLK, fcntl09), FIFO `select` (select01), select03 | 4 | fcntl, select |
| `creat()` failure (dup06, dup203, dup205), getcwd (getcwd01 ERANGE, getcwd03 ENOTDIR) | 5 | creat, getcwd |
| other single-test divergences (execve06 argc, exit_group01, gettid02, gettimeofday01, madvise01, mprotect01/05, open01 sticky, open13, pwrite04, sbrk01/brk01/02, socketpair01, tgkill02, uname04 persona, waitpid04, fchown02, nice05 sched_getaffinity, clone08) | ~24 | individual |

Environment causes (not kernel bugs, or bound to the LTP disk):

| Cause | Tests |
|---|---|
| `Kernel is older than minimal supported` only (uname version) | 168 TWARN (188 TWARN total) |
| no loop device / `test_dev.img` (shares the fallocate row above) | 27 |
| `Cannot parse kernel .config` (no /proc/config.gz, /boot/config) | 10 |
| `getpwnam(nobody)`/`getpwuid` ENOENT (no /etc/passwd entry on the LTP disk) | 22 |
| `Failed to copy resource 'execve_child'`, `execlp(setpgid03_child)` ENOENT | 4 |
| TCONF: libaio, Intel only, hugetlbfs, CPUs/MemAvailable, O_DIRECT on tmpfs | 4 TCONF + ~10 TWARN |

## Harness notes

- Chunk budget is capped to smoke_autokill's 3600 s ceiling.
- `--only-chunk N` keeps the chunk's own number in its log name.
- A boot-time death is charged to the first unreached test.
