# Linux-shaped IR0 (names and ABI, not a tree clone)

> **Last verified:** 2026-10-16
> **Source of truth:** `includes/ir0/copy_user.h`, `includes/ir0/arch_cpu.h`,
> `includes/ir0/context.h`, `includes/ir0/cpu.h`, `includes/ir0/irq.h`,
> `scripts/architecture_guard.py`, [`DECOUPLING.md`](DECOUPLING.md),
> [`uaccess.md`](uaccess.md), [`HARNESS_MAP.md`](HARNESS_MAP.md),
> [`early-rootfs-retirement.md`](ai_driven_dev/early-rootfs-retirement.md)

IR0 takes **Linux learnings** (syscall ABI, observable contracts, facade names)
as training for later Linux work. It does **not** clone the Linux directory
layout. The IR0 tree stays IR0: `sched/` at repo root, public APIs in
`includes/ir0/`, no `include/linux/` dump.

Spanish mirror: [`esp/LINUX_SHAPED.md`](esp/LINUX_SHAPED.md).

## What to copy from Linux

| Take | Why | IR0 home |
|------|-----|----------|
| x86-64 syscall ABI (`rax`/`rdi`…, `-errno`) | musl / BusyBox / man pages are the spec | `kernel/entry/` + owner `*_sys.c` |
| Usercopy layering | Current mm vs explicit pgd; never CR3+`memcpy` | `copy_user.h` |
| Simple public names (`copy_to_user`, `switch_to`, `udelay`) | Portable code must not say `arch_*` on hot paths | `includes/ir0/*.h` |
| Observable contracts | Don't break userspace; classify before patching ports | `scripts/linux_abi/contracts.json` |
| Error returns (`0` or `-errno`) | Same as Linux internal APIs | `includes/ir0/errno.h` |

## What not to copy

| Skip | Why |
|------|-----|
| Linux `kernel/sched/` layout | IR0 `sched/` is the scheduler root; moving it is unpaid tree-clone debt |
| `include/linux/*.h` dump | Facades stay small and IR0-owned |
| One `.c` per syscall | Each syscall lives with its owner (`fs/<x>_sys.c`, `mm/`, `net/`, `kernel/<owner>/`, Q2) |
| Linux Kconfig / `drivers/` clone | IR0 Kconfig + `includes/ir0/` facades |
| A second ABI dump in `early_*.c` | Retired (Q1); `scripts/architecture_guard.py` [retired-file] rejects it ([`early-rootfs-retirement.md`](ai_driven_dev/early-rootfs-retirement.md)) |

## Architecture facades

`includes/ir0/arch_cpu.h` is a **compatibility umbrella**. New code includes
the domain header, not the umbrella.

| Domain | Header | Public names |
|--------|--------|--------------|
| CPU identity / delay / timer extras | `cpu.h`, `cpu_info.h`, `delay.h` | `udelay`, `timer_read` |
| IRQ | `irq.h` | `irq_save`, `irq_restore`, `enable_interrupts` |
| I/O ports (x86-64, PC platform drivers only) | `<asm/io.h>` | `inb`, `outb`, … |
| MM / paging activate | `arch_mm.h` | `mm_activate`, `arch_mm_copy_kernel_half` |
| Page fault classify | `page_fault.h` | portable classify helpers |
| TLS | `tls.h` | `set_tls` |
| Context switch | `context.h` | `switch_to`, `switch_to_user`, `switch_to_user_task` |
| Types / early clock / multiboot / TLB | `arch_types.h`, `early_clock.h`, `multiboot.h`, `tlb.h` | as named |

The umbrella **must not** include `cpu.h`: backend `cpuid()` signatures
conflict with the portable `void cpuid(...)` facade.

Direct user-return repair is ISA-private. The x86 implementation lives behind
`<asm/context.h>`; portable code only requests `switch_to_user_task`.

## Usercopy stack (Linux-shaped layers)

| Layer | IR0 name | Linux analogue |
|-------|----------|----------------|
| Current mm | `copy_to_user` / `copy_from_user` / `clear_user` / `strncpy_from_user` | same names |
| Explicit root (callers) | `copy_to_user_mm` / `copy_from_user_mm` / `clear_user_mm` | `access_remote_vm` / `access_process_vm` |
| Pointer check | `access_ok` | `access_ok` |
| VA window | `mm_user_va_ok` (mm-private, `mm/uaccess/user_va.h`) | arch `TASK_SIZE` |

Rule: callers prefer `copy_*_user` or `copy_*_user_mm`. Do not assume
`active_cr3` when the target is another process. Full contract:
[`uaccess.md`](uaccess.md).

## Harness names

Wave-era `FASE*` tokens are gone from C. Semantic serial tags and Make
targets live in [`HARNESS_MAP.md`](HARNESS_MAP.md). The old `smoke-fase*` /
`build-*-fase*` alias catalog was removed with `setup/make/legacy-smokes.mk`.

Kept on purpose (external or high-risk):

- ISD env `FASE50_BUSYBOX_BIN` (scripts in the ISD sibling still read it)
- ISD config paths `packages/busybox/fase58_*.config`
- `setup/pid1/fase52_staging/` (TCC sysroot; do not `git mv`)
