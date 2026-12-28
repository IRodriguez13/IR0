<!-- IR0 AI dev rule: ir0-source-layout -->
<!-- alwaysApply: true -->
<!-- description: Cada subsistema guarda sólo código genérico, en subdirectorios por responsabilidad; lo de ISA vive en arch/ detrás de fachadas con nombres de Linux -->

# IR0 — Layout del árbol: genérico vs arquitectura

Criterio del mantenedor para todo el kernel. Complementa
`ir0-api-public-private.md` (capas y nombres de fachadas),
`ir0-scale-within-patterns.md` (los patrones se hacen cumplir con guards) e
`ir0-arm64-rpi5-x86-regression-gate.md`.

## Sólo código genérico en los subsistemas

- `kernel/`, `mm/`, `fs/`, `net/`, `sched/`, `ipc/`, `drivers/` (incluye
  `drivers/sound/` y `drivers/block/`), `ktm/`, `lib/` e `includes/ir0/`
  contienen **sólo código genérico**.
- Lo específico de una ISA vive en `arch/<isa>/` (`.c`, `.S`, `.asm`, headers
  en `arch/<isa>/include/asm/`): asm inline, atomics o spins hechos a mano,
  barreras de CPU, registros, formatos de tablas de páginas, instrucciones de
  TLB, acceso a registros de la MMU.
- El código genérico llama una fachada con nombre simple de Linux
  (`<ir0/atomic.h>`, `cmpxchg`, `ir0_spinlock_t`, `smp_mb`, `switch_to`,
  `flush_icache_range`). La fachada incluye `<asm/...>` y cada ISA elige su
  implementación.
- Cuando todas las ISAs se implementarían igual (p. ej. atomics sobre los
  builtins del compilador), un respaldo genérico en `includes/asm-generic/`
  es válido, como `asm-generic` en Linux; cada `arch/<isa>/include/asm/`
  lo selecciona y documenta por qué alcanza.

```text
❌ BAD:  mm/reclaim.c: if (__atomic_test_and_set(&active, __ATOMIC_ACQUIRE))
❌ BAD:  drivers/x.c:  __asm__ volatile("" ::: "memory");
✅ GOOD: mm/reclaim/reclaim.c: if (test_and_set_bit_lock(0, &reclaim_active))
✅ GOOD: drivers/x.c:  barrier();
```

## Subdirectorios por responsabilidad

- Cada subsistema se organiza en subdirectorios atómicos de archivos
  relacionados; cada archivo tiene relación con su subdirectorio. Ejemplo
  (`mm/`):

  | Subdirectorio | Responsabilidad |
  |---------------|-----------------|
  | `mm/alloc/` | marcos físicos (PMM), política de asignación, heap del kernel |
  | `mm/boot/` | inventario de memoria del firmware y entrega al PMM |
  | `mm/fault/` | política de page faults (demand-zero, COW, SIGSEGV) |
  | `mm/paging/` | walker de tablas, identity maps, pool de tablas, TLB |
  | `mm/uaccess/` | `access_ok` / `copy_*_user` |
  | `mm/reclaim/` | registro de reclaimers y OOM killer |
  | `mm/swap/`, `mm/shmem/`, `mm/nommu/` | swap, memfd, política sin MMU |

  En cada filesystem (`fs/<nombre>/`), los mismos archivos, sólo los que
  necesita: `super.c` (montar, opciones, tablas), `balloc.c` (bloques e inodos
  libres), `inode.c` (inodos y atributos), `namei.c` (nombres), `dir.c`
  (entradas), `file.c` (contenido), `xattr.c`. Guía:
  `Documentation/filesystems/writing-a-filesystem.md`.

  Y `kernel/`:

  | Subdirectorio | Responsabilidad |
  |---------------|-----------------|
  | `kernel/process/` | ciclo de vida: registro, create, fork, exit, wait, credenciales, límites y sus syscalls (`syscalls.c`) |
  | `kernel/signals/` | entrega, frame de usuario, acción por defecto, trampolín, syscalls de señales y su hook de diag |
  | `kernel/main.c` | `kmain()`: el orden de arranque de cada subsistema, una llamada por paso (único archivo suelto de `kernel/`, decisión Q11; lo hace cumplir `[kernel-loose-files]`) |
  | `kernel/boot/` | pasos de arranque que llama `kmain()`, parámetros, cmdline, rootfs base, handoff a init |
  | `kernel/panic/` | BUG/OOPS, panic y descripción neutral de faults |
  | `kernel/irq/` | tabla portable de IRQs y trabajo al volver a usuario desde una IRQ |
  | `kernel/futex/` | colas de futex y sus syscalls (robust list incluida) |
  | `kernel/time/`, `kernel/power/` | esperas de reloj, contadores y los syscalls de tiempo (nanosleep incluido); apagado y reboot |
  | `kernel/kexec/` | `kexec_load` y el salto a la imagen cargada (como execve, para el kernel) |
  | `kernel/entry/` | tabla y dispatch de syscalls (`syscalls_init()`) y los prototipos de los handlers (`syscalls.h`); los syscalls viven con su dueño (Q2) |
  | `kernel/sys/` | información del sistema: los campos de `uname(2)` (`utsname.c`); Linux tiene `uname`/`sethostname` en `kernel/sys.c` |

  Los helpers puros de biblioteca viven en `lib/` (nivel superior, como en
  Linux): hoy `lib/strerror.c` con su header `<ir0/strerror.h>`.
  Lo multi-CPU vive en `smp/` (nivel superior); las tablas de fds y
  `struct file` en `fs/`; `execve(2)` y la carga de ELF también en `fs/`
  (`exec.c`, `binfmt_elf.c`,
  `exec_environ.c` y `exec_vdso.c`, decisión Q6; las páginas del vDSO de
  cada ISA siguen en `arch/<isa>/` detrás de `<ir0/vdso.h>`); `mm_struct` y el espacio de direcciones del proceso en `mm/`; los
  registros de drivers en `drivers/core/`.
