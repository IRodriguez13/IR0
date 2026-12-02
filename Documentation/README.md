# IR0 Kernel Documentation

> **Last verified:** 2026-11-20
> **Source of truth:** files listed in the map below; code under `includes/ir0/`,
> `kernel/`, `fs/`, `scripts/make/`.

This directory describes the current architecture and operational state of IR0.
The goal is to document implemented behavior first, then known gaps.

Subtree READMEs are concise entry points; this directory owns deeper design,
operations, history, and bilingual manuals. See the continuous documentation
rule in [DOCS_POLICY.md](DOCS_POLICY.md).

**Bootstrap and QEMU usage:** see [SETUP.md](../SETUP.md) at the repository root.

## Language Policy

- Primary technical documentation is maintained in English in `Documentation/`.
- Spanish translations are maintained in `Documentation/esp/`.
- Do not mix English and Spanish in the same technical document.

## Documentation Map

- `MAKEFILE.md`: Makefile as central orchestrator — config flow, target taxonomy, wiring rules.
- `TOOLING.md`: build, menuconfig flow, validation targets, and runtime checks.
- `ai_driven_dev/`: tracked AI agent rules, skills, and install/sync workflow (see below).
- `DECOUPLING.md`: subsystem boundaries, façade map, portable arch conventions, symbol digest.
- `FILESYSTEM.md`: VFS layer, mounted filesystems, permissions path, and policy.
- `ai_driven_dev/early-rootfs-retirement.md`: the retired early rootfs (Q1) and where its handlers live in git history.
- `debts/arm64-core-convergence.md`: ARM scaffolding to replace, not generalize.
- `VIRTUAL_FILESYSTEMS.md`: `/proc`, `/dev`, `/sys`, and observable interfaces.
- `PSEUDO_FS_HEART.md`: registry + `/heart` facade + ARCH-3 fd_table lifecycle.
- `STABLE.md`: release 0.0.1 checklist; merge→`master` blockers = TinyCC + Doom T2.
- `BACKLOG_REMAINING.md`: honest post-0.0.1 open work (storage, POSIX, residual).
- `LINUX_SHAPED.md`: **Linux names/ABI without cloning the Linux tree** —
  facades, usercopy layers, what not to copy (Spanish: `esp/LINUX_SHAPED.md`).
- `../includes/ir0/smp_convergence.h`: **Linux → IR0 design map** for future SMP,
  netdev scaling, and locking (comments only; not a runtime API).
- `HARNESS_MAP.md`: **semantic smoke/KTM tags and Make names**; `smoke-fase*`
  aliases (Spanish: `esp/HARNESS_MAP.md`).
- `testing/KTEST_FIX_CONTRACTS.md`: **13 boot-ktest cases** that lock the
  2026-11-02 syscall, futex, IPC, and MM fixes, plus the NULL test hooks
  (Spanish: `esp/testing/KTEST_FIX_CONTRACTS.md`).
- `KTM.md`: **canonical KTM guide** — internals, **klog layers**, kernel API, `/dev/ktm`, gates (Spanish: `esp/KTM.md`).
- `USERSPACE.md`: **kernel ↔ ISD boundary** — external userspace builds,
  `make run DISK=…`, no-init panic contract (Spanish: `esp/USERSPACE.md`).
- `virtio.md`: **virtio-9p hostshare + virtio-net** — QEMU flags, guest mount,
  `smoke-session-chaos` / `smoke-hostshare-*` (Spanish: `esp/virtio.md`).
- `KLOG.md`: **structured event core** — `klog_record`, phases, early clock, sinks, `/proc/kmsg`, product boot via runit/ash (Spanish: `esp/KLOG.md`).
- `KTM_FASE_PARITY.md`: historical wave → KTM analogue map (see `HARNESS_MAP.md`).
- `KTM_FASE_INVENTORY.md`: historical `smoke-fase*` class table (redirect).
- `CHANGELOG.md`: iteration notes (Unreleased + 0.0.1).
- `DOCS_POLICY.md`: ownership, size budgets, drift checks, and subtree rollout.
- `ai_driven_dev/ktm.md`: short agent-facing KTM index (points to `KTM.md`).
- `ai_driven_dev/rules/ir0-version-stamp.mdc`: lockstep `version.h` / Makefile with upstream tags.
- `releases/`: ABI board, syscall/pseudo map, 0.0.1 scope and write-path plan.
- `DRIVERS.md`: driver registry, bootstrap flow, config-gated initialization, **SB16 QEMU smoke**.
- `INTERRUPTS.md`: IDT/PIC path, syscall entry, and exception behavior.
- `MEMORY.md`: PMM, allocator, paging, fork COW, and lazy anonymous commit
  (`MAP_NORESERVE` / `PROT_NONE`; Spanish: `esp/MEMORY.md`).
