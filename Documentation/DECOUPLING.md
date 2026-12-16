# Kernel Decoupling Map

> **Last verified:** 2026-11-06
> **Source of truth:** `includes/ir0/*`, `scripts/architecture_guard.py`, `ktm/include/klog.h`,
> [`uaccess.md`](uaccess.md), [`LINUX_SHAPED.md`](LINUX_SHAPED.md)

This document maps how IR0 separates subsystems, where stable interfaces live, and where
coupling still exists. It complements `DRIVERS.md`, `MAKEFILE.md`, `TOOLING.md`, and the CTR checklist in
`Documentation/ai_driven_dev/skills/ctr/SKILL.md`.

## Goals (design intent)

- **Facades:** Upper layers (especially `fs/` and syscall paths) reach hardware-facing code
  through `includes/ir0/*` rather than including `drivers/*` or `arch/*` directly where
  possible.
- **Callbacks / ops tables:** Drivers and pluggable backends expose behavior through function
  pointers (`ir0_driver_ops_t`, `ir0_block_ops`, `vfs_ops`, `struct file_operations`, bootstrap
  hooks) registered at startup.
- **Config-driven composition:** Optional subsystems are selected via `CONFIG_*` symbols wired
  through `setup/Kconfig`, `setup/defconfig`, `Makefile` object lists, and
  `scripts/kconfig/menuconfig.py`.

“Total decouple” progresses as portable trees route optional services through façades (`serial_io.h`,
`clock.h`). Some subsystems (`main.c` drivers bring-up, `includes/ir0/` thin headers) still include
underlying `drivers/*` via those façades; direct `#include <drivers/serial/...>` outside `drivers/`
/`arch/` is reduced in **`kernel/`**, **`mm/`**, **`net/`** to prefer `includes/ir0/*`.

## Portable architecture boundary (implemented conventions)

| Area | Mechanism |
|------|-----------|
| Syscall ISA hook | **`syscall_init()`** (x86‑64 installs int `0x80` trap to assembly stub in `arch/*/sources/interface.c`); portable [`kernel/entry/`](../kernel/entry/) does not include `arch/x86-64/include/interrupt/idt.h`. |
| Staged syscall dispatch | **`early_syscall_dispatch_invoke()`** owns provider registration and semantic-ID dispatch in common C. Narrow `user/time/console/vfs/process/mm` ops groups prevent a monolithic early facade. ISA code owns ABI decoding, exception return, machine layout and early mechanisms. |
| Ring‑3 transition | **`switch_to_user(entry, stack)`** / **`switch_to_user_task`** ([`arch/x86-64/sources/user_mode.c`](../../arch/x86-64/sources/user_mode.c)); x86-only iretq repair stays behind `<asm/context.h>`. New portable code includes the domain header ([`context.h`](../../includes/ir0/context.h)). [`arch_cpu.h`](../../includes/ir0/arch_cpu.h) is a compatibility umbrella only (does **not** include `cpu.h`). |
| Context switch | **`switch_to(prev, next)`** ([`includes/ir0/context.h`](../../includes/ir0/context.h)); first entry **`first_switch_to`**. Portable policy is in `sched/switch/context_switch.c`; ISA backends stay in `arch/*/sources/`. |
| IRQ bring-up | **`irq_tables_init` / `irq_controller_init` / `irq_unmask_line`** ([`includes/ir0/irq.h`](../../includes/ir0/irq.h)); backends in `arch/*/sources/irq.c`. Portable trees must not include arch interrupt backend headers. |
| Platform devices | Each ISA names its platform (`pc`, `dt`) and `scripts/make/platform/<platform>.mk` lists its device objects. The PC lists its boot drivers in `ir0_boot_arch_driver_table` ([`boot_arch.h`](../../includes/ir0/boot_arch.h)), its VGA text screen with `console_set_text_screen()`, and its drivers register with the class facades (`input_register_keyboard/mouse`, `audio_register_device`, `clock_timer_init`). Guard: `[legacy-pc-io]`. |
| Signals / sigcontext | ISA layouts in each ISA's `asm/sigcontext.h` ([x86-64](../arch/x86-64/include/asm/sigcontext.h) / [arm64](../arch/arm64/include/asm/sigcontext.h)); portable delivery via **`arch_signal_*`** + **`arch_task_{load,store}_sigcontext`**. |
| Syscall frame | Opaque **`process_syscall_*`** accessors; fill/restore in **`arch_syscall_frame`**. Guard: `[syscall-frame-accessor]`. |
| MM root half | **`arch_mm_copy_kernel_half` / `arch_mm_user_root_slots`** ([`arch_mm.h`](../../includes/ir0/arch_mm.h)). |
| User VA window | **`access_ok(addr, size)`** ([`copy_user.h`](../../includes/ir0/copy_user.h)) for pointers, `mm_user_range_mappable()` ([`mm.h`](../../includes/ir0/mm.h)) for mapping ranges; the window bounds live in `arch/*/sources/mm.c`. |
| Usercopy | **`copy_to/from_user` / `clear_user`** (current mm); **`copy_*_user_mm` / `clear_user_mm`** (explicit root); **`access_ok`** is the only user-pointer check ([`copy_user.h`](../../includes/ir0/copy_user.h)). Never CR3+`memcpy` to user VA. Full contract: [`uaccess.md`](uaccess.md). |
| IRQ / MM / TLB | Simple names: **`irq_save`/`irq_restore`**, **`mm_activate`**, **`tlb_invalidate_*`**, **`udelay`**, **`smp_mb`**, **`timer_read`** ([`cpu.h`](../../includes/ir0/cpu.h), [`irq.h`](../../includes/ir0/irq.h), [`arch_mm.h`](../../includes/ir0/arch_mm.h)). No `arch_` prefix on new hot-path facades. |
| **`fs/`** vs `arch/` | No `#include <arch/...>` in `fs/`; use **`includes/ir0/arch_port.h`** (`scripts/architecture_guard.py` enforces). |

