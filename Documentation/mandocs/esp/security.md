# Seguridad y credenciales de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.2 |
| Fase IR0 | T0–T1 |
| Estado | stable |
| Depende de | process, vfs, syscalls |
| Página man | IR0-security (sección 7) |
| Fuentes principales | `kernel/process/credentials.c`, `fs/binfmt_elf.c`, `includes/ir0/process.h`, `fs/permissions.c`, `fs/vfs_namei.c`, `includes/ir0/cred.h` |

> **Última verificación:** 2026-07-25

## 1. Visión general

IR0 usa un modelo Unix de credenciales: `uid`/`gid` real, efectivo y guardado
por proceso, grupos suplementarios, `umask` y comprobaciones de ruta vía IDs
efectivos. No hay conjunto de capabilities Linux.

La elevación de privilegios es **política de userspace**, no un servicio del
kernel: el kernel aplica los bits set-user-ID/set-group-ID en `execve` y el
userspace de producto (`ISD`) trae **OpenDoas** con
`permit persist :wheel as root`. La syscall específica `sudo_auth` (404) y sus
contraseñas hardcodeadas se eliminaron; el número queda retirado en
`arch/x86-64/include/uapi/asm/unistd_ir0.h` (vía `<ir0/syscall_linux.h>`).

## 2. Arquitectura interna

| Pieza | Rol |
|-------|-----|
| `credentials.c` | `ir0_current_cred` |
| `permissions.c` | `generic_permission` |
| `process_t` | uid, gid, euid, egid, `suid`, `sgid`, `groups[]`, `ngroups`, `no_new_privs`, umask |
| `elf_loader.c` | bits set-id en exec, `AT_SECURE` en auxv |
| VFS | comprobaciones traverse, política chmod/chown/mount |
| Syscalls | get/set{res}uid/gid, setgroups, umask, chmod, chown, access, `PR_SET_NO_NEW_PRIVS` |

**Base de cuentas:** `/etc/passwd`, `/etc/shadow` (modo 0600) y `/etc/group`
reales, generados por el árbol de userspace. Los hashes son SHA-512 `crypt(3)`;
no hay contraseñas en el código del kernel.

## 3. Flujo de datos

**Comprobación acceso a fichero:**

```text
  open/stat/access path
       → vfs_stat / vfs_permission (path walk)
       → generic_permission(ir0_current_cred(), st, mode)
       → bits rwx de owner, si no de group (egid o suplementario), si no other
       → euid==0 salta lectura/escritura/búsqueda; exec necesita un bit x
```

**Elevación (exec set-id):**

```text
  execve(/usr/bin/doas)          ← modo 4755, dueño root
       → elf_loader lee st_mode
       → ¿no_new_privs?  → ignora los bits set-id
       → S_ISUID → euid = st_uid (suid conserva el id real para setresuid)
       → AT_SECURE = 1 en auxv
       → doas autentica al llamador contra /etc/shadow y verifica :wheel
```

Mapa ASCII:

```text
  syscall ──► ir0_current_cred() ──► euid/egid
                      │
                      ▼
              stat + generic_permission
                      │
                      ▼
              backend VFS (minix/tmpfs también aplican)
```

## 4. Responsabilidades

- VFS: `check_dir_traverse` exige execute en cada componente de path (no root).
- VFS: un nombre nuevo (`may_create`) exige escritura y búsqueda en el padre;
  borrarlo o renombrarlo (`may_delete`) también, y en un directorio sticky (+t)
  sólo el dueño del fichero, el dueño del directorio o root pueden (EPERM).
  Listar un directorio exige lectura sobre él.
- chmod: root o dueño del fichero en syscall + frontera VFS.
- chown: solo root en VFS; backend minix también solo root.
- mount/umount: credencial root requerida.

## 5. Límites del subsistema

- La autenticación y la política de elevación viven en userspace
  (`ISD`), no en el kernel: el kernel solo aporta syscalls de
  identidad, exec set-id, `/proc/[pid]/stat` y comprobación de permisos.
- Sin PAM ni capabilities.

## 5a. seccomp

