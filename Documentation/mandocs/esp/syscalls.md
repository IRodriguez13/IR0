# Capa de syscalls de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.1 |
| Fase IR0 | T0–T1 |
| Estado | stable |
| Depende de | vfs, process, memory |
| Página man | IR0-syscalls (sección 7) |
| Fuentes principales | `kernel/entry/syscall_dispatch.c`, `fs/{open,rw,meta,dirent,path,io,epoll}_sys.c`, `net/socket_sys.c`, `drivers/tty/tty_io.c`, `arch/x86-64/asm/syscall_*.asm`, `includes/ir0/syscall*.h`, `mm/uaccess/paging_uaccess.c` |

## 1. Visión general

Los programas de usuario alcanzan el kernel mediante syscalls numeradas al estilo
Linux en x86-64. La entrada es la instrucción **`syscall`**;
`int $0x80` toma los números de i386 (sección 2.1). El despacho está
centralizado en `syscall_dispatch()` con una tabla de handlers `__NR_*` que
llena `syscalls_init()` (`syscall_dispatch.c`). Los handlers viven en archivos
por dominio bajo their owner (`fs/<x>_sys.c`, `mm/<x>_sys.c`, `net/socket_sys.c`, `kernel/process/syscalls.c`, ...).

## 2. Arquitectura interna

### 2.1 La ABI de 32 bits

`int $0x80` usa `ia32_syscalls[]` (`arch/x86-64/sources/ia32_syscall.c`), la
tabla de Linux `syscall_32.tbl`, con el mismo despachador. Una entrada es la
identidad del handler nativo y, si hace falta, una función que adapta los
argumentos. Una estructura en memoria de usuario la convierte la única función
que la copia, que consulta `in_compat_syscall()` (`<ir0/compat.h>`). Lo que aún
no se convierte es `-ENOSYS`. Las estructuras de las llamadas de sockets están
en `net/compat.c`, las de IPC de System V e `ipc(2)` en `ipc/compat.c`,
`statfs` y los locks de `fcntl` en `fs/compat.c`. `TIME32()` marca las llamadas
cuyos tiempos tienen segundos de 32 bits; `struct timeval` y `struct rusage` los tienen siempre
(`copy_longs_to_user()`). `SYSCALL` y `SYSENTER` de
32 bits están cerrados: no hay vDSO de 32 bits.

Un handler puesto con el `rt_sigaction` de 32 bits corre como código de 32 bits
sobre un marco de i386 (`arch/x86-64/sources/signal_ia32.c`). Tiene que dar
`SA_RESTORER`, como hacen las bibliotecas de C cuando falta `AT_SYSINFO_EHDR`:
sin él vuelve al código del marco, en una pila no ejecutable, y es `SIGSEGV`.

Un ELF de 32 bits pasa por el cargador de `fs/binfmt_elf.c`, con las cabeceras
ensanchadas por `fs/elf32.rs`. `mm->task_size` limita todo mapeo de su programa,
sea cual sea la ABI de sus llamadas.

Su core dump es un ELF de 32 bits con las notas de i386, y `/proc/<pid>/auxv`
tiene sus palabras. `PTRACE_GETREGSET` da a un tracer de cualquier ABI los
registros del código que corre, 68 bytes en i386; `PTRACE_GETREGS`, los de la
ABI del tracer (`compat_core_gregs()`).

### 2.2 Piezas

| Pieza | Rol |
|-------|-----|
| `syscall_insn_entry_64.asm` | insn syscall Linux: rdi, rsi, rdx, r10, r8, r9; kstack 8 KiB |
| `syscall_dispatch` | Chequeo de límites, lookup en tabla, invocar handler |
| `init_syscall_table` | Conecta `__NR_*` → `wrap_sys_*` (incluye familia socket) |
| `fs/{open,rw,meta,dirent,path,io,epoll}_sys.c` | Enrutamiento open/read/write/stat/path |
| `socket_syscalls.c` | socket/bind/listen/accept/connect/send/recv/socketpair |
| `copy_user.c` | Chequeos de rango user + copia consciente de directorio |

**Modelo de FD (`process.h`):**

```text
  fd_table[MAX_FDS_PER_PROCESS=64]
    path[256], flags (IR0_O_*), vfs_file*, offset
    is_pipe, pipe_end, is_devfs, dev_device_id
  stdio 0–2 → /dev/stdin, /dev/stdout, /dev/stderr
```

## 3. Flujo de datos

```text
  userspace insn syscall
        │
        ▼
  syscall_insn_entry_64.asm  (guardar frame, kstack)
        │
        ▼
  syscall_dispatch(nr, args...)
        │
        ├─ __NR_open ──► sys_open (fs/open_sys.c)
        │                    ├─ /proc → pseudo_bind_file_fd
        │                    ├─ /sys  → pseudo_bind_file_fd
        │                    ├─ /dev  → ruta devfs
        │                    └─ else  → vfs_open
        ├─ __NR_read/write ──► rama por tipo fd (devfs/sysfs/pipe/vfs)
        ├─ __NR_mmap/brk ──► mm + paging
        └─ nr desconocido ──► -ENOSYS
        │
        ▼
  retorno (convención errno negativo)
        │
        ▼
  sysret / iretq
```

