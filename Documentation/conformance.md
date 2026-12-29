# Linux ABI conformance and bounded syscall fuzzing

IR0 implements the Linux syscall ABI. This page covers the two tools that
measure how close it is, on x86_64 and arm64:

- **Conformance harness**: a curated set of syscall cases, plus LTP
  testcases when an LTP checkout is available. Each result is classified
  PASS / FAIL / TCONF / BROK and compared against a checked-in baseline.
- **Bounded syscall fuzzer**: deterministic random-but-typed syscalls with a
  kernel health check after every batch.

Neither tool is part of `make test-fast` or `make ctr`.

## Quick start

```bash
# Objects are built next to the sources: one ISA per tree, `make clean` between.
make ir0-conformance-x86          # boots kernel-x64-userspace.iso
make clean
make ir0-conformance-arm64        # boots kernel-arm64-product.bin
make ir0-conformance-hosted       # IR0 hosted on an x86-64 host, no QEMU (baseline-hosted-x86_64.txt)
make ir0-conformance-x86 CONF_ONLY='sock_udp_*,proc_getpgrp'  # a few cases, for iterating

make ir0-fuzz-x86 SEED=1 COUNT=2000
make ir0-fuzz-arm64 SEED=7 COUNT=5000
make ir0-fuzz-x86 SEED=6 COUNT=5000 BATCH=11 TRACE=1   # replay one batch

make ir0-selftest-red-<group>-{x86,arm64}           # red selftests (none open)
make ir0-selftest-{sock,mm,fs,signals}-abi-{x86,arm64}  # former red groups, green
```

Set `HOST_TMP=$(mktemp -d)` to keep the logs and summaries private. Every
guest boots through `tests/tools/ir0_conformance.py` →
`tests/tools/smoke_qemu_run.sh` with a 256 MiB guest, a hard timeout, a
stale-output window and a process-group kill. The scripts never read a whole
log into memory.

`CONF_ONLY` (comma-separated shell patterns of case names, `ksft_*` and
`ltp_*` included) runs a selection, for iterating on a few cases: the host
writes the chosen names to `/conf-only` on the root disk, the guest runs only
those and prints `IR0_CONFORMANCE_FILTERED`, and the judge answers for them
alone and ends with "FILTERED ... not a gate result". A pattern that names no
case, a guest that ignores the selection or runs a case outside it fails the
run. `scripts/gate_check.sh` clears `CONF_ONLY`: a gate is always the whole
suite.

The cases of `tests/conformance/timing-cases.txt` check a duration against a
bound, which a busy host misses without the kernel being slow. The gate runs
the suite without them (`CONF_TIMING=skip`) and then, when all its lanes have
ended, those alone (`CONF_TIMING=only`), with the same bounds. A run by hand
has them all. A case that looks for a race stays in the suite: load helps it.

| Output | Where |
|--------|-------|
| Serial log | `$(HOST_TMP)/ir0-conformance-<isa>.log`, `ir0-fuzz-<isa>-s<seed>.log` |
| Machine-readable summary | `$(HOST_TMP)/ir0-conformance-<isa>.json`, `ir0-fuzz-<isa>-s<seed>.json` |

## Conformance harness

### Layout

| Path | Role |
|------|------|
| `tests/conformance/cases_{fs,proc,mm,sock}.c` | Cases. One function per case, expected values from Linux |
| `tests/conformance/cases.h` | Case list in run order; the names are the stable ids |
| `tests/conformance/conformance.c` | Guest runner (`/sbin/init`): forks each case into a fresh `/tmp` directory, bounds it (10 s), prints KTAP |
| `tests/conformance/rt.{c,h}` | Freestanding runtime: raw syscalls returning `-errno`, signal trampoline, output. musl headers supply the per-ISA constants and layouts; arm64 links no libc |
| `tests/conformance/baseline-<isa>.txt` | Known non-PASS cases with the reason for each |
| `tests/conformance/ltp-cases.txt` | LTP testcases for the same areas |
| `tests/tools/ir0_conformance.py` | Host side: image, boot, classification, baseline comparison, LTP build |
| `scripts/make/conformance.mk` | Make targets |
| `tests/host/test_conformance_judge.py` | Host contract for the classification |

