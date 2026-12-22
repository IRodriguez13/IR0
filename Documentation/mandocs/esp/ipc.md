# IPC y tuberías de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.1 |
| Fase IR0 | T0–T1 |
| Estado | stable |
| Depende de | process, syscalls, scheduler |
| Página man | IR0-ipc (sección 7) |
| Fuentes principales | `fs/pipe.c`, `net/sock_unix.c`, `ipc/sysv_shm.c`, `ipc/sem.c`, `ipc/msg.c` |

## 1. Visión general

IR0 tiene **tuberías** en memoria (`pipe` / `pipe2`), sockets **AF_UNIX** de
flujo y de datagramas con paso de descriptores, y memoria compartida SysV. Las
llamadas, sus errores y sus límites son los de Linux.

## 2. Arquitectura interna

| Mecanismo | Archivo | API |
|-----------|---------|-----|
| Tuberías | `fs/pipe.c` | `pipe_create`, `pipe_read/write`, refcounts |
| AF_UNIX stream y datagrama | `net/sock_unix.c`, `net/socket_sys.c` | socket/socketpair/bind/connect/send/recv, `SCM_RIGHTS`, `SO_PEERCRED` |
| Memoria compartida SysV | `ipc/sysv_shm.c` | shmget/shmat/shmdt/shmctl; un segmento es un objeto shmem, un enlace una región |
| Semáforos SysV | `ipc/sem.c` | semget/semop/semtimedop/semctl; SEM_UNDO compartido por CLONE_SYSVSEM, lo aplica la última tarea que sale |
| Colas de mensajes SysV | `ipc/msg.c` | msgget/msgsnd/msgrcv/msgctl; MSG_EXCEPT, MSG_NOERROR, MSG_COPY |
| Ids, claves y permisos SysV | `ipc/util.c` | lo que comparten los tres (Linux `ipc/util.c`) |
| Syscalls | `fs/io_sys.c` / `net/socket_sys.c` | `sys_pipe`, `sys_pipe2`, familia socket |


## 3. Flujo de datos

**Tubería:**

```text
  sys_pipe2 → pipe_create → fd[read], fd[write] (path "/dev/pipe", is_pipe=true)
  read(fd)  → pipe_read → si vacío: pipe_wait(BLOCKED) → wake en idle poll
  write(fd)  → pipe_write → si falta sitio atómico: pipe_wait(write_need)
                          → pipe_wake_all al escribir / cerrar
  close(fd) → pipe_close_end → EOF lectores cuando writers==0; wake waiters primero
```

Mapa ASCII:

```text
  proceso A                    kernel                     proceso B
      │                    ┌─────────┐                        │
      ├──pipe write───────►│ ring 4K │◄────pipe read───────────┤
      │                    └─────────┘                        │
```

## 4. Responsabilidades

- Tuberías: flujo de bytes, `O_NONBLOCK`/`O_CLOEXEC` en `pipe2`; `-EPIPE` si no hay lectores.
- **Write Linux-strict (2026-09-02):** ≤ `PIPE_BUF` atómico; blocking completa el
  `count`; sin lectores → `SIGPIPE` salvo `SIG_IGN`.
- Fork duplica extremos de tubería con refcount `pipe_acquire_end`.

## 5. Límites del subsistema

- Las tuberías son objetos fd, no un nodo VFS real `/dev/pipe` (solo cadena de path).
- Sin namespaces de IPC: un solo conjunto de ids SysV en el sistema.

## 6. Relación con otros subsistemas

| Vecino | Interacción |
|--------|-------------|
| Process | tabla fd `is_pipe`, `pipe_end`, `vfs_file` guarda `pipe_t*` |
| Scheduler | bloqueo en vacío/lleno; `pipe_wake_check` desde idle |
| Syscalls | read bloqueado puede reanudar vía frame syscall guardado |
| fs_syscalls | ramas read/write antes de VFS |

## 7. Mapas visuales

```text
  pipe2()
     │
     ├─ fd[0] extremo lectura  ──► pipe_t.buf[4096] ◄── fd[1] extremo escritura
     │
  fork: duplica fds + pipe_acquire_end ambos extremos
  exec: FD_CLOEXEC cierra extremos vía process_exec_close_cloexec
```

## 8. Invariantes importantes

1. `PIPE_SIZE = 4096`.
2. `MAX_PIPE_WAITERS = 32`.
4. EOF en read devuelve 0 cuando no quedan writers.
5. Write sin lectores → `-EPIPE`.

## 9. Consejos de depuración

- Tags: `[FASE49][PIPE]`, `[FASE50B][PIPE_WAKE]`, `[FASE48][IPC]`.
- Shell: `cmd_tr` y redirecciones usan tuberías vía syscalls estándar.

## 10. Roadmap futuro

- AF_UNIX: `SOCK_SEQPACKET`, `SO_PASSCRED` y un recolector para sockets que solo se
  referencian entre sí en vuelo (Linux `net/unix/garbage.c`).

Ver también: `IR0-process`, `IR0-syscalls`, `IR0-net`.
