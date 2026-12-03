# IR0 Kernel — Changelog (español)

> **Última verificación:** 2026-11-06  

> **Fuente de verdad:** historial git, smokes del `Makefile`, [`../STABLE.md`](../STABLE.md), [`../KTM.md`](../KTM.md)

Versión en inglés (canónica): [`../CHANGELOG.md`](../CHANGELOG.md).

## [0.0.1-rc4] — 2026-07-30 (último pre-release)

Tag **`v0.0.1-rc4`**. Tras este tag: **solo bugfixing y estabilización** hasta `v0.0.1` final.  
Detalle: [`../releases/IR0_0.0.1_RC4.md`](../releases/IR0_0.0.1_RC4.md).

## [Sin publicar]

### Retiro de las imágenes -min de placa ARM64 (2026-11-12)

- Se quitaron las imágenes freestanding de placa (`kernel-arm64-rpi{3,4,5}-min.bin`,
  `kernel8.img`), sus smokes y probes, y `IR0_FREESTANDING_BOOT` /
  `IR0_KLOG_COMPILE_OUT`. `make ir0 arm64 rpi5` compila y linkea el kernel de
  producto con las macros de la placa.
- `[portable-no-register-names]` falla con una línea vieja del ledger: el ledger
  sólo se achica.

### Goals ARM64 + smoke de hipervisor (2026-11-06)

- Goals `kernel-arm64*`, `smoke-arm64*` y `arm64-*` fuerzan `ARCH=arm64` para
  cargar fragmentos ARM64 aunque `.config` predetermine x86-64.
- `make smoke-arm64-hypervisor-log`: QEMU `virt` comprueba serial `[HYPERVISOR]` y
  `ARM64_BOOT_OK` (SKIP si no hay `qemu-system-aarch64`).
- `includes/ir0/smp_convergence.h`: mapa diseño Linux→IR0 para SMP/red futuro
  (solo comentarios).

### Contratos de guest en el ktest de boot (2026-11-02)

- `kernel/test/test_fix_contracts.c` suma 13 casos. `make kernel-tests` ese día:
  76/76, `TEST_END|kernel.ktest|PASS`.
- Cubren readlink, `fstat`/`lseek` de stdio redirigido, tabla de fd muerta
  (`-EBADF`), rename en montaje de solo lectura (`-EROFS`), bytes de pipe
  tras `-EFAULT`, `rt_sigsuspend` que consume la señal pendiente, liberación
  del slot de futex, rechequeo de IPC tras encolar, partición de hoja de
  2 MiB, refcount al reemplazar un PTE, y `MAP_FIXED` que devuelve `-ENOMEM`
  si el unmap falla.
- Tres ganchos quedan en `NULL` fuera de la suite: `ir0_futex_before_sleep`,
  `ipc_sleep_recheck_probe`, `mm_backend_unmap_hook`.
- Catálogo: [`testing/KTEST_FIX_CONTRACTS.md`](testing/KTEST_FIX_CONTRACTS.md).

### IPC staged + slice de dispatch (2026-10-18)

- Tablas pipe/AF_UNIX en `ipc/`. Identity/getcwd de producto en ARM ALL.
- Sin `isd-aarch64-prep` en este árbol; `make headers_install` exporta uapi.
  Rootfs AArch64 = ISD. Las notas históricas de early-fold fueron retiradas;
  el estado actual está en `../debts/arm64-core-convergence.md`.

### Fold del path staged (2026-10-16)

- Tabla de nombres en `fs/ramtab.c`. `/tmp` en ARM ALL vía `vfs.c`.
- Detalle histórico: las notas de early-fold fueron retiradas.

### Sesión + credenciales + fcntl ABI (2026-09-22)

- Exit del session leader: flush TTY + reset cooked echo antes de soltar ctty.
- `access(2)` con uid/gid reales; `AT_EACCESS` usa efectivos.
- Contrato `fcntl` VERIFIED (`linux-abi-audit-fcntl`). CSI `ESC[6n` de ash no
  falla los guards de prompt.

### Nombres Linux-shaped + mapa de harness (2026-09-22)

