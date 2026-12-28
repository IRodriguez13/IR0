# SMP entry gate

> **Decided:** 2026-11-17 by the maintainer
> **Check:** `make smp-entry-gate` (`tests/tools/smp_entry_gate.py`)
> **Data:** `tests/tools/smp_entry_gate/` (decision status, userspace-name list
> and ledger, LTP results)

SMP work starts only when the single-CPU kernel is consolidated: every
architecture debt is paid, the kernel no longer knows which userspace
program runs, the interface-review decisions are applied, and a Linux
syscall test suite runs clean on both ISAs. Until then SMP bugs would land
on top of known debt and be hard to tell apart from it.

The gate opens when **all five** criteria hold. `make smp-entry-gate`
reports each one as PASS, FAIL or UNKNOWN and exits non-zero while any of
them is not PASS. It is a planning gate, not a regression gate: it is not
part of `test-fast`, `ctr` or the pre-push order.

## What may proceed before the gate opens

- **SMP-0:** the inventory of global mutable state and its guard.
- **SMP-3 invariants:** the documentation of the locking and per-CPU
  invariants that SMP code must keep.

Everything else that makes the kernel run on more than one CPU (secondary
CPU bring-up, per-CPU run queues, locking conversions, IPIs) waits.

## Criteria

### 1. Every architecture_guard ledger is empty

`scripts/architecture_guard.py` names its debt ledgers:
`DEBT_LEDGER_FILES` (files of reviewed exceptions;
`scripts/isa_register_name_baseline.txt` and
`scripts/undefined_prototypes.txt` today) and `DEBT_LEDGER_SETS`
(in-module lists; `RAW_ATOMIC_LEDGER` and `INCLUDE_LAYOUT_BASELINE`
today). The gate counts the non-comment lines of each file and the entries
of each list; the criterion passes when the total is zero.

`scripts/retired_api_names.txt` is not counted: it is the deny-list of
retired names, which never empties. A new guard with an exception ledger
adds it to `DEBT_LEDGER_FILES` or `DEBT_LEDGER_SETS`.

### 2. UPROG-1 is done

No kernel code is justified by, or special-cases, a particular userspace
program (maintainer decision Q6: the kernel never knows which userspace
program runs; it exposes the Linux ABI). The gate greps every tracked
kernel source (`arch block cpp drivers fs includes ipc kernel ktm lib mm
net rust sched smp sound`; `.c .h .S .asm .cpp .hpp .rs`), excluding the
in-kernel tests (`kernel/test/`), KTM mocks (`ktm/mocks/`) and the copied
Linux UAPI headers (`includes/uapi/`), for the names in
`tests/tools/smp_entry_gate/userspace_programs.txt`: whole words,
case-insensitive, comments included, because a comment that explains
kernel behaviour by a program is the same coupling as code that tests for
it.

Reviewed false positives (ICMP echo called "ping", "ping-pong" buffers, a
retired syscall note) go to
`tests/tools/smp_entry_gate/userspace_programs_ledger.txt` as
`<path> <name>  # why`. An entry whose hits are gone is stale and fails
the criterion, so the ledger only shrinks. The fix for a real hit is to
justify the behaviour by the Linux ABI and its test, or delete it.

### 3. Interface-review decisions Q1–Q15 are applied

The questions are in [`interface-review.md`](interface-review.md)
section 16. The maintainer's answers and their status live in
`tests/tools/smp_entry_gate/decisions.tsv`; the table below is rendered from
that file (`python3 tests/tools/smp_entry_gate.py --sync-doc`) and the gate
fails when the two differ. The criterion passes when every decision is
DONE.

Status: **DONE** applied everywhere (and guarded where a guard is
possible), **PARTIAL** started, **OPEN** not started.