### Classification

| Status | KTAP line | Meaning |
|--------|-----------|---------|
| PASS | `ok N name` | Linux behavior |
| FAIL | `not ok N name` + `# at line L: <call>` / `# got=` / `# want=` | Different return value, errno or side effect |
| TCONF | `ok N name # SKIP TCONF` | A syscall returned `-ENOSYS` (not implemented yet) |
| BROK | `not ok N name # ERROR BROK <why>` | The case crashed, hung (killed after 10 s), or the guest stopped before reporting it |

The verdict compares every case with its baseline line. Unlisted cases must
PASS.

- A case that gets worse is a **REGRESSION** and fails the target. Getting
  worse means PASS becoming FAIL, TCONF or BROK, or any case becoming BROK.
- A case listed as FAIL that now reports TCONF, or the reverse, is shown as
  **CHANGED**.
- A listed case that now passes is shown as **FIXED**. Remove its line in the
  same commit as the fix.
- `--strict` also fails on FIXED and CHANGED.
- A line marked `1cpu` only holds when the guest has one CPU (`--smp 1`); with
  more, the case must PASS.
- A baseline line that names no case is **STALE** and fails the target.
- The run must reach `IR0_CONFORMANCE_DONE`. A kernel panic after the done
  tag (for example when PID 1 exits) is recorded but does not change the
  verdict.

Every case was checked against Linux. The x86_64 runner, run as an ordinary
process on a Linux 7.0 host, passes 99/99; the red selftests pass there too.
Re-check new cases the same way:

```bash
make -C tests/conformance ARCH=x86_64 conformance
d=$(mktemp -d); build/conformance/x86_64/conformance "$d"   # must print pass=N fail=0
```

### Adding a case

1. Write `int <area>_<what>(void)` in `tests/conformance/cases_<area>.c` with
   `EXPECT(call, want)`, `EXPECT_ERR(call, errno)`, `OK(var, call)` and
   `CHECK(cond)`. Use raw syscalls (`S0`..`S6`) and only syscalls that exist
   on both ISAs (the `*at` forms, `pipe2`, `dup3`, `clone` for fork).
2. Add `CONF_CASE(<area>_<what>)` to `tests/conformance/cases.h`.
3. Run it on a Linux host as shown above; it must PASS there.
4. Run `make ir0-conformance-x86` and `make ir0-conformance-arm64`. If IR0
   diverges, add the case to both baselines with the reason. For a real
   kernel bug, also add a red selftest (below).

Cases with system-wide effects, such as `kill(-1, ...)`, must check
`conf_guest` and report TCONF outside the guest.

Both ISAs link musl statically: x86_64 the host's, arm64 the toolchain's.
Diagnostics name the source line and the failing expression. The CPIO carries a stub `/init`, because the early rootfs binds a
CPIO only when `/init` is an ELF image, and the runner as `/sbin/init`.

### LTP

LTP is not in the repository and the targets never download it. With an
existing checkout:

```bash
git clone https://github.com/linux-test-project/ltp.git ~/src/ltp   # once, by hand
make ir0-conformance-x86 LTP_SRC=$HOME/src/ltp
```

`ir0_conformance.py ltp-build` copies `LTP_SRC` into a private temp tree,
leaving the checkout unmodified. It configures LTP with `x86_64-linux-musl-gcc
-static` and builds `lib/` plus the directories in `ltp-cases.txt`. The
binaries and a manifest go into `/ltp` on the guest disk. After its own cases
the runner execs each `/ltp/bin/<name>` with `TMPDIR` set to a fresh
directory, bounds it to 60 s, and maps the LTP exit status: 0 PASS, 32 TCONF,
bit 2 (TBROK) BROK, bit 1 (TFAIL) FAIL, a signal or a timeout BROK. Results
appear as `ltp_<name>` and use the same baseline file.