- El nivel superior del subsistema queda para lo transversal (p. ej.
  `mm/diag.c`, los hooks de `<ir0/mm_diag.h>`).
- Los headers privados (`*_internal.h`) viajan con sus archivos. Entre
  subdirectorios se incluyen con la ruta completa (`<mm/paging/paging_internal.h>`).
- Mover archivos es un commit propio de **pure move**: mismo orden de enlace,
  objetos stripped idénticos en x86_64 y arm64 (salvo `__FILE__`,
  `__LINE__` y `IR0_BUILD_DATE`, verificados por desensamblado). Después
  `python3 scripts/include_prune.py` sobre los archivos movidos.
- Al mover, se actualizan en el mismo commit: listas de objetos del
  `Makefile`, `scripts/make/*.mk`, `scripts/kconfig/subsystems.json`,
  `tests/host/Makefile`, globs y ledgers de `scripts/architecture_guard.py`;
  la documentación que cita las rutas, en un commit de docs aparte.

## Enforcement

- `scripts/architecture_guard.py` `[no-raw-atomics]`: rechaza `__atomic_*`,
  `__sync_*` y `asm`/`__asm__` fuera de `arch/` y de
  `includes/asm-generic/atomic.h`, con auto-test de violación inyectada. Su
  ledger de excepciones (`RAW_ATOMIC_LEDGER`) está vacío y sólo se achica.
- `[isa-named-header]`: rechaza headers bajo `includes/` cuyo path nombra una
  ISA (`*_x86_64.h`, `*_arm64.h`, `x86/`); el layout de cada ISA va en
  `arch/<isa>/include/asm/` con nombre neutro y se incluye como `<asm/...>`.
- `[no-syscall-stubs]`: rechaza asm inline que entra al kernel (`syscall`,
  `sysenter`, `int $0x80`, `svc #0`) fuera de `arch/` y de los árboles de
  userspace (`userspace/`, `setup/pid1/`, `tests/selftests/`,
  `tests/conformance/`, `scripts/linux_abi/workloads/`).
- `[legacy-pc-io]`: el PC es una plataforma, no una rama. Rechaza
  `#if`/`#ifdef`/`#define` con `IR0_LEGACY_PC_IO` u otro switch de PC y el
  port I/O (`inb`/`outb`/…, `io_wait`) fuera de `arch/x86-64/` y de los
  fuentes que lista `scripts/make/platform/pc.mk`. Cada ISA nombra su
  plataforma (`PLATFORM_x86-64 := pc`, `PLATFORM_arm64 := dt`) y el build
  incluye un único `scripts/make/platform/<plataforma>.mk`.
- `[portable-no-isa-asm]`, `[portable-no-register-names]` y
  `[paging-neutral-root]` cubren mnemónicos, registros y vocabulario x86 en
  código común.
- `[domain-isolation]`: un dominio es un núcleo más miembros independientes.
  Hoy `fs/`: cada filesystem vive en `fs/<nombre>/` con su
  `scripts/make/fs/<nombre>.mk` y no incluye headers de otro, no usa
  símbolos que otro define ni prueba su `CONFIG_ENABLE_FS_*`; el núcleo VFS
  (archivos directamente en `fs/`, `scripts/make/fs.mk`) no prueba ningún
  `CONFIG_ENABLE_FS_*`: los filesystems se registran en
  `vfs_builtin_filesystems[]`, que arma el build. Sin ledger; auto-test de
  violación inyectada. `net/` y `drivers/` se suman con un `DomainSpec`.
- `[kernel-loose-files]`: `kernel/main.c` es el único `.c`/`.h`/`.S`/`.asm`
  directamente en `kernel/`; lo demás va a un `kernel/<responsabilidad>/`, a
  `lib/` o a su subsistema dueño. Cada subdirectorio de `kernel/` figura en
  `KERNEL_SUBDIRS` con su razón (Q11: `boot` sin `init/` porque queda
  `kernel/main.c`; `futex`, `irq`, `power`, `printk`, `time` como en Linux;
  `kexec` por decisión; `sys` por `kernel/sys.c`); uno nuevo sin razón se
  rechaza. Sin ledger; auto-test de violación inyectada.
- Los syscalls viven con su dueño (Q2): `fs/<x>_sys.c`, `mm/<x>_sys.c`,
  `mm/swap/swap_sys.c`, `net/socket_sys.c`, `kernel/<dueño>/syscalls.c`,
  `kernel/time/time_sys.c`. `kernel/syscalls/` no existe;
  `SYSCALL_SOURCES` del guard les aplica los chequeos de syscalls.
- `[userspace-agnostic]` (UPROG-1): el kernel no sabe qué programa de
  userspace corre. Rechaza nombres de programas (shells, init y
  supervisores, logins, editores, programas gráficos, utilidades de red,
  compiladores, la libc) en código, comentarios y strings de los árboles
  del kernel (sin `ktm/mocks/` ni `includes/uapi/`). La
  lista vive en `tests/tools/smp_entry_gate/userspace_programs.txt` y los falsos
  positivos revisados en `userspace_programs_ledger.txt` (sólo se achica);
  el criterio 2 de `make smp-entry-gate` usa el mismo escaneo. Coincidencia
  por palabra completa (`ash` no toca `hash`, `ping` no toca `mapping`);
  auto-test de violación inyectada. El comentario cita la regla de Linux
  (POSIX, man page, archivo de Linux), no el programa.
- Un hallazgo de layout que no tiene guard es deuda: se anota y se automatiza.