`kernel/process/seccomp.c` (Linux `kernel/seccomp.c`): `seccomp(2)`, y
`prctl(2)` con `PR_SET_SECCOMP`. Un modo es para siempre: fork y clone lo
copian y execve lo conserva. Los programas BPF clásicos vienen de espacio de
usuario, así que los verifica y ejecuta Rust: `lib/cbpf.rs`, que también usan
los filtros de sockets, y `kernel/process/seccomp_bpf.rs` para lo que un filtro
puede cargar.

- Una tarea sin filtro no paga nada: `do_syscall()` tiene una sola prueba de
  `process_t.syscall_work`, la misma para un trazador y para seccomp.
- Se ejecutan todos los filtros de la tarea y cuenta la acción menos permisiva.
  El número y los argumentos son los del marco, tras la parada del trazador, y
  `arch` distingue las llamadas i386 de un programa de 64 bits.
- Instalar uno requiere `no_new_privs`, o `CAP_SYS_ADMIN` en el espacio de
  nombres de usuario de la tarea. Si no, se podría engañar a un programa
  set-user-ID.
- `SECCOMP_RET_TRACE` pregunta al trazador (`ptrace_report_seccomp()`); los
  filtros se ejecutan otra vez sobre la llamada que deja.
- `SECCOMP_FILTER_FLAG_TSYNC` escribe los filtros de los otros hilos con el
  lock del registro tomado; `fork_link_child()` también los copia con él.
- `SECCOMP_RET_USER_NOTIF` (`seccomp_notify.c`): la tarea de la llamada espera
  en su propia pila la respuesta del oyente, un fichero. `notify_lock` cubre esa
  lista, y quien completa una espera lo tiene. `users` de un filtro son las
  tareas que aún pueden hacer una llamada; `refs`, también su oyente.

- `PTRACE_O_SUSPEND_SECCOMP` (`ptrace_suspends_seccomp()`): ningún filtro se
  ejecuta, ni el modo estricto, mientras el trazador tiene la opción. Pide
  `CAP_SYS_ADMIN` y un trazador sin filtros; también `PTRACE_SECCOMP_GET_FILTER`
  y `_METADATA`, que devuelven el programa como se instaló.

No está: `/proc/sys/kernel/seccomp`.

## 6. Relación con otros subsistemas

| Vecino | Interacción |
|--------|-------------|
| VFS | todas las operaciones de path |
| Process | herencia cred en spawn/fork |
| Syscalls | syscalls identidad y permisos |
| ISD | login/getty, `passwd`, OpenDoas; `smoke-setuid-exec`, `smoke-passwd`, `smoke-doas` |

## 7. Mapas visuales

```text
  sujeto (euid,egid) ──► objeto (st_uid,st_gid,mode)
              │
              ├─ root → permitir
              └─ else → coincidencia triple rwx
```

## 8. Invariantes importantes

1. `ROOT_UID`/`ROOT_GID` = 0; spawn predeterminado sin padre usa root + umask 0022.
2. `ir0_current_cred()` sin proceso devuelve stub root de arranque.
3. Sin comprobaciones `CAP_*` en ningún sitio.
4. `no_new_privs` se hereda en fork y desactiva los bits set-id en exec.
5. Los ficheros nuevos toman el uid/gid **efectivo** del creador (POSIX), que es
   lo que hace que el fichero de timestamp de persist de doas pase su
   comprobación de propiedad.
6. `vfs_utimens` despacha al backend; MINIX guarda `i_time` en segundos.
7. Las entradas de directorio MINIX v1 limitan los nombres a 14 bytes: centinelas
   como `/etc/ir0-noroot` deben respetar ese límite o se truncan en silencio.
8. ACLs no implementadas.

## 9. Consejos de depuración

- Comandos debug `whoami`, `id` muestran ids efectivos.
- `-EACCES` en traverse: falta execute en componente directorio.
- `-EACCES` en unlink/rename/create: falta escritura o búsqueda en el directorio padre.
- `-EPERM` en unlink/rename: directorio sticky y el llamador no es dueño ni del fichero ni del directorio.
- `-EPERM` en mount/chown: necesita euid root.

## 10. Roadmap futuro

- Conjunto capabilities.
- ACLs en tmpfs/minix (notado en IR0-vfs §10).
- Permisos de envío de señales.
- Namespaces — no planificado.

Ver: `IR0-vfs`, `IR0-process`, `IR0-syscalls`.
