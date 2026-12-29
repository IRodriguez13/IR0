# Modelo de procesos de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.1 |
| Fase IR0 | T1 |
| Estado | stable |
| Depende de | scheduler, memory, syscalls, elf_loader |
| Página man | ir0-process (sección 7) |
| Fuentes principales | `kernel/process.c`, `includes/ir0/process.h`, `fs/exec.c`, `fs/binfmt_elf.c`, `kernel/process/credentials.c` |

## 1. Visión general

Un **proceso** envuelve un `task_t` planificable, tablas de páginas de usuario
aisladas (excepto idle), tabla fd, credenciales, cwd, estado de señales y lista
mmap. Las rutas de creación incluyen **spawn** (espacio de direcciones nuevo),
**fork** (copia completa de memoria) y **exec** (reemplazo de imagen). Userspace
POSIX musl depende de fork/execve y wait4.

## 2. Arquitectura interna

**Aspectos destacados de `process_t`:**

```text
  task_t task          (offset 0 — contrato ASM)
  page_directory, owns_page_directory
  fd_table[64]
  cwd[256], comm[16]
  uid/gid/euid/egid/umask
  mmap_list
  signal_pending, signal_handlers[], signal_mask
  syscall_frame (pt_regs de la syscall en curso)
  state: READY | RUNNING | BLOCKED | ZOMBIE
```

| API | Archivo | Uso |
|-----|---------|-----|
| `spawn_user` | process.c + elf_loader | Proceso ELF nuevo |
| `fork_process_create` | process.c | fork POSIX |
| `exec_replace_current` | elf_loader.c | execve in-place |
| `kexecve` | elf_loader.c | Carga iniciada por kernel |

### ptrace

`kernel/process/ptrace.c` (Linux `kernel/ptrace.c`). Una tarea trazada
tiene un `struct ptrace_state` (`includes/ir0/ptrace.h`) con el tgid de su
tracer.

| Parada | Dónde | Estado que recibe el wait del tracer |
|--------|-------|--------------------------------------|
| entrega de señal | `get_signal()` toma cada señal antes; la señal con que el tracer reanuda vuelve a la cola | `sig << 8 \| 0x7f` |
| entrada / salida de syscall (`PTRACE_SYSCALL`) | `syscall_dispatch()` / `exit_to_user_mode()`; número y argumentos se releen tras la parada de entrada | `SIGTRAP` (`\| 0x80` con `PTRACE_O_TRACESYSGOOD`) |
| exec | `exec_enter()` (`fs/exec.c`) tras un execve exitoso | `PTRACE_EVENT_EXEC` con `PTRACE_O_TRACEEXEC`, si no `SIGTRAP` |
| fork / vfork / clone | `exit_to_user_mode()`; vfork en `vfork_process()`, y luego `PTRACE_EVENT_VFORK_DONE` | `PTRACE_EVENT_FORK`/`VFORK`/`CLONE` con `PTRACE_O_TRACEFORK`/`VFORK`/`CLONE`; mensaje: el pid del hijo |
| hijo nuevo trazado | `ret_from_fork_to_user()`, antes de su primera instrucción | `SIGSTOP`; `PTRACE_EVENT_STOP` si es seized |

wait toma a un tracee como hijo de su tracer y reporta sus paradas sin
`WUNTRACED`. Los registros salen del syscall frame de la tarea
(`PTRACE_GETREGSET` `NT_PRSTATUS`, en x86 `PTRACE_GETREGS`); la memoria
pasa por `access_process_vm()` con `FOLL_FORCE`: las páginas se cargan
como las cargaría el tracee, y escribir código o datos de solo lectura va a
una copia privada (breakpoints). Un hijo queda trazado también cuando
el tracer del padre sigue su tipo (señal de salida `SIGCHLD`: fork; otra:
clone) o lo pide `CLONE_PTRACE`; `CLONE_UNTRACED` lo impide. Falta:
`PTRACE_SINGLESTEP`, regsets de FP, `PTRACE_INTERRUPT`/`LISTEN` y el
wait del tracer sobre un no-hijo que termina.

### Namespaces

`kernel/nsproxy/nsproxy.c` (Linux `kernel/nsproxy.c`): cada tarea apunta
a un `struct nsproxy` con contador de referencias
(`includes/ir0/nsproxy.h`) con un namespace de cada tipo; las tareas en
los mismos namespaces lo comparten. `clone(2)`, `clone3(2)` y
`unshare(2)` crean nuevos con `CLONE_NEWUTS`, `CLONE_NEWIPC`,
`CLONE_NEWNS`, `CLONE_NEWPID` y `CLONE_NEWNET`; todos requieren
`CAP_SYS_ADMIN`.