### Architecture guard rules (`scripts/architecture_guard.py`)

| Tag | Scope | Rule |
|-----|-------|------|
| `forbidden-include` | `fs/`, `SYSCALL_SOURCES`, `kernel/entry/` | No `#include <drivers/...>` |
| `missing-facade` | `includes/ir0/` | Required façade headers exist (`arch_port.h`, `mm_port.h`, `sched.h`, `task.h`, …) |
| `facade-no-drivers-include` | `includes/ir0/*.h` | No `#include <drivers/…>` |
| `facade-no-arch-include` | `includes/ir0/*.h` | No `#include <arch/…>` |
| `facade-no-sched-include` | `includes/ir0/*.h` | No `#include <sched/…>` |
| `portable-no-interrupt-arch` | `fs/`, `kernel/`, `mm/`, `net/` | No arch interrupt backend includes (use **`ir0/irq.h`**) |
| `process-pgd-accessor` | broad | No `process->page_directory`; use **`process_pgd`/`process_set_pgd`** |
| `syscall-frame-accessor` | portable trees | No `syscall_frame.<gpr>`; use **`process_syscall_*`** |
| `portable-no-task-arch-field` | portable | No `task->arch.<field>`; use **`task_get_*`/`task_set_*`** |
| `fs-no-direct-arch` | `fs/` | No `#include <arch/...>`; use **`ir0/arch_port.h`** |
| `fs-no-mm-include` | `fs/` | No `#include <mm/...>`; use **`ir0/mm_port.h`** or narrower facades |
| `mm-net-no-arch-include` | `mm/`, `net/` | No `#include <arch/...>`; use **`ir0/arch_port.h`** |
| `portable-no-kernel-header` | `fs/`, `mm/`, `net/`, `drivers/` | No `#include <kernel/...>` |
| `driver-block-dev-facade` | `drivers/` | No raw `#include <drivers/storage/block_dev.h>`; use **`ir0/blockdev.h`** |
| `drivers-no-arch` | `drivers/` | No `#include <arch/...>`; use **`ir0/arch_port.h`** |
| `c-file-prototype` | All kernel `.c` files | No non-static prototype at file scope; declare it in the owner's header (asm entry points included) |
| `duplicate-declaration` | All kernel headers | A function prototype lives in exactly one header; private headers include their **`ir0/*`** facade instead of copying it |
| `kernel-no-driver-include` | `kernel/` (whole tree) | No `#include <drivers/...>` |
| `kernel-use-arch-port-facade` | `kernel/` | No `#include <arch/common/arch_portable.h>`; use **`ir0/arch_port.h`** |
| `bluetooth-include-scope` | Outside `drivers/bluetooth/` | No `#include <bluetooth/...>` |
| `portable-no-isa-asm` | `kernel/`, `net/`, `mm/`, `sched/`, `drivers/`, `fs/`, `includes/ir0/` | No ISA mnemonics in asm; use **`smp_mb`/`udelay`/…** ([`ir0/cpu.h`](../../includes/ir0/cpu.h)). Port I/O is x86 `<asm/io.h>`, for PC platform drivers only. |
| `no-raw-atomics` | `block/`, `cpp/`, `drivers/`, `fs/`, `includes/`, `ipc/`, `kernel/`, `ktm/`, `mm/`, `net/`, `sched/`, `smp/`, `sound/` | No `__atomic_*`, `__sync_*` or inline asm outside `arch/` and `includes/asm-generic/atomic.h`; use **`<ir0/atomic.h>`** (`atomic_t`, `cmpxchg`, `test_and_set_bit_lock`, `barrier`). Empty exception ledger, injected-violation self-test. |
| `isa-named-header` | `includes/` | No header whose path names an ISA (`*_x86_64.h`, `*_arm64.h`, `x86/`, ...); a per-ISA header lives in `arch/<isa>/include/asm/` (or `uapi/asm/`) under a neutral name and is included as **`<asm/...>`**. No ledger, injected-violation self-test. |
| `no-syscall-stubs` | whole tree except `arch/`, `userspace/`, `setup/pid1/`, `tests/selftests/`, `tests/conformance/`, `scripts/linux_abi/workloads/` | No inline asm that traps into the kernel (`syscall`, `sysenter`, `int $0x80`, `svc #0`); userspace uses libc **`syscall()`** or its own nolibc stubs. No ledger, injected-violation self-test. |
| `usercopy-no-cr3-memcpy` | `SYSCALL_SOURCES`, `kernel/entry/`, `kernel/signals/signals.c` | No `load_page_directory` + raw `memcpy((void *)` / `memset((void *)` in the same function; use **`copy_*_user` / region helpers** ([`uaccess.md`](uaccess.md)). |
| `usercopy-signals` | `kernel/signals/signals.c` | No `memcpy((void *)` (signal frame must use region copy). |
| `usercopy-sys-uname` | `sys_uname` | No `memset(buf` / `strncpy(buf->`; bounce + **`copy_to_user`**. |
| `devfs-io-contract-usercopy` | `fs/devfs.c` | Device I/O must usercopy via allowlisted helpers ([`devfs-io-contract.md`](devfs-io-contract.md)). |