- C sin FASE; tags semánticos. `arch_cpu.h` es paraguas.
- Usercopy: `copy_*_user_mm` para callers. Docs: [`../LINUX_SHAPED.md`](../LINUX_SHAPED.md),
  [`../HARNESS_MAP.md`](../HARNESS_MAP.md).

### Pipes + stack Linux-strict (2026-09-02)

- Write atómico ≤ `PIPE_BUF`; SIGPIPE; `signal_pick_handler_sp` en path IRQ.
- Pack `/tmp` 1777. Gates: `smoke-pipeline-stress`. Detalle EN: [`../CHANGELOG.md`](../CHANGELOG.md).

### Doom T2 audio/mouse + ESC + TinyCC `/lib/tcc` (2026-07-28)

- doomgeneric: mouse `EV_REL`+botones; PCM `/dev/audio` sin `-nosound`; smoke con
  tags mouse/audio/`AUDIO_WRITE` y SB16.
- ESC PS/2 → `0x1b` para BusyBox `vi`.
- TinyCC `--tccdir=/lib/tcc`; inject exige `libtcc1.a`/`libc.a`/`crt*`.
- Docs: [`../testing/DOOM_FASE55D.md`](../testing/DOOM_FASE55D.md).

### Captura BusyBox matrix (2026-07-28)

- Drain hasta EOF + needles streaming; ver [`../testing/BUSYBOX_MATRIX.md`](../testing/BUSYBOX_MATRIX.md).

### Límite kernel / userspace (2026-07-25)

- Hermano público **[ISD](https://github.com/IRodriguez13/ISD)**.
- Acoplamiento: [`USERSPACE.md`](USERSPACE.md) / [`../USERSPACE.md`](../USERSPACE.md).
- Eliminados del kernel: `debug_bins/`, `kernel/init.c` (dbgshell), Kconfig
  `KERNEL_DEBUG_SHELL` / `DEBUG_BINS*`. Boot solo `kexecve("/sbin/init")`.
- Detalle canónico en el CHANGELOG inglés.

### Banner portable / SB16 / Class B / desk (2026-07-23)

- `ir0_boot_serial_ready()` — mismo banner en toda ISA; ARM64 early con
  `IR0_FREESTANDING_BOOT`; SB16/Class B/desk como en canónico EN.

### Higiene klog / KTM (2026-07-21)

- Hub klog `[ts] [LEVEL] [COMP]`; `ASSERT_BATCH`; `KTM_SERIAL_VERBOSE` default n.
- Autokill: stderr QEMU → `*.qemu-stderr`.
- runit: `ir0_smoke_tag` + hostshare/pause.
- Regla `ir0-version-stamp.mdc` en `ai_driven_dev/rules/`.

---

## [0.0.1] — 2026-06-23 — baseline estable + hardening cerrado

### Documentación

- **`STABLE.md`** — checklist 0.0.1: lo que estaba en desarrollo ahora estable, prueba QEMU (serial + GTK), no-objetivos explícitos.
- **`ROADMAP.md`**, **`HARDENING.md`**, **`README.md`** — alineados con H1–H6 y alcance 0.0.1.
- **`make health`** — incluye `kernel-text-budget`.

### Hardening H1–H6

Split syscalls (86 L glue), FASE en `fase_audit.c`, facades sin drivers en `includes/ir0/`, devfs read unificado, budget `.text` ~815754 B.

### Baseline release (sign-off mantenedor)

Cerrado para 0.0.1: **runit**, **BusyBox**, **TinyCC**, **COW**, **lazy alloc**, smokes T1, path T2 fb/input/Doom GUI.

### Validación

29 ktests, 12 host tests, arch-guard, build-matrix-min, kernel-text-budget — OK.

Detalle completo en [`../CHANGELOG.md`](../CHANGELOG.md) sección `[0.0.1]`.

---

## [0.0.1-pre] — 2026-06-17 y oleadas previas

Ver changelog EN para wait4 NULL, KTM panic site, FAT16 MVP, ARCH-1 parcial, etc.