| Tipo | Dónde | Qué es propio del namespace |
|------|-------|-----------------------------|
| UTS | `kernel/sys/utsname.c` | nodename, domainname |
| IPC | `ipc/namespace.c`, `ipc/mqueue.c` | las colas de mensajes, los conjuntos de semáforos y los segmentos de memoria compartida System V (un segmento adjuntado conserva su namespace); las colas de mensajes POSIX y los límites de `/proc/sys/fs/mqueue`, que muestra un montaje `mqueue` del namespace |
| mount | `fs/vfs_mount.c`, `fs/pnode.c` | la tabla de montajes, `/proc/<pid>/mounts`, `mountinfo`; los montajes y desmontajes se propagan entre pares y a los esclavos |
| pid | `kernel/process/pid_namespace.c` | los números: `task.pid` es el inicial, `pid_nrs[]` los de los niveles de abajo; cada syscall traduce al número del llamador; `si_pid` es el número propio del emisor, 0 para un receptor que no lo ve; `/proc` muestra el de quien lo montó |
| red | `net/net_namespace.c`, `net/netns.rs` | dispositivos (lo empieza apagado), direcciones, rutas, vecinos, puertos y sockets, nombres `AF_UNIX` abstractos, ids de puerto y eventos netlink, `/proc/<pid>/net`; `/sys/class/net` muestra los de quien lo montó |

La primera tarea de un pid namespace es su pid 1: adopta los huérfanos
(un subreaper por encima del namespace no adopta ninguno), descarta las
señales sin handler salvo que las bloquee (y salvo `SIGKILL`/`SIGSTOP`
desde un namespace ancestro), y al salir `zap_pid_ns_processes()` mata y
cosecha al resto. `/proc/<pid>/ns/{ipc,mnt,net,pid,pid_for_children,uts}` se
leen como `<tipo>:[inum]`; abiertos o seguidos por `stat(2)` son
archivos nsfs (`fs/nsfs.c`) que `setns(2)` une; con un pidfd y un
conjunto de tipos `CLONE_NEW*` une a la vez los de su tarea. Un
`mount --bind` de uno sobre un archivo, como hace `ip netns add`, conserva
el namespace sin ninguna tarea; uno de montajes no se puede montar en sí
mismo ni en otro más nuevo.

Un socket conserva el network namespace en que se creó, vaya adonde vaya
su dueño. La última tarea, socket, conexión o archivo nsfs de uno lo deja
al hilo `net_rx`, que devuelve sus dispositivos físicos al namespace
inicial y lo libera.

Un pidfd (`kernel/process/pidfd.c`: `pidfd_open(2)`, `CLONE_PIDFD`)
retiene su tarea: es legible cuando la tarea terminó y cuelga cuando fue
cosechada, `waitid(P_PIDFD)` la espera, `pidfd_send_signal(2)` y
`pidfd_getfd(2)` la alcanzan, y su fdinfo muestra `Pid:` y `NSpid:`.

Un montaje o desmontaje en un directorio de un montaje compartido ocurre
en sus pares de todos los namespaces y en sus esclavos (Linux
`propagate_mnt()`, `propagate_umount()`); `mount(2)` acepta `MS_BIND` y
`MS_REC`, que deja afuera los montajes no enlazables. Los pares
comparten un sistema de archivos: la misma ruta del backend es el mismo
lugar bajo cada uno. Las tablas guardan rutas, así que donde el lugar
está ocupado o tapado por un montaje debajo del par no se hace copia.

Un espacio de usuario (`CLONE_NEWUSER`, `kernel/nsproxy/user_namespace.c`,
los mapas en `idmap.rs`) no pide ninguna capacidad para crearse. El kernel
guarda solo ids del espacio inicial; `make_kuid()` y `from_kuid_munged()`
traducen donde uno llega a un programa, según `/proc/<pid>/uid_map` y
`gid_map`. Una tarea tiene todas las capacidades en el espacio que crea y
ninguna afuera:

- `capable()` pregunta sobre el espacio inicial: un control queda cerrado a
  los demás hasta que se cambia por `ns_capable()` con el espacio del objeto:
  la tarea, o el espacio UTS, IPC, de red, de pid o de montajes.
- Sobre un archivo, una capacidad vale si su usuario y su grupo tienen id en
  el espacio (`capable_wrt_inode()`).
- Montajes: tmpfs, proc, sysfs y mqueue. Lo que recibe un espacio de montajes
  con menos permisos no se puede desmontar, mover ni volver escribible ahí, y
  no devuelve nada (`fs/mnt_userns.c`).
- Un mapa se juzga por quién abrió el archivo además de quién lo escribe
  (`struct ns_cred`, el `file->f_cred` de Linux).