Status: the guest side was checked on x86_64 with stand-in binaries (exit 0,
1, 2, 32 and a SIGSEGV gave PASS, FAIL, BROK, TCONF, BROK). The build step
is untested because no LTP checkout exists on the development machine.
LTP needs `/dev/shm` for its result page and musl may lack pieces it expects,
so expect BROK until those exist. arm64 runs IR0 cases only.

## Bounded syscall fuzzer

`tests/conformance/fuzz.c`, built per `SEED`/`COUNT` (`BATCH`/`TRACE` for
replay), runs as `/sbin/init`.

- **Typed arguments**:
  - **fds**: pooled files, directories, pipes and sockets, plus -1, -100,
    `INT_MIN`, stale numbers. Never 0–2.
  - **Pointers**: NULL, 1, the kernel half, IR0 supervisor pages (x86_64
    `0x200000`, arm64 `0x40800000`), non-canonical addresses, -1, a
    read-only page, a buffer straddling an unmapped hole.
  - **Lengths and offsets**: 0, page edges, 2^30, 2^40, `SIZE_MAX`, negative.
  - **Other**: fuzzed flags, modes, signals, clock ids, sockaddrs, iovecs,
    timespecs and sigactions.
  - Unassigned syscall numbers (512–999).
- **Containment**: each batch of 100 calls runs in a forked child in its own
  session and scratch directory, removed after the batch. Paths are relative
  names inside that directory or read-only system files. The child never
  blocks: fds are non-blocking, `WNOHANG`, `MSG_DONTWAIT`, zero `ppoll`
  timeout. It cannot destroy the harness: no `exit`, `clone` or `execve`; it
  may not unmap its own buffers, and its report pipe is protected.
- **Health check after every batch**: the child is reaped (SIGKILL after 4 s),
  `getpid()` of init, a pipe round trip, mmap/munmap, a monotonic clock that
  advances, and a fork/wait canary. A failure prints `IR0_FUZZ_HEALTH_LOST`.
- **Oracles**: an unassigned syscall must return `-ENOSYS`. No call may leak
  an internal error code (-4095..-134, e.g. `ERESTARTSYS`).
- **Deterministic**: batch *b* of seed *s* is always the same sequence. The
  log names the last call of a batch whose child crashed or hung. A guest
  that stops responding is replayed with `BATCH=<b> TRACE=1`, which prints
  every call before and after it runs.
- **Bounds**: a wall-clock budget (`FUZZ_MAX_SEC`, 120 s), the runner's
  stale-output window (40 s) and hard timeout (600 s).

Fuzzer runs are not added to `make ctr`: ctr boots no guest today, and the
kill(-1) and kernel-page bugs below hang most seeds on arm64 and half of
them on x86_64. Once those are fixed, `make ir0-fuzz-x86 SEED=1 COUNT=2000`
(about 11 s of guest time) is a candidate smoke.

## Results at dev 629036ef

### Conformance (99 IR0 cases)

| ISA | PASS | FAIL | TCONF | BROK |
|-----|------|------|-------|------|
| Linux 7.0 host (x86_64, reference) | 99 | 0 | 0 | 0 |
| IR0 x86_64 | 60 | 27 | 12 | 0 |
| IR0 arm64 | 54 | 33 | 12 | 0 |

TCONF (ENOSYS) on both ISAs: `pread64`/`pwrite64`, `ftruncate`, `linkat`,
`statx`, `rt_sigpending`, `clock_getres`, `madvise`, and file-backed `mmap`.
The tables below list every FAIL.

### Fuzzer