- `PROCESSES.md`: process lifecycle, the growable fd table, shared
  `CLONE_SIGHAND`, Linux `ucontext` in the sigframe (Spanish: `esp/PROCESSES.md`).
- `ARM64_STACK_MODEL.md`: EL0→EL1 exception frame vs **SP_EL1**, **SPSel**, `set_current_kernel_stack` (Spanish: `esp/ARM64_STACK_MODEL.md`).
- [`sysfs-firmware-ir0.md`](sysfs-firmware-ir0.md): `/sys/firmware/ir0/*` boot snapshot (Spanish: [`esp/sysfs-firmware-ir0.md`](esp/sysfs-firmware-ir0.md)).
- `uaccess.md`: **kernel↔userspace copy frontier** — `copy_*_user`,
  `copy_*_user_mm`, `*_region_in_directory`, the single `access_ok` predicate,
  arch-guard tags, `KERNEL_UACCESS_FAULT` (Spanish: `esp/uaccess.md`).
- `ABI_DEV.md`: behavior landed on `dev` through 2026-11-20 (fd table, lazy
  commit, ucontext, hypervisor kind, `accept4` peer address, `CLONE_SIGHAND`)
  and the selftest that locks each one (Spanish: `esp/ABI_DEV.md`).
- `SCHEDULING.md`: scheduler selection, blocking syscalls and signals.
- `UNIX_DIFFERENCES.md`: compatibility boundaries and intentional divergences.
- `mandocs/`: **internals initiative** — bilingual subsystem chapters, diagrams,
  `man ir0 vfs` targets (source `scripts/completions/ir0-man.bash` for topic
  completion; see `mandocs/en/INDEX.md`).
- `fase58e-ash-interactive-console.md`: interactive BusyBox ash on `/dev/console`
  (historical smoke notes; userspace binaries come from ISD).
- `input/ps2-routing.md`: i8042 demux (AUXDATA), set-1 modifiers, mouse packets
  (Spanish: `esp/input/ps2-routing.md`).
- `filesystems/virtual-file-semantics.md`: snapshot / bounce / ring / stream read
  contracts for `/dev/net`, `/dev/kmsg`, `/proc/*` (Spanish: `esp/filesystems/…`).
- `tty/terminal-contract.md`: TIOCGWINSZ, termios, TERM=linux, nano, panic on
  screen (Spanish: `esp/tty/terminal-contract.md`).
- `debts/tty-canon-block-wake.md`: boot ktest hang — correct late-gate home.
- `debts/events0-device-id.md`: proposed `device_id` ABI (not implemented).
## AI-assisted development

Rules for coding agents live in **`Documentation/ai_driven_dev/`** (tracked in git).
Local Cursor config under `.cursor/` is gitignored — install with:

```bash
make ai-dev-rules-install
```

## Unified manual pages

Generate and install kernel manuals (interactive — no extra flags):

```bash
make mandocs-en    # English: legacy chapters + mandocs internals (IR0-vfs, …)
make mandocs-es    # Spanish
man ir0 krnl       # legacy unified manual
man ir0 vfs        # subsystem chapter (mandocs initiative)
man ir0 net        # example: networking stack chapter
make mandocs-uninstall
```

**Mandocs initiative** (code-faithful subsystem chapters):

- English: `Documentation/mandocs/en/`
- Spanish: `Documentation/mandocs/esp/`
- Template: `Documentation/mandocs/TEMPLATE.md`
- Diagrams (Mermaid): `Documentation/mandocs/diagrams/`
- Index and status: `Documentation/mandocs/en/INDEX.md`

Default install uses `~/.local` (no sudo). System-wide: `sudo MANDOC_PREFIX=/usr/local make mandocs-en`.

Per-chapter pages: `build/mandoc/<lang>/IR0-krnl-<subsystem>.7` (legacy filenames,
opened as `man ir0 <subsystem>`) and
`build/mandoc/<lang>/IR0-<subsystem>.7` (mandocs).

## Current Strengths

- Strong subsystem decoupling through facade headers and policy boundaries.
- Kconfig-driven build composition with reproducible profile switching.
- Driver bootstrap and registration flow centralized and observable at runtime.
- Broad pseudo-filesystem surface (`/proc`, `/dev`, `/sys`) for introspection.
- Stabilization workflow includes build matrix and runtime smoke validation.

## Current Weak Points

- Security model is still an MVP (minimal accounts and sudo path).
- Scheduler alternatives are present but not fully feature-rich yet.
- SMP and advanced preemption behavior are not the primary focus yet.
- Some interfaces remain kernel-hobby oriented rather than production hardened.
- Test depth is improving, but long-tail runtime scenarios need expansion.

## Translation Status

The Spanish mirror of this documentation lives under `Documentation/esp/` with
matching filenames.