### Binary stability check

After building **`kernel-x64.bin`**, a SHA‑256 of sorted globally defined symbols (`nm`) is:

```bash
python3 scripts/kernel_export_digest.py kernel-x64.bin
```

Use this to compare before/after refactors **with the same toolchain**; bytecode-identical reproducible ELF is a stronger (optional) goal.

## Layered overview

```text
  ISD (sibling) / ash
           │
           ▼  syscalls only
       kernel/, fs/, mm/, net/
           │
           ├── includes/ir0/*     (preferred public API toward “drivers + services”)
           │
           ├── kernel/*           some files still include drivers/ or arch/ (see leaks)
           │
           ▼
       drivers/, arch/, interrupt/
```

**Policy (CTR):** In `fs/*`, the syscall sources and `kernel/entry/`, avoid adding direct
`#include <drivers/...>`. Prefer extending facades under `includes/ir0/`.

## Facade inventory (`includes/ir0/`)

These headers are the intended stable surface for callers that should not depend on a
specific driver implementation file:

| Area | Facade header(s) | Typical consumer |
|------|------------------|------------------|
| CPU / ISA queries for pseudo-fs | `arch_port.h` | **`fs/`** (`/proc` CPU text; wraps `arch_portable.h`) |
| Block I/O | `blockdev.h` (`ir0_block_*`) | `fs/` (Minix/FAT/ext2/devfs) |
| Partitions | `partition.h` | `fs/devfs.c`, proc/sys helpers |
| Console output | `console_backend.h` | `fs/` (no `vga.h` in `fs/`) |
| MM stats (opaque) | `mm_port.h` | `fs/procfs.c` |
| Clock / wall time | `clock.h`, `rtc.h` | Time-related code |
| Networking abstractions | `net.h` | Stack integration points |
| Input | `input_backend.h` (mouse + kbd); `keyboard.h` thin compat | `/dev`, console, syscalls |
| Video | `video_backend.h`, `vga.h` (non-`fs/` legacy) | Diagnostics, optional UI |
| Kernel log | **`ktm/klog.h`** via `<ir0/ktm/klog.h>` (`[ts] [LEVEL] [COMP]`) | Prefer over raw `serial_print`; hub in `ktm/klog.c` |
| Serial (low-level) | `serial_io.h` | Sink used by klog + `/dev/serial` putchar |
| Syscalls ABI | `syscall*.h`, `copy_user.h` | Arch-specific stubs |
| Driver model | `driver.h`, `driver_bootstrap.h`, `init_drv.h` | Registry, boot order (opaque headers) |
| Power | `platform_ops.h` | `kernel/power/power_manag.c` |
| Scheduler | **`sched.h`** | Process/timer/IRQ → `schedule()` |
| IRQ subsystem | **`irq.h`** | Boot IDT/PIC/GIC + keyboard poll; not arch interrupt backend headers from portable/drivers |
| UP spinlock | **`spinlock.h`** (`ir0_spinlock_t`; irq-save on UP) | Hot paths e.g. `fs/pipe.c` read/write |
| Page-fault debug | **`arch_pf_debug.h`** (`pf_debug_*`; x86 frame layout) | `mm/fault/page_fault.c` calls; impl in `arch/*/sources/pf_debug.c` |
| Signal sigreturn ctx | user `struct sigframe` only | No kernel copy; `process_saved_context_*` are retired names (`scripts/retired_api_names.txt`) |
| Context switch | **`context.h`** | `switch_to` / kernel stack handoff |
| MM root layout | **`arch_mm.h`** | User/kernel half of page-table root |
| Resources | `resource_registry.h` | IRQ / I/O port registration from drivers |
| VFS-backed devices | `devfs.h`, `procfs.h`, `sysfs.h` | Virtual filesystems |
| Pseudo-fs registry | `pseudo_fs.h` | Longest-prefix table for `/proc` / `/sys` nodes |
| Credential helpers | `cred.h` | **`kernel/process/credentials.c`** (`ir0_current_cred`, PID) and **`fs/permissions.c`** (`generic_permission`), without pulling `kernel/*.h` |
| `process_t` / task globals | `process.h` | `/proc`, `mm/paging/paging.c` fork paths needing struct layout |
| Bluetooth façade | `bluetooth.h` | `ir0_bluetooth_poll`, `ir0_bluetooth_register_driver` without `drivers/bluetooth/*.c` callers |