| ISA | Seed / count | Result |
|-----|--------------|--------|
| x86_64 | 1 / 2000, 2 / 5000, 4 / 5000 | Healthy. No leaked errno, every unassigned syscall `-ENOSYS` |
| x86_64 | 3, 5, 6 / 5000 | Guest stops after `kill(-1, sig)` (bug K1). After the K1 and S9 fixes seeds 3 and 5 / 2000 are healthy |
| arm64 | 1, 3 / 5000 | Guest stops after `munmap(0x40800000, ...)` (bug M9) |
| arm64 | 2 / 5000 | Guest stops after `mmap(0x40800000, MAP_FIXED, ...)` (bug M9) |
| arm64 | 6 / 5000 | Guest stops after `kill(-1, sig)` (bug K1) |
| arm64 | 4, 5 / 5000, 7 / 2000 | Guest stops (not yet replayed; replay with `BATCH`/`TRACE`) |

Other observations, not kernel bugs on their own:

- **Disk fills on x86_64**: before per-batch cleanup existed, huge
  `ftruncate`/`pwrite` offsets filled the x86_64 root (`ENOSPC`). IR0's
  filesystem does not keep sparse files sparse the way Linux tmpfs and minix
  do.
- **Resource limits** are Linux's defaults now: `RLIMIT_NOFILE` 1024, pipes
  of 64 KiB, and tmpfs bounded by half of RAM (`fs/tmpfs/super.c`
  `tmpfs_default_limits()`).

## Kernel bugs found

Every bug has a red KTAP case under `tests/selftests/kernel/linux_abi_*.c`.
Each case passes on Linux and fails on IR0 at 629036ef. They run only
through `make ir0-selftest-red-<group>-<isa>` and are not wired into any
green gate. A case whose last line says it hangs the guest is listed last
in its group, so it cannot hide the others.