**`copy_from_user` / `copy_to_user`:**

Contrato canónico: [`Documentation/esp/uaccess.md`](../../esp/uaccess.md)
(inglés: [`uaccess.md`](../../uaccess.md)).

1. Si proceso `KERNEL_MODE` (solo dbgshell / embebido): bypass `memcpy`.
2. Si no, la copia (`copy_*_user`, `strncpy_from_user`) valida la ventana ISA.
3. Copiar vía `copy_*_region_in_directory(process_pgd(current), …)` (COW-safe).
4. Nunca `load_page_directory` + `memcpy` crudo a VA user — clasifica como
   `KERNEL_UACCESS_FAULT` y falla `arch-guard` en signals/syscalls P0.

## 4. Responsabilidades

- ASM de entrada: preservar ABI, capturar frame syscall para resume fork/signal.
- Dispatch: rechazar `nr >= __NR_syscall_max` con `-ENOSYS`.
- Handlers: traducir flags Linux antes de VFS; nunca pasar `O_*` Linux crudos a `vfs_open`.
- Capa FS: enrutar rutas pseudo antes de VFS (ver IR0-vfs).

## 5. Límites del subsistema

- `kernel/` tiene un solo archivo suelto, `kernel/main.c`; el código de syscalls
  va al archivo de syscalls de su subsistema dueño (Q2).
- Sin `#include <drivers/...>` en rutas syscall portables (architecture_guard).
- Syscalls de socket cableadas (`socket_syscalls.c`): stream **AF_UNIX** +
  `socketpair`, y **AF_INET** `SOCK_STREAM` al camino TCP wire. Otros
  dominios/tipos siguen con `-ENOSYS` / `-EAFNOSUPPORT`. Ver `IR0-net` e
  `IR0-ipc`.

## 6. Relaciones con otros subsistemas

| Vecino | Interacción |
|--------|-------------|
| VFS | `vfs_*` solo para rutas montadas |
| Process | `process_get_current()`, tabla fd, estados block/wake |
| MM | mmap/brk/mprotect; copy_user usa PML4 del proceso |
| Scheduler | block → `PROCESS_BLOCKED`; idle poll despierta |
| Console | `__NR_console_*` dedicados, syscalls keymap |

## 7. Mapas visuales

```text
  ring 3                    ring 0
  ┌──────────┐             ┌─────────────────┐
  │ musl     │  syscall    │ tabla dispatch  │
  │ __NR_*   │────────────►│ wrap_sys_*      │
  └──────────┘             └────────┬────────┘
                                    │
                    ┌───────────────┼───────────────┐
                    ▼               ▼               ▼
               fs_syscalls      process/mm      console/...
```

## 8. Invariantes importantes

1. Retornar errno negativo a userspace; valores positivos son payloads de éxito (p. ej. fd, pid).
2. `MAX_FDS_PER_PROCESS = 64`; escaneo desde fd 3 para nuevas aperturas.
3. Copias user nunca usan suposición de CR3 global para otras tareas.
4. `poll`: máx. 32 fds, 16 waiters concurrentes (`MAX_POLL_NFDS`, `MAX_POLL_WAITERS`).
5. `openat`: solo `AT_FDCWD` soportado en el subconjunto actual.

## 9. Consejos de depuración

Tags: `[FASE50C][OPEN]`, logs de traducción de flags desde `ir0_open_flags_log_translation`.

- `-ENOSYS`: comprobar cableado `init_syscall_table` vs musl `__NR_*`.
- `-EFAULT`: rango copy_user o página user no mapeada.
- `-EINVAL` en open: flags Linux no traducidos a `IR0_O_*`.

Referencia: tabla syscalls x86-64 Linux, musl `arch/x86_64/syscall_arch.h`.

## 10. Hoja de ruta futura

- `sys_reboot`: POWER_OFF usa ACPI PM1a + DSDT `_S5_` SLP_TYP si existe;
  `LINUX_REBOOT_CMD_KEXEC` → `REBOOT_KEXEC_LOADED` si hay `kexec_load`, si no `REBOOT_KEXEC_STUB`;
  `LINUX_REBOOT_CMD_SW_SUSPEND` → `SYSTEM_S3_ENTER` + soft `SYSTEM_S3_RESUME_OK`.
- `sys_kexec_load` (246): hasta 4 segmentos en RAM kernel; payload mágico `IR0KEXEC` para smoke.
- Llevar las implementaciones de syscalls a su subsistema dueño (Q2); sólo la
  entrada y el dispatch quedan en un directorio común.
- Resolución fd completa `openat`/`*at`.
- Opciones socket / datagram / profundidad TCP Internet (ver techo en `IR0-net`).
- ARM64: `syscall_entry_arm64` retorna -1 (stub).