REQUIRED façades under `includes/ir0/*.h` must not `#include <drivers/…>`,
`<arch/…>`, or `<sched/…>` (`facade-no-drivers-include` /
`facade-no-arch-include` / `facade-no-sched-include` in `architecture_guard.py`).
`arch_port.h` pulls `arch_io.h` + `arch_cpu.h` (no `<arch/…>`). Canonical
`task_t` lives in `ir0/task.h`; `ir0/context.h` includes it.
Implementations may include drivers from `.c` adapters (`input_backend.c`,
`blockdev.c`, …). `mm_port.h` is opaque (no `<mm/…>`). Block I/O goes through `blockdev.h`
(`ir0_block_*`); the old `block_dev_*` names are retired.

## Registration and callback patterns

| Mechanism | Types / APIs | Purpose |
|-----------|----------------|---------|
| **Driver registry** | `ir0_driver_ops_t`, `ir0_register_driver()` | Lifecycle + generic I/O; see `drivers/core/driver_registry.c`. |
| **Block devices** | `ir0_block_ops` / `ir0_block_register()` | Sector I/O; ATA/AHCI/virtio register via facade. |
| **Filesystems** | `struct vfs_ops`, `vfs_fstype` | Mountable FS plugins (`minix_fs.c`, `tmpfs.c`, `simplefs.c`, …). |
| **Character devices** | `struct file_operations`, `devfs_register_node()` | The node names its class; the open file uses it directly. |
| **Bootstrap** | `struct driver_boot_entry`, `DRIVER_BOOT_TABLE()`, `driver_bootstrap_run()` | Const tables (generic in `drivers/init_drv.c`, one per ISA) walked by stage; `CONFIG_INIT_*` gates each entry. |
| **Resources** | `resource_register_irq`, `resource_register_ioport` | Naming / tracking; drivers include [`includes/ir0/resource_registry.h`](../../includes/ir0/resource_registry.h). |

