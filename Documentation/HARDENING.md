# IR0 — Architecture hardening backlog

> **Build-system note (2026-10-29):** historical `make smoke-*` gate names below
> are no longer build targets. Current equivalents: `make ctr`, `make kernel-tests`,
> `make build-matrix-min`, `make arch-guard`.

> **Last verified:** 2026-12-03
> **Source of truth:** `kernel/entry/*`, the owners' `*_sys.c`/`syscalls.c`, `kernel/process/*`, `includes/ir0/*`, `scripts/architecture_guard.py`, CTR gates in `Makefile`, ktest runner in `tests/ktest/test_runner.c`.

This document tracks **post-milestone sanitization** (not new features). Each sprint must close with green CTR gates before the next feature oleada. Canonical sprint IDs also appear in [`ROADMAP.md`](ROADMAP.md) and [`Documentation/ai_driven_dev/rules/ir0-optimization-arch-sprints.md`](ai_driven_dev/rules/ir0-optimization-arch-sprints.md).

---

## Oleada cerrada (2026-09-02) — pipes + stack Linux-strict

| Area | Change | Evidence |
|------|--------|----------|
| **pipe write** | ≤ `PIPE_BUF` atomic (wait if no room); blocking `sys_write` completes full count | `fs/pipe.c`, `fs/rw_sys.c` |
| **SIGPIPE** | Queue unless `SIG_IGN`; respect mask; default terminate via `do_signal` at the syscall exit | `fs/rw_sys.c`, `kernel/signals/signals.c` |
| **pipe_wait** | Writer waits for `write_need` free bytes (no busy-spin); full waiter table yields | `fs/pipe.c`, `fs/io_sys.c` |
| **IRQ signal SP** | `signals_deliver_from_irq_frame` uses `signal_pick_handler_sp` + TOP margin | `kernel/signals/signals.c` |
| **Rootfs `/tmp`** | MINIX pack applies mode `1777` after inject mkdir (was `0755`) | ISD `scripts/pack-minix.sh` |

**Gates:** `make smoke-pipeline-stress` (`PIPELINE_STRESS_OK`), `smoke-mm-cow-lazy`,
`arch-guard`, `tests/host` (pipe close/refcount), 0× `STACK_TOP_OVERRUN` on pipeline smoke.

**Still open:** HMP/session chaos as hard desk gate if ash still trips
`STACK_TOP_OVERRUN` under keyboard automation; `PIPE_SIZE` remains 4 KiB.

---

## Oleada cerrada (2026-09-01) — audio UAF, MM honesty, process encapsulation

| Area | Change | Evidence |
|------|--------|----------|
| **SB16 playback** | Ping-pong static DMA buffers; DMA before PLAY; `sb16_play_pcm`; IRQ5 handler | `make smoke-sb16-probe`; `drivers/sound/sound_blaster.c` |
| **poll ABI** | `fd_can_write_for(proc)` uses `process_fd_table(proc)` — no `current_process` swap | `fs/io_sys.c` |
| **MM soft-grow** | Removed heap/stack implicit +1 page on fault past VMA top | `mm/fault/page_fault.c` |
| **IPC lock facade** | `includes/ir0/spinlock.h` on pipe read/write hot path | `fs/pipe.c` |
| **PF debug portable** | x86 `pf_debug_*` moved to `arch/x86-64/sources/pf_debug.c` | `arch-guard` (no `arch_*` from `mm/`) |
| **saved_context** | Retired: `rt_sigreturn` restores only from the user sigframe; the accessor names are in `scripts/retired_api_names.txt` | `scripts/architecture_guard.py` `[retired-api]` |

**Gates:** `kernel-x64.bin`, `arch-guard`, `build-matrix-min`, `tests/host` 43/43, `smoke-sb16-probe`.

**Not in this oleada (still open):** Doom IWAD smoke (`smoke-fase55d-doomgeneric`); pipe stress soft-skip `echo pipeok \| cat \| head`; full `process_t` field encapsulation beyond `saved_context`; SMP `ir0_spinlock` backend.

---

## Oleada cerrada (2026-06-23) — hardening + ARCH-1