<!-- smp-entry-gate:decisions:begin -->
| Q | Status | Decision | Evidence |
|---|--------|----------|----------|
| Q1 | DONE | (a) Retire the early rootfs world (erfs*, early_*, product_*, ramtab, bpath/bpivot) once the common VFS/process path boots both ISAs from the block image. | ARM64 mounts its vda root through vfs_init_root() (root=/dev/vda) like x86 mounts hda; erfs*/early_*/product_* sources, fs/{ramtab,bpath,bpivot,bpivot_boot}.c, their headers and the syscall_context_provider layer are deleted; architecture_guard.py [retired-file] and retired_api_names.txt reject them (early_clock.h, the live pre-timer clock hook, stays). |
| Q2 | DONE | (a) Each syscall implementation lives in its owner (fs/, mm/, net/, kernel/signals/, ...); only entry and dispatch stay in kernel/entry/. | kernel/syscalls/ is gone; kernel/entry/ holds syscall_dispatch.c, syscall_table.c and the handler prototypes (syscalls.h); file, io and epoll syscalls are fs/{open,rw,meta,dirent,path,io,epoll}_sys.c, mm ones mm/{mm,brk}_sys.c, swap mm/swap/swap_sys.c, process kernel/process/syscalls.c, socket net/socket_sys.c, time (nanosleep included) kernel/time/time_sys.c, the unredirected stdin read drivers/tty/console_stdin.c; architecture_guard.py SYSCALL_SOURCES and KERNEL_SUBDIRS keep the syscall checks on them and reject a new kernel/syscalls/. |
| Q3 | DONE | (a) Pseudo filesystems become full file_system_type mounts with inode and file operations; the named_* side tables become inodes of the parent filesystem. | proc (fs/proc/root.c), sysfs, heartfs, tmpfs and devtmpfs (fs/devfs.c on fs/tmpfs/super.c devtmpfs_fs_type) are registered file_system_types walked by inode; fs/path_routed.c and the named_* side tables are gone (no match in the tree); special files, FIFOs, sockets and symlinks are inodes of the parent fs (fbe503f9, f9945092, 51ad8520, 7da5c34e); the page cache is per inode (struct filemap, vfs_pagecache_*). fs/pseudo_fs_registry.c remains only as the procfs node table. |
| Q4 | DONE | (a) Platform device drivers live in drivers/<class>/ for both ISAs; arch/ keeps only CPU, MMU and entry code. | GICv2, BCM2836, i8259 PIC, PL011, serial, RTC, the i8042 keyboard and virtio-blk drivers are in drivers/{irq,input,tty,rtc,virtio}/; the PC ones (drivers/irq/i8259.c, drivers/input/ps2_keyboard.c) are selected by scripts/make/platform/pc.mk, and arch/x86-64/sources/interrupt/ holds only the IDT and ISR entry code. |
| Q5 | DONE | (b) Arch facades take Linux topic names (asm/io.h, asm/pgtable.h, asm/tlbflush.h, asm/processor.h); includes/ir0/ keeps only portable APIs. | Linux-named facades live in arch/{x86-64,arm64}/include/asm/ and includes/ir0/ keeps portable APIs; arch/common/arch_portable.h is gone, each arch/*/sources file includes the headers it uses, and arch_portable is in scripts/retired_api_names.txt. |
| Q6 | DONE | (b) Exec and ELF loading move to fs/exec.c and fs/binfmt_elf.c (Linux); the kernel never knows which userspace program runs. | fs/exec.c holds execve and fs/binfmt_elf.c the ELF loader; the environ cache and the vDSO mapper are fs/exec_environ.c and fs/exec_vdso.c, the per-ISA vDSO pages stay in arch/x86-64/vdso/ and arch/arm64/sources/vdso.c behind <ir0/vdso.h>; kernel/exec/ is gone. |
| Q7 | DONE | (a) The logger moves to kernel/printk/ and the logging.h aliases (lane L1) are retired. | klog is kernel/printk/klog.c with a console registry in kernel/printk/console.c; includes/ir0/logging.h is gone (4bd61262). |
| Q8 | DONE | Three console layers: tty, console, video driver. | Steps 1-7 of console-layers.md are done: VT in drivers/tty/vt/vt.c, mirror in drivers/tty/tty_mirror.c, printk console registry, and one ONLCR policy (n_tty_output in drivers/tty/n_tty.c) for tty writes, echo, unredirected fd 1/2 and pty slave writes, proven by tty_console_onlcr_once + scripts/tty_serial_onlcr.py on both ISAs. |
| Q9 | DONE | (a) mm_struct and the VMAs are owned by mm/. | mm_struct, brk, the VMA list, mmap/munmap/mprotect and free-VA search (mm/va_search.c) are in mm/, and so are their syscall entries (mm/map_sys.c, mm/mm_sys.c, mm/brk_sys.c, mm/swap/swap_sys.c); the empty mm_vma.c anchor is deleted. |
| Q10 | DONE | Rename includes/ir0/wait.h (wait-status macros) to wait_status.h, freeing wait.h for wait queues (X-7). | includes/ir0/wait.h is now includes/ir0/wait_status.h; no source includes ir0/wait.h remain. |
| Q11 | DONE | Target kernel/{entry,signal,process,time,irq,panic,printk} plus lib/; kernel/main.c stays and is the only loose file in kernel/. | kernel/ holds main.c plus {boot,entry,futex,irq,kexec,panic,power,printk,process,signals,sys,time}; kernel/{exec,syscalls} moved to their owners and kernel/test to tests/ktest/; architecture_guard.py [kernel-loose-files] rejects another loose file and any subdirectory missing from KERNEL_SUBDIRS, which records why each one stays (boot without init/ because kernel/main.c stays, futex/power/printk/time/irq as in Linux, kexec by maintainer decision, sys for the uname fields of Linux kernel/sys.c). |
| Q12 | DONE | (b) Block devices are handles with one name lookup; every device class plugs into one class API with ops and feature flags, as the NIC class does. | Block devices resolve through ir0_block_lookup_by_name to a dev_t handle with struct ir0_block_ops (drivers/block/blockdev.c); input (drivers/input), audio (<ir0/audio.h>: struct audio_device + audio_device_ops, AUDIO_F_*), framebuffer (<ir0/fb.h>: struct fb_info + fb_ops, FBINFO_*) and tty (<ir0/tty.h>: struct tty_driver + tty_operations, TTY_DRIVER_*) register through class APIs with driver tables. The console, the 8250, the PL011 and the pty slave share one line discipline, n_tty_receive_char() over struct n_tty_data (drivers/tty/n_tty.c), reached through tty_receive_buf(). |
| Q13 | DONE | (b) Drivers register through an explicit registration table that is part of the common driver contract. | struct driver_boot_table/driver_boot_entry in includes/ir0/driver_bootstrap.h; tables in drivers/init_drv.c, arch/x86-64/sources/boot_drivers.c and arch/arm64/sources/boot_arch.c run through driver_bootstrap_run(). |
| Q14 | DONE | Delete the IR0-only syscalls (console_scroll, console_clear, keymap_set, keymap_get) in favour of Linux ioctls and escape sequences. | console_scroll, console_clear, keymap_set and keymap_get (IR0_SYSCALL_EXTENSION_KEYMAP_*, numbers 442/443) are gone from includes/ir0/syscall_id.h, kernel/entry, arch/x86-64 syscall_decode.c and unistd_ir0.h; retired_api_names.txt rejects them; keymaps go through KDGKBENT/KDSKBENT on the console (selftest kd_keymap, passes on Linux 7.3 and IR0); ISD lib/ir0_keymap.c issues those ioctls. |
| Q15 | DONE | No weak symbols: required arch hooks fail at link time through a port-contract header; optional generic implementations are chosen explicitly by the build registry; new ISAs start from arch/template/. | No weak symbols remain in kernel sources (architecture_guard.py check 35 enforces it); arch/template/port.h lists the port hooks. |
<!-- smp-entry-gate:decisions:end -->

### 4. LTP syscalls subset on both ISAs

An LTP `syscalls` subset runs on x86_64 and arm64 with no kernel panic and
no hang, and every result other than PASS is triaged: either a red case
is filed (a failing selftest or conformance case that reproduces it) or a
TCONF / known-gap entry is approved by the maintainer.

The results go to `tests/tools/smp_entry_gate/ltp_results.tsv`, one line per
test and ISA, tab-separated:

```text
<arch>	<test>	<result>	[<triage>]
x86_64	openat01	PASS
arm64	fcntl14	FAIL	red:tests/selftests/kernel/linux_abi_fs.c
arm64	ioperm01	TCONF	approved:maintainer 2026-12-01, no port I/O on arm64
```

`<arch>` is `x86_64` or `arm64`; `<result>` is PASS, FAIL, BROK, TWARN,
TCONF, PANIC or HANG. PANIC and HANG always fail the criterion. FAIL, BROK
and TWARN need `red:<path of the filed case>` or `approved:<who, date,
why>`; TCONF needs `approved:`. The criterion is UNKNOWN until the file
exists, and FAIL while either ISA has no results.

### 5. No unexplained intermittent failures

An intermittent failure on a single CPU becomes undiagnosable once SMP adds
its own races, so every known flake is explained or fixed first.
`tests/tools/smp_entry_gate/flakes.tsv` is the registry, tab-separated:

```text
<id>	<symptom>	<status: open|explained|fixed|accepted>	<evidence>
```

`open` means seen and not understood; `explained` means the root cause is
recorded in the evidence; `fixed` means a red/green proof landed;
`accepted` means the flake no longer reproduces after a recorded search, a
permanent detector will capture it if it returns, and the maintainer
approved going on (`approved:<who, date, why>` in the evidence). The
criterion passes only when no row is `open`. A new intermittent failure is
added as `open` in the commit that notices it.

## SMP readiness (informative)

Design debts that SMP needs resolved are tracked in
`tests/tools/smp_entry_gate/smp_readiness.tsv` (`<id>`, debt, status
`open|partial|done`, note). `make smp-entry-gate` lists them after the
criteria. This section is informative: it is **not** a pass/fail criterion
and never changes the exit status; it is the work list for the SMP phase.

The file is the list of debts. [`smp-scheduler-design.md`](smp-scheduler-design.md)
orders the scheduler and SMP ones into prep stages (single CPU, may land
before the gate) and SMP stages, and names the stage that pays each row.

## Running it

```bash
make smp-entry-gate                          # summary, first ten findings each
python3 tests/tools/smp_entry_gate.py --verbose  # every finding
python3 tests/tools/smp_entry_gate.py --sync-doc # after editing decisions.tsv
```

Closing a criterion is ordinary work with its own commits and evidence;
the gate only reports. Update `decisions.tsv` (and re-render this
document) in the same commit that applies a decision.