**Preferred patterns for new code**

| Use case | Preferred API |
|----------|----------------|
| Optional driver at boot | `driver_boot_init_fn` + `CONFIG_INIT_*` |
| Block storage | `ir0_block_*` registered by name |
| `/dev` node I/O | `file_ops` of the node |
| Mountable filesystem | `struct vfs_ops` + fstype registration |
| Network NIC | `struct net_device` + `const struct net_device_ops` in `ir0/netdevice.h`; drivers export only a `struct net_driver` table entry |
| Bluetooth to VFS | `ir0_bt_*` facade functions |
| `/proc` or `/sys` file | FD dispatch in `fs/procfs.c` / `fs/sysfs.c` (legacy) |

**Proc/sys dispatch note:** `proc_entry_t` in [`includes/ir0/procfs.h`](../../includes/ir0/procfs.h) documents a tree-shaped callback model; runtime dispatch remains **FD + switch** in [`fs/procfs.c`](../../fs/procfs.c). Extend internal tables when adding pseudo-files.

**pseudo_fs registry**

`pseudo_fs_register()` / `pseudo_fs_lookup()` ([`includes/ir0/pseudo_fs.h`](../../includes/ir0/pseudo_fs.h),
[`fs/pseudo_fs_registry.c`](../../fs/pseudo_fs_registry.c)) own the longest-prefix routing for `/proc`
and `/sys` paths that use the FD table model. Consumers register a stable `pseudo_fs_ops_t` (`read`,
`write`, `open`, `close`, optional `stat`); lookups run at `open`/read/write time so new nodes stay
orthogonal to legacy `strncmp` switches where both coexist.

**/dev open/close contract**

`/dev` nodes use `struct file_operations`: `open` may set `private_data`, and `release` ends it.
Callers closing an FD must drive `close` when present so refcounted/stateful devices (`bluetooth/hci0`,
session-oriented consoles, NIC helpers) remain consistent with POSIX expectations; skips count as ABI
bugs for multi-open devices.

## Configuration pipeline

1. **`setup/Kconfig`** defines symbols (`ENABLE_*`, `ARCH_*`, `INIT_*`, filesystem toggles).
2. **`.config`** is produced by `make menuconfig` / `make defconfig` (defaults from
   `setup/defconfig`).
3. **`Makefile`** maps `CONFIG_*` to object lists (`*_OBJS`), `CFLAGS` defines, and
   architecture objects.
4. **Guards:** `build-matrix-min`, `build-matrix-full`, `config-wiring-check`,
   `arch-config-check`, and `arch-guard` validate that configs still build together.

Unset or missing `.config` often treats optional features as **enabled** (`ifneq (...),n)`
pattern); treat explicit `n` as the compile-out signal.

## Multi-architecture state (x86-64 vs ARM64)

| Aspect | x86-64 | ARM64 |
|--------|--------|-------|
| **Link rule** | `kernel-x64.bin` links **`$(ALL_OBJS)`** (full kernel). | `kernel-arm64-product.bin` / `kernel-arm64.bin` = the same portable **`$(ALL_OBJS)`** product link (validated by `arm64-common-core-compile` + `arm64-provider-audit`). A board goal (`make ir0 arm64 rpi5`) builds this same link with the board's macros. |
| **Boot** | Multiboot → full kernel bring-up. | Shared `kmain()` (`kernel/main.c`), the only ARM64 boot path (the freestanding `-min` board images are retired). |
| **Userspace** | musl / BusyBox / TCC / Doom on x86 via ISD. | Staged EL0 on QEMU virt (`make ir0 arm64`). ISD has **no** AArch64 rootfs pack yet. |
| **Maturity** | Production ISA for 0.0.1. | Generic-core bind in progress — see [`early-rootfs-retirement.md`](ai_driven_dev/early-rootfs-retirement.md). Not an ISD product boot. |

So **menuconfig toggles primarily affect the full x86-64 image**. ARM64 now links the
same portable object set as x86 (`ALL_OBJS`) and product SVC enters `syscall_dispatch`.
User MM, fault handling and task switching also run through the common
kernel (`make ir0-selftest-fault-arm64`). Remaining gaps vs full Linux-like
userspace: FP/SIMD state is not saved on context switch (both ISAs); ISD
AArch64 rootfs pack. Product `vda` is `drivers/virtio/virtio_blk.c`
over virtio-mmio.
## Known upward coupling (not via `includes/ir0/` alone)