| Area | Change | Evidence |
|------|--------|----------|
| Supplementary groups | `generic_permission()` with `ir0_task_cred.groups` | `ktest_cred_access_contract` |
| ARCH-3 lifecycle | devfs FD release, fork rollback | `kernel-tests` |
| ARCH-4 log hygiene | exit/destroy/exec gated `IR0_DEBUG_PROC` (was `CONFIG_DEBUG_FASE50`) | boot log |
| ktest open ABI | `KTEST_O_*` Linux flags | mount ktests |
| ATA sector count | `ata_get_size()` + IDENTIFY `.size` | `block_hda_read_contract` |
| **ARCH-1 syscall split** | `syscalls.c` **86 lines** (glue only) | submodules: `fs_path_syscalls`, `validate_user`, mm/process/io extended |
| **H2** FASE hot path | O(n) checkpoints every fork/exit | Side table; fields out of `process_t` |
| **H3** facades | 12 headers with drivers | **0** — arch-guard rule 14 |
| **H5** sys_read devfs | Dual path | `devfs_resolve_read_fd()` |
| **H4** | `test_musl_cred_abi` + `includes/ir0/abi/musl_cred_abi.h` | host 12/12 |
| **H5** | Removed dead `block_dev_register`/`get` stubs | `block_dev.c` |
| **H6** | `usb_host.c` describe fix (`hc` + return) | `build-matrix-min` |

**Gates (2026-06-23 post-H2/FASE migration):** full CTR green (29 ktests, 12 host tests); `kernel-text-budget` ~815754 B; `make health` includes text budget.

---

## Oleada anterior (2026-06-23 permisos)

| Area | Change | Evidence |
|------|--------|----------|
| Supplementary groups | `generic_permission()` in `fs/permissions.c`; `ir0_current_cred()` (`kernel/process/credentials.c`) carries the groups to every check, `access`/`faccessat`/`chdir` and the routed opens included | `ktest_cred_access_contract`, `make smoke-multiuser-perms` |
| ARCH-3 lifecycle | `exit_files()` drops each `struct file`; its last `fput()` releases the object | Code review + `kernel-tests` |
| ARCH-4 log hygiene | Serial storms in `process_exit` / `process_destroy` / exec fail gated with `IR0_DEBUG_PROC` | Boot log on `smoke-tier1` |
| ktest open ABI | Direct `sys_open()` from ktest must use **Linux** open bits (`KTEST_O_*` in `tests/ktest/ktest_harness.h`), not `includes/ir0/fcntl.h` `O_*` (IR0 internal) | `mount_*` ktests green |
| Block layer | `ata_identify` fills `ata_devices[].size`; `ata_get_size()` falls back to `capacity_bytes / 512` | `ktest_block_hda_read_contract` |
| devfs read | `sys_read` on bound devfs FDs uses `fd_table[fd].offset` | Sequential `/dev/hda` reads |
| sys_mount noise | No stderr flood on expected `-EBUSY` | Cleaner ktest serial |

**Gates (2026-06-23):** `kernel-x64.bin`, `kernel-tests` (29/29), `runtime-mount-check`, `arch-guard`, `build-matrix-min`, `tests/host run` (11/11).

---

## ktest ABI rule (do not regress)

`sys_open(2)` in `fs/open_sys.c` always runs `linux_open_flags_to_ir0()` on incoming flags (Linux/musl ABI).

| Caller | Correct flags |
|--------|----------------|
| Userspace via `syscall(SYS_OPEN, …)` | Linux `O_*` (musl headers) |
| In-kernel ktest calling `sys_open()` directly | `KTEST_O_CREAT`, `KTEST_O_TRUNC`, `KTEST_O_RDWR`, … from `ktest_harness.h` |
| Wrong | `includes/ir0/fcntl.h` `O_CREAT` (`IR0_O_CREAT` = `0x100`) passed into `sys_open` — **`O_CREAT` and `O_TRUNC` are silently dropped** |

Symptom: mount succeeds, create/open on mounted FS fails with `-ENOENT` and no obvious VFS error.

---

## Massive hardening plan (concrete sprints)

Ordered by **risk reduction per diff size**. Each row: entry gate → files → deliverable → verification.

### Sprint H1 — ARCH-1 finish syscall monolith — **DONE**

`kernel/syscalls.c` was **86 lines** (init + stdin wake); it is gone since:
`syscalls_init()` lives in `kernel/entry/syscall_dispatch.c`, and stdin is an
open `/dev/console` (`drivers/tty/tty_io.c`). Submodules:

| File | ~Lines | Role |
|------|--------|------|
| `fs/open_sys.c`, `fs/rw_sys.c`, `fs/meta_sys.c` | current | open/read/write/stat/… |
| `fs/io_sys.c`, `fs/epoll_sys.c` | current | close/dup/pipe/poll/ioctl/fcntl |
| `kernel/process/syscalls.c` | current | fork/exec/wait/signals/cred |
| `mm/mm_sys.c`, `mm/brk_sys.c` | current | mmap/munmap/mprotect/brk |
| `fs/path_sys.c`, `fs/mount_prefix.c` | current | mount/path/chmod/access |
| `kernel/entry/syscall_dispatch.c`, `kernel/entry/syscall_table.c` | current | table + dispatch |
| `net/socket_sys.c` | current | socket ABI |
| `kernel/time/time_sys.c` | current | clock/time |
| `mm/uaccess/copy_user.c` | current | userspace pointer validation/copy |