Diferencias con Linux: `/proc/sys/user/max_user_namespaces` cuenta los de todo
el sistema, no los de cada usuario; los otros tipos y los montajes no tienen
límite; `devpts` lo monta solo el espacio inicial; un mapa se aplica al
espacio de la tarea al escribirlo, no al abrir el archivo; faltan
`NS_GET_USERNS` y `NS_GET_PARENT`.

Pendiente: `CLONE_NEWCGROUP`, `CLONE_NEWTIME` (`EINVAL`; requiere
una página vDSO por namespace y timers absolutos en sus relojes);
`mq_notify` con `SIGEV_THREAD` (`EINVAL`, requiere un socket netlink) y
`RLIMIT_MSGQUEUE`; un montaje propagado no se apila ni se oculta bajo
otro.

## 3. Flujo de datos

**spawn / kexecve:**

```text
  vfs_open_exec(path), vfs_read_all() → validar ELF64
       → spawn_user → nuevo PML4
       → elf_load_segments (map + copy bajo CR3 kernel)
       → elf_setup_stack (argc/argv/envp)
       → sched_add → retornar pid
```

**fork:**

```text
  sys_fork → fork_process_create (memcpy process_t)
       → fork_child_mm_create (nuevo PML4)
       → copy_process_memory (copia completa, SIN COW)
       → duplicate_fd_table (ref pipes/devfs/vfs)
       → child task.rax = 0, parent obtiene pid
```

**exec:**

```text
  sys_execve → exec_replace_current
       → cargar nuevo ELF en proceso actual
       → process_exec_close_cloexec()
       → en fallo: exec_fail_kill()
```

## 4. Responsabilidades

- La capa process posee ciclo de vida y tabla fd; el scheduler posee transiciones RUNNING/READY.
- ELF loader debe terminar mapeo antes de re-añadir al scheduler.
- Fork debe duplicar lista mmap e incrementar refcounts de objetos compartidos.

## 5. Límites del subsistema

- No planificar procesos user a medio construir.
- Entrega de señales interactúa con frames syscall guardados — captura específica de arch en entrada.
- Pipes IPC viven en tabla fd vía `pipe_t*` en campo `vfs_file`.

## 6. Relaciones con otros subsistemas

| Vecino | Interacción |
|--------|-------------|
| Scheduler | `sched_add/remove`, estado BLOCKED en wait |
| MM | PML4 por proceso, mmap_list, límites brk |
| VFS | resolución cwd, vfs_file en entradas fd |
| Syscalls | fork/exec/wait/kill/signals |
| Credentials | `ir0_current_cred`, syscalls setuid |

## 7. Mapas visuales

```text
  fork                    exec
  parent ──► child         imagen vieja ──► nuevo ELF
  (copia toda RAM)         (mismo pid, nuevos mappings)

  herencia fd:
  spawn: tabla nueva (solo stdio 0-2)
  fork:  duplicar todos los fds + refcount objetos compartidos
  exec:  cerrar FD_CLOEXEC
```

Ciclo de vida:

```text
  spawn/fork ──► READY ──► RUNNING ──► exit ──► ZOMBIE ──► reap
                              │
                              └── block ──► BLOCKED ──► wake ──► READY
```

## 8. Invariantes importantes

1. **Sin COW en fork** — copia completa de memoria (documentado en fuente).
2. `MAX_FDS_PER_PROCESS = 64`.
3. Proceso idle comparte CR3 kernel (`owns_page_directory = 0`).
4. Hijo retorna 0 desde fork vía `task.rax`; parent obtiene pid del hijo.
5. CLOEXEC respetado en exec vía `process_exec_close_cloexec`.
6. **`wait4(pid, NULL, …)`** — el padre puede omitir `status`; el kernel bloquea y reanuda el frame de syscall correctamente.
7. **`wait4` bloqueante (options=0)** — duerme en `process_wait()` sobre su propia pila de kernel; una señal capturada lo termina con `-ERESTARTSYS`. `ret=0` solo con WNOHANG si hay hijos vivos sin zombie.

## 9. Consejos de depuración

- wait4 sobre zombie: asegurar que parent hace reap o init adopta huérfanos.
- Segfault tras exec: comprobar mapeo PT_LOAD y setup de pila.
- Init musl: `make build-init-musl`, luego `make load-init`.

## 10. Hoja de ruta futura

- Fork copy-on-write — **no implementado**.
- Control de jobs / grupos de procesos completo — **no implementado**.
- Lista robust futex — syscall registrada; profundidad limitada.
- Paridad thread clone (`CLONE_VM`) — `sys_clone` parcial.
- Entrega de señales a syscalls bloqueadas — existe ruta guardado de frame; completitud en evolución.

Legado: `Documentation/PROCESSES.md`.