Direct `#include <drivers/...>` or tight `#include <arch/...>` in non-driver trees (grep
baseline; evolves with refactors):

- **`kernel/boot/boot_init.c`:** portable boot (`boot_irq_init()`) calls **`ir0_boot_port_unmask_irqs()`** after **`irq_init()`**; PIC details stay in the ISA backend.
- **`mm/`:** use **`ir0/serial_io.h`** for logging where applicable.
- **`net/`:** use **`ir0/serial_io.h`** and **`ir0/clock.h`** for diagnostics and time.
- **`fs/`:** CPU queries go through **`includes/ir0/arch_port.h`** (no direct `<arch/...>` includes).
- **`includes/ir0/`:** thin facades may still include concrete driver headers (`serial_io.h` →
  `drivers/serial/serial.h`) until split API-only headers exist.

Drivers register IRQ/I/O ports through **`includes/ir0/resource_registry.h`**. They must not pull
`kernel/*.h` headers directly (`scripts/architecture_guard.py` requires facades); scheduler entry still
uses **`includes/ir0/sched.h`**.

## Assessment: are we on a scalable path?

**Yes, for subsystem composition:** facades + registry + Kconfig/Makefile gating give a
clear pattern for optional drivers (including a future USB host stack) **if** new code wires
through `includes/ir0/*`, `CONFIG_*`, and `Makefile` consistently.

**Gaps vs “total” decoupling:**

1. **`kernel/` and `net/`:** reduce remaining direct `arch_portable` surface where a narrower façade
   helps testing (optional split of “CPU info” vs “I/O port” APIs).
2. **Facades that include drivers:** optionally split **API-only** headers from `.c`.
3. **ARM64 product image:** `make ir0 arm64` links portable process/MM/VFS and
   binds `/tmp` through product `vfs.c` ([`early-rootfs-retirement.md`](ai_driven_dev/early-rootfs-retirement.md)).
   Product EL0 enters via `syscall_dispatch` (selftests `openat`/`identity`).
   ISA facades are wired: arm64 `asm/sigcontext.h` = Linux aarch64 uapi;
   `arch_switch` / `arch_mm` = TTBR0 model; `irq_*` → VBAR + GICv2.
   ISD AArch64 rootfs pack remains open.
4. **`arch/x86-64/sources/interrupt/`** is the **x86-only** IDT/PIC/ISR backend (see `Documentation/architecture/x86-64-interrupt-backend.md`).
   Portable and driver code enter via **`ir0/irq.h`**; port I/O (`<asm/io.h>`) is
   reserved to x86 code and the PC platform drivers; arm64 never links this tree.

## Testing and menuconfig ergonomics

- **Unit / harness:** ops tables (`ir0_block_ops`, vfs, devfs) are natural seam for fake
  backends; keep tests on the façade side where possible.
- **Integration:** rely on `build-matrix-*`, `runtime-*` checks from the Makefile as
  exercised in CTR.
- **Menuconfig:** user-chosen profiles work best when each `CONFIG_*` has one Makefile owner
  and avoids “silent default on when unset”; document quirks in `TOOLING.md` if behavior
  changes.

## Related files

| File | Role |
|------|------|
| `includes/ir0/driver.h` | `ir0_driver_ops_t` and registry API |
| `drivers/driver_bootstrap.c` | Bootstrap callback list |
| `includes/ir0/blockdev.h` | `ir0_block_ops` and the block API |
| `fs/vfs.h` | `vfs_ops` / fstype registration |
| `includes/ir0/arch_port.h` | Arch-neutral CPU/I/O façade (no `<arch/…>` includes) |
| `includes/ir0/task.h` / `context.h` | Canonical `task_t` + context-switch decls |
| `scripts/architecture_guard.py` | Driver + facade + pseudo-fs/bluetooth/block_dev include policy |
| `scripts/kernel_export_digest.py` | SHA-256 of sorted `nm -g` export list |
| `Makefile` | `ALL_OBJS`, `ARCH_OBJS`, gated `*_OBJS` |

---

*Document generated from codebase review (facades, registries, Makefile, Kconfig). Update when
major refactors change include boundaries.*