**Rule:** new syscalls go in the submodule matching Linux man7 section; `syscalls.c` must not grow.

---

### Sprint H2 — FASE audit dead weight — **DONE (2026-06-23)**

**Done:** FASE43–48 logic moved to `kernel/debug/fase_audit.c` (~1150 lines); `process.c` reduced (~2980 lines). Side table for `fase44_*` / `fase46_*`; hooks `fase_audit_note_*()` on hot path. `process_reap_zombie_child()` stays in `process.c` (production reap); debug wrap `fase_audit_reap_zombie()`.

**Legacy smokes:** build with `IR0_DEBUG_PROC=1` for FASE44–46 serial tags (`setup/pid1/init_fase*.c`).

---

### Sprint H3 — ARCH-2 facade decoupling — **DONE (2026-06-23)**

All `includes/ir0/*.h` decoupled from `<drivers/...>`. New canonical headers: `video_console.h`, `typewriter.h`, `vbe.h`, `ps2_mouse.h`; driver trees use shims. `arch-guard` rule **14** fails on regression (`rg '#include <drivers/' includes/ir0` → **0**).

---

### Sprint H4 — ARCH-5 host / ktest contracts — **DONE (musl)**

| Item | Status |
|------|--------|
| `test_musl_cred_abi.c` | Wired; uses `includes/ir0/abi/musl_cred_abi.h` |
| `test_ktm_panic_inventory.c` | Still via `make test-fast` only |
| ktest `KTEST_O_*` | Documented |

---

### Sprint H5 — Duplicate / stub code removal — **DONE (sys_read devfs)**

| Code | Status |
|------|--------|
| `block_dev_register` / `block_dev_get` | **Removed** |
| Legacy `FD_DEV_BASE` vs `devfs_node_from_fd` in `sys_read` | **Merged** via `devfs_resolve_read_fd()` |

**Done when:** `make kernel-tests` + `make -C tests/host run`; no new `-Wunused-function` in touched files.

---

### Sprint H6 — Log + size budget — **DONE (2026-06-23)**

| Check | Status |
|-------|--------|
| USB host `-Wreturn-type` | **Fixed** |
| FASE46 wait hot path | Gated `IR0_DEBUG_PROC` |
| Kernel `.text` budget gate | **`make kernel-text-budget`** (wired into `make health`) |
| FASE module split | `kernel/debug/fase_audit.c` — audit-only; production paths in `process.c` |

---

## Release 0.0.1 baseline (assumed done — feature oleada)

Per maintainer sign-off, treat as **closed for 0.0.1 final** (smokes not re-run unless regression):

| Item | Notes |
|------|--------|
| runit boot | `smoke-runit-boot` |
| tcc / toolchain slice | tier-1 build path |
| BusyBox applets expansion | rootfs manifest |
| COW fork | MM vertical |
| lazy alloc | demand paging / mmap |

**Next work:** tier/features only after hardening H1–H6 green (this doc) + CTR gates below.

---

## What **not** to harden yet (feature work)

- TCP stream syscalls, X11, WM/compositor (T3)
- SMP, CFS scheduler backend
- Full FAT16 write path, EXT2, AHCI
- Kernel module loader (MOD-*)

Do **not** reopen H1–H6 unless regression; next work is P1-storage / tier features per [`STABLE.md`](STABLE.md).

---

## Recommended execution order

```text
H1 ✓ → H2 ✓ → H3 ✓ → H5 ✓ → H6 ✓ — hardening closed (2026-06-23)
```

**Escalar features / tier:** only after CTR gates green post-hardening.

**CTR gate every sprint:**

```bash
make -s kernel-x64.bin
make -s kernel-x64-test.bin && make -s kernel-tests
make -s runtime-mount-check
make -s arch-guard
make -s build-matrix-min
make -s -C tests/host run
```

After T1-sensitive changes: `make smoke-tier1` or at minimum `make smoke-runit-boot` ×3.

---

## Related docs

- [`STABLE.md`](STABLE.md) — release 0.0.1 baseline + QEMU UI testing
- [`ROADMAP.md`](ROADMAP.md) — tier backlog and sprint catalog
- [`CHANGELOG.md`](CHANGELOG.md) — iteration log
- [`Documentation/ai_driven_dev/rules/ir0-optimization-arch-sprints.md`](ai_driven_dev/rules/ir0-optimization-arch-sprints.md)
- [`tests/README.md`](../tests/README.md) — ktest / QEMU gates (Spanish ops guide)