| # | Syscall | Case (conformance / red) | Linux | IR0 | ISA | Suspected file |
|---|---------|--------------------------|-------|-----|-----|----------------|
| F1 | openat, newfstatat | fs_open_errors, stat_empty_path / fs_empty_path_enoent | `""` → ENOENT | EINVAL | both | fs/open_sys.c `sys_openat`, fs_meta.c `sys_newfstatat` (path copy) |
| F2 | mkdirat | dir_mkdir_rmdir / fs_mkdir_missing_parent_enoent | missing parent → ENOENT | EACCES | both | fs/path_sys.c `sys_mkdirat` |
| F3 | lseek | fs_lseek_whence / fs_lseek_pipe_espipe | pipe → ESPIPE | 0 | both | fs/io_sys.c `sys_lseek` |
| F4 | fcntl F_SETFL | fd_fcntl_flags / fs_setfl_append_sticks | O_APPEND settable | dropped | both | fs/io_sys.c `sys_fcntl` |
| F5 | getdents64 | dir_getdents64 / fs_getdents64_lists_dot_entries | lists `.` and `..` | omitted | both | fs/dirent_sys.c `sys_getdents64` |
| F6 | symlinkat + fstatat NOFOLLOW | stat_symlink / fs_lstat_symlink | S_ISLNK | ENOENT | both | fs/meta_sys.c `sys_symlinkat`, `sys_newfstatat` |
| F7 | getcwd | dir_chdir_getcwd / fs_getcwd_counts_nul | returns strlen+1 | strlen | both | fs/path_sys.c:690 `sys_getcwd` |
| F8 | execve | proc_exec_errors / fs_execve_non_executable_eacces | file without x bit → EACCES | ENOENT | both | fs/exec.c `sys_execveat` |
| F9 | fstat / fstatat | stat_fstat_regular, stat_umask, stat_fifo_and_dir, dir_openat_dirfd / fs_stat_layout_matches_isa | asm-generic `struct stat` on arm64 | x86_64 layout (mode reads as nlink) | arm64 | includes/ir0/stat.h (one layout for both ISAs) |
| F10 | openat, newfstatat | fs_open_errors, stat_empty_path / fs_file_component_enotdir | regular file as a path component → ENOTDIR | ENOENT | both | fs/vfs_namei.c `vfs_stat`, fs/vfs_file.c `vfs_open` |
| F11 | unlinkat AT_REMOVEDIR | dir_mkdir_rmdir / fs_rmdir_nonempty_enotempty | non-empty → ENOTEMPTY | tree removed | both | fs/meta_sys.c `sys_unlinkat` |
| F12 | execve | — / fs_execve_long_arg, fs_execve_e2big | strings up to MAX_ARG_STRLEN; overflow → E2BIG | 256-byte copies, EFAULT | both | fs/exec.c `sys_exec` |
| F13 | openat O_NOFOLLOW | stat_symlink / fs_open_nofollow_eloop | symlink → ELOOP | opens the target | both | fs/open_sys.c `open_special` |
| F14 | openat O_DIRECTORY | fs_open_errors / fs_open_directory_on_file_enotdir | arm64 values (040000) → ENOTDIR | x86_64 values, flag lost | arm64 | includes/ir0/open_flags.h |
| F15 | unlinkat, openat on a directory | fs_open_errors, dir_mkdir_rmdir / fs_unlink_dir_eisdir, fs_open_dir_for_write_eisdir | EISDIR | tree removed / fd / replaced by a file | both | fs/meta_sys.c, fs/vfs_file.c |
| S1 | rt_sigprocmask | sig_kill_stop_uncatchable / sig_kill_stop_not_blockable | SIGKILL/SIGSTOP never blocked | **fixed**: every user mask goes through `set_current_blocked()` | both | kernel/signals/signals.c `set_current_blocked` |
| S2 | rt_sigaction SA_RESETHAND | sig_resethand / sig_sa_resethand_resets | handler is SIG_DFL after delivery | old handler reported | both | kernel/signals/signals.c:248 vs `sys_rt_sigaction` storage |
| S3 | rt_sigsuspend | sig_sigsuspend / sig_sigsuspend_returns_eintr | -EINTR | 0 | both | kernel/process/syscalls.c `sys_rt_sigsuspend` |
| S4 | nanosleep | sig_nanosleep_eintr / sig_nanosleep_eintr_from_other_process | caught signal from another process → EINTR | sleeps the full time | both | fs/io_sys.c `sys_nanosleep` (wakeup on signal) |
| S5 | wait4 | proc_wait_echild / sig_wait4_bad_options_einval | bad options → EINVAL | **fixed** (`WAIT4_VALID_OPTIONS`) | both | kernel/process/syscalls.c `sys_wait4` |
| S6 | signal delivery | sig_handler_runs, sig_sigchld_on_exit / sig_handler_gets_signum | handler x0 = signal number | 0 | arm64 | arch/arm64 signal frame setup (`signal_redirect_irq_frame`) |
| K1 | kill(-1, sig) | fuzzer / sig_kill_all_spares_caller | skips init, the caller and kernel tasks | **fixed** (Linux `kill_something_info()`) | both | kernel/process/syscalls.c `sys_kill` |
| S7 | read on a stream socket | sig_socket_read_restarts | SA_RESTART restarts the read | **fixed**: polling sleeps return `-ERESTARTSYS` | both | fs/io_sys.c `syscall_sleep_ms_locked` |
| S8 | rt_sigreturn | sig_sigreturn_delivers_unmasked | a signal the restored mask unblocks runs before the interrupted code | **fixed**: `do_signal()` on rt_sigreturn's way out | both | kernel/signals/signals.c `do_signal` |
| S9 | default actions | sig_default_action_terminates | SIGPROF/SIGSYS/SIGXCPU/SIGVTALRM terminate | **fixed**; before, they stayed pending and blocking syscalls restarted forever (fuzzer x86_64 seed 3 batch 8) | both | kernel/signals/signals.c `get_signal` |
| S10 | asynchronous delivery | sig_kill_cpu_bound_child | SIGTERM kills a child spinning in userspace | **fixed**: preemption and `do_signal()` on the interrupt return to userspace (`irqentry_exit_to_user_mode()`, kernel/irq/entry.c), on top of per-task FP/SIMD state; before, the spinner kept the only CPU and the guest stopped | both | arch IRQ exit (x86 `isr_handler64`, arm64 `arm64_exc_irq_el1`) |
| M1 | mmap | mm_mmap_einval / mm_mmap_requires_private_or_shared | no MAP_PRIVATE/SHARED → EINVAL | succeeds | both | mm/mm_sys.c `sys_mmap` |
| M2 | mmap | mm_mmap_huge_enomem / mm_mmap_huge_enomem | 1 TiB → ENOMEM | EINVAL | both | mm/mm_sys.c `sys_mmap` |
| M3 | munmap | mm_munmap_then_segv / mm_munmap_hole_succeeds | unmapped range → 0 | EINVAL | both | mm/mmap.c |
| M4 | mprotect PROT_NONE | mm_mprotect_readonly / mm_prot_none_faults | read faults (SIGSEGV) | readable | both | mm/mm_sys.c `sys_mprotect` / PTE encoding |
| M5 | mmap MAP_SHARED anon | mm_shared_anon_fork / mm_shared_anon_survives_fork | shared with the child | copied (COW) | both | mm/paging/paging_fork.c (fork copies shared VMAs as private) |
| M6 | clock_gettime | time_clock_gettime / time_clock_process_cputime | CLOCK_PROCESS_CPUTIME_ID works | EINVAL | both | kernel/time/time_sys.c |
| M7 | clock_gettime | time_clock_gettime / time_realtime_from_rtc | REALTIME from RTC | near 0 | arm64 | arch/arm64/sources/rtc.c, drivers/timer/clock_system.c |
| M8 | munmap of an ELF text page | mm_unmapped_segv_handler_kills_task | page unmapped; a fault whose handler is gone kills with SIGSEGV | munmap fails (child exit 60), the handler keeps running | both | kernel/syscalls/mm_vma.c (ELF image pages are not unmappable VMAs) |
| M9 | mmap MAP_FIXED, munmap | fuzzer / mm_mmap_fixed_over_kernel_pages_is_harmless | plain user range | MAP_FIXED over the identity-mapped kernel heap (0x40800000) stops the guest; so does the fuzzer's `munmap(0x40800000, 1 GiB)` (replay: `make ir0-fuzz-arm64 SEED=3 COUNT=5000 BATCH=5 TRACE=1`, not reduced to a red case yet) | arm64 | mm/mm_sys.c `sys_mmap`, kernel/syscalls/mm_vma.c (no check against supervisor mappings) |
| N1 | socket | sock_create_errors / sock_bad_family_eafnosupport | unknown family → EAFNOSUPPORT | EPROTOTYPE | both | net/socket_sys.c:210 |
| N2 | sendto | sock_not_a_socket / sock_send_non_socket_enotsock | non-socket fd → ENOTSOCK | EINVAL | both | net/socket_sys.c `sys_sendto` |
| N3 | bind | sock_bind_errors / sock_bind_twice_einval | bound socket → EINVAL | 0 | both | net/socket_sys.c:290 |
| N4 | connect | sock_connect_errors / sock_connect_missing_path_enoent | missing path → ENOENT | ECONNREFUSED | both | net/socket_sys.c:708 |
| N5 | getsockname | sock_getsockname / sock_getsockname_returns_path | bound path | other path | both | net/socket_sys.c:1490 |
| N6 | socketpair/bind SOCK_DGRAM | sock_pair_dgram_boundaries, sock_dgram_bound_sendto / sock_unix_dgram_supported, sock_unix_dgram_send_recv, sock_unix_dgram_msg | AF_UNIX datagrams | EPROTOTYPE / EINVAL | both | net/socket_sys.c (no AF_UNIX DGRAM) |
| N7 | bind | sock_bind_errors / sock_bind_null_addr_efault | NULL address → EFAULT | EINVAL | both | net/socket_sys.c `sys_bind` |
| N8 | bind | sock_bind_errors / sock_bind_missing_dir_enoent | missing parent directory → ENOENT | 0 | both | net/socket_sys.c `sys_bind` |
| N9 | sendto (UDP) | — / sock_udp_send_uses_peer | no address: connected peer, else EDESTADDRREQ | EINVAL | both | net/socket_sys.c `sys_sendto` |
| N10 | sendto (UDP) | — / sock_udp_sendto_overrides_peer | explicit address wins over the peer | peer port, explicit IP | both | net/udp_sock.rs `UdpSock::sendmsg` |
| N11 | sendmsg SCM_RIGHTS | — / sock_unix_stream_scm_rights | descriptor delivered | EINVAL (`fd_entry_t` outgrew the rights slot) | both | **fixed**: includes/ir0/sock_stream.h, build-time size assert |
| U1 | pipe2 | — / uaccess_pipe2_flags_before_copy | bad flags → EINVAL before the array | EFAULT | both | **fixed**: fs/io_sys.c |
| U2 | wait4 | — / uaccess_wait4_bad_status_reaps | child reaped, then EFAULT | child left a zombie | both | **fixed**: kernel/process/wait.c |
| U3 | clock_gettime | — / uaccess_clock_gettime_clock_first | unknown clock → EINVAL | EFAULT | both | **fixed**: kernel/time/time_sys.c |
| U4 | futex | — / uaccess_futex_unknown_op_enosys | unknown op → ENOSYS | EFAULT | both | **fixed**: kernel/process/syscalls.c |
| U5 | recvmsg (stream) | — / uaccess_recvmsg_fault_keeps_data_and_rights | a faulting copy keeps data and SCM_RIGHTS | both lost | both | **fixed**: payload via `sock_stream_recv_user()`, rights after it |
| U6 | sendmsg (stream) | — / uaccess_sendmsg_fault_sends_nothing | a faulting iovec sends nothing | earlier iovecs sent | both | **fixed**: payload copied in before queuing |
| U7 | recvfrom (UDP) | — / uaccess_recvfrom_bad_addr_consumes | datagram consumed, then EFAULT | datagram kept | both | **fixed**: net/socket_sys.c |
| U8 | mmap MAP_FIXED, mprotect | — / uaccess_mmap_fixed_beyond_user_enomem, uaccess_mprotect_beyond_user_enomem | beyond user space → ENOMEM | EINVAL / EFAULT | both | **fixed**: mm/mm_sys.c (`mm_user_range_mappable()` decides) |

### Red/green workflow for the owner of a bug

```bash
make ir0-selftest-red-<group>-<isa>      # red today: the case is "not ok"
# fix the kernel
make ir0-selftest-red-<group>-<isa>      # the case is "ok"
make ir0-conformance-<isa>               # reports FIXED: drop the baseline line
```

When every case of a red group passes on both ISAs, the group can move into
the regular selftest gates.

F1-F15 are fixed on both ISAs: their cases form the green group
`make ir0-selftest-fs-abi-{x86,arm64}`, and their conformance cases left
the baselines. Every case of `linux_abi_signals` (S1-S10, K1) passes on
both ISAs, so it is the green group `make ir0-selftest-signals-abi-{x86,arm64}`
and there is no open red group.

The file-system leftovers found while fixing them are fixed too, each with
a case in the same group (checked on a Linux 7.0 host):

| # | Syscall | Case | Linux | IR0 before |
|---|---------|------|-------|------------|
| F16 | renameat | fs_rename_file_over_dir_eisdir, fs_rename_dir_over_file_enotdir, fs_rename_dir_over_nonempty_dir_enotempty, fs_rename_onto_itself_keeps_file | EISDIR / ENOTDIR / ENOTEMPTY / no-op | target tree removed; a file renamed onto itself lost |
| F17 | mknodat | fs_mknod_existing_eexist | EEXIST | file or directory tree at the path removed |
| F18 | lseek | fs_lseek_anon_fds_noop, fs_lseek_memfd_like_file | eventfd/timerfd/epoll: noop_llseek (0); memfd: file seek | object overwritten as a `struct vfs_file`; memfd ENOSYS |
| F19 | getdents64 | fs_getdents64_lists_all_entries | every entry | first 24 backend entries |
| F20 | pread64, pwrite64, linkat, statx | fs_pread_pwrite_at_offset, fs_pread_pipe_espipe, fs_linkat_hardlink, fs_statx_basic | implemented | ENOSYS |
| F21 | ftruncate | fs_ftruncate_resizes | read-only fd: EINVAL | file truncated |
| F22 | faccessat (root) | fs_access_root_exec_needs_x_bit | X_OK on a file without exec bits: EACCES | 0 |
| F23 | openat, faccessat | fs_supplementary_group_selects_group_bits | a member of the file group gets the group bits: EACCES | other bits granted |
| F24 | chdir | fs_chdir_supplementary_group_search | supplementary group grants search | EACCES |
| F25 | setgroups(0) | fs_setgroups_empty_drops_root_group | no groups left: EACCES on a 0640 root:root file | group 0 kept, file readable |

| F26 | unlinkat, rmdir | fs_unlink_needs_parent_write, fs_sticky_dir_restricts_delete | write and search on the parent decide (EACCES); a sticky directory keeps names the caller does not own (EPERM) | write on the file decided; no sticky rule; FIFOs removable by anyone |
| F27 | mkdirat, mknodat, linkat, symlinkat, openat(O_CREAT) | fs_create_needs_parent_write_search | write and search on the parent; EEXIST first; O_CREAT on an existing file ignores the parent | write only, none for mknod/symlink; EACCES before EEXIST; existing file refused |
| F28 | renameat | fs_rename_needs_parent_write | write and search on both parents, sticky rule, write on a directory that changes parent | read and write on the file, write on the new parent |
| F29 | openat(O_DIRECTORY), getdents64 | fs_opendir_needs_read | read on the directory | search on the directory |

F22-F25 come from the DAC check (`generic_permission()`, checked on Linux
7.3 in QEMU), together with `fs_dac_owner_bits_and_eperm`, which passed
before and pins the owner class and EACCES vs EPERM. Group IDs in these
cases stay below 256 because the guest MINIX inode stores an 8-bit gid.

F26-F29 are the directory checks of Linux `fs/namei.c` (`may_delete()`,
`may_create()`, `vfs_rename()`, `may_open()`), checked on Linux 7.3 in
QEMU with the runner as init. `may_create()` and `may_delete()` live in
`fs/vfs_namei.c`; the in-memory nodes (named FIFOs, sockets, device nodes
and symlinks) use them too. MINIX, ext2 and tmpfs keep the sticky bit.

Conformance after them: 91 PASS, 1 FAIL, 7 TCONF on both ISAs. The FAIL was
`fs_unlink_open_file`: the VFS was path-based, so an fd whose file was
unlinked could no longer read it. The x86_64 guest disk uses the large MINIX
layout (2048 inodes) so a case can fill a directory.

The inode layer (`Documentation/ai_driven_dev/vfs-inodes.md`, stage A)
fixed it for MINIX and tmpfs and added `fs_rename_over_open_file`,
`fs_link_shared_mapping` and `fs_tmpfs_inode_lifetime` (the last mounts
tmpfs, unlinks an open file and maps two hard links shared), each checked
on Linux 7.3 with the runner as init. No FAIL remains in either baseline.
