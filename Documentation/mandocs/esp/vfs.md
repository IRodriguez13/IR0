# Sistema de ficheros virtual (VFS) de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.3 |
| Fase IR0 | T0 |
| Estado | stable |
| Depende de | memory, syscalls, filesystems |
| Página man | IR0-vfs (sección 7) |
| Fuentes principales | `fs/vfs_namei.c`, `fs/vfs.h`, `includes/ir0/vfs_backend.h`, `fs/open_sys.c`, `fs/pseudo_fs_registry.c` |

## 1. Visión general

IR0 encamina casi toda la actividad orientada a ficheros del kernel mediante un
**VFS basado en rutas** que elige un backend por **prefijo de montaje más largo**
y despacha operaciones mediante una tabla de funciones `inode_operations`.

Eso es solo la mitad del diseño. En la frontera de syscalls, las rutas bajo
`/proc`, `/sys` y `/dev/` se tratan **antes** de `vfs_open()` en
`fs/open_sys.c`. IR0 actúa como **router en dos etapas**:

1. **Router de syscalls** — fast paths para pseudo filesystems y rangos de fd ABI Linux.
2. **Router VFS** — tabla de montajes + `inode_operations` para montajes reales (`/`, `/tmp`, …).

Este capítulo documenta ambas etapas: `open("/dev/console")` no llama a `vfs_open()`
hoy; `open("/tmp/foo")` sí en x86 y en ARM64, que monta su raíz de bloque
igual (`root=/dev/vda`).

## 2. Arquitectura interna

### Estructuras centrales (`fs/vfs.h`)

| Estructura | Rol |
|------------|-----|
| `struct file_system_type` | Driver registrado: nombre, `super_operations`, `inode_operations`, `inode_io_operations`, `fill_super`, `kill_sb` |
| `struct vfs_mount` | Montaje activo: ruta, cadena de dispositivo, puntero al fstype |
| `struct vfs_file` | Handle por apertura: copia de ruta, `pos`, flags, ref_count |
| `struct super_operations`, `inode_operations`, `inode_io_operations` | Contrato de backend en `includes/ir0/vfs_backend.h` |

Estado global en `fs/vfs_namei.c`:

- `fs_types` — lista enlazada de drivers registrados.
- `mounts` — lista enlazada de montajes (el más reciente primero).

### Contrato de backend (`includes/ir0/vfs_backend.h`)

Los backends implementan solo operaciones por ruta: `stat`, `mkdir`, `create`,
`read`, `write`, `truncate`, `readdir`, `rename`, `symlink`, `readlink`, etc.
Devuelven **0 en éxito**, **errno negativo** en fallo. No deben invocar syscalls
ni depender de un workload concreto de userspace.

Ops opcionales pueden ser `NULL`. `vfs_symlink` / `vfs_mknod` llaman a
`inode_operations.symlink` / `inode_operations.mknod`; un filesystem sin ellas responde `EPERM`
(Linux `vfs_symlink()`, `vfs_mknod()`). Symlinks, FIFOs, sockets y nodos de
dispositivo son inodos del filesystem que los guarda.

### Drivers registrados (`vfs_init`)

`vfs_init()` registra `proc` y después `vfs_builtin_filesystems[]`
(`fs/filesystems.c`), los tipos que el build eligió con
`scripts/make/fs/<nombre>.mk`, en el orden de `FILESYSTEMS` en
`scripts/make/fs.mk`:

- `tmpfs` — árbol en RAM (`fs/tmpfs/`, alias `ramfs`)
- `minix` — MINIX v1, solo en el disco raíz (`fs/minix/`, legacy)
- `simplefs` — almacén plano en RAM (`fs/simplefs/`)
- `vfat` — FAT12/16/32 en un dispositivo de bloque o partición (`fs/fat/`, Rust)
- `ext2` — ext2 en un dispositivo de bloque (`fs/ext2/`), la raíz por defecto
- `9p` — virtio-9p hostshare (`fs/9p/super.c`)

Los árboles pseudo (`procfs`, `devfs`, `sysfs`) **no** son montajes `file_system_type`
completos en el árbol actual; usan dispatch en syscalls más
`pseudo_fs_registry.c` para endpoints estáticos de `/proc` y `/sys`.

### Registro pseudo (`fs/pseudo_fs_registry.c`)

Tablas longest-prefix para nodos `/proc` y `/sys`, registrados al init desde
`fs/pseudo_fs_nodes.c`. Existen matchers dinámicos para rutas por PID, etc.

### Modelo de fd en syscalls (`fs/open_sys.c`)

Toda ruta se resuelve contra `cwd` (o la raíz del proceso) con
`ir0_resolve_kpath_at()`, cuyo `..` resuelve el recorrido de rutas, y luego
`vfs_open()`. Un nodo de dispositivo (`/dev/*` es devtmpfs) abre el nodo
devfs dueño de su `st_rdev` (`devfs_file_open()`).

## 3. Flujo de datos

### Ruta A — fichero en un montaje (p. ej. `/sbin/init`, `/tmp/x`)

1. `open(2)` → `sys_open` en `fs/open_sys.c`.
3. `ir0_resolve_kpath_at(IR0_AT_FDCWD, …)` produce ruta absoluta.
4. Flags Linux `O_*` traducidos por `linux_open_flags_to_ir0()`.
5. `vfs_open(path, ir0_flags, mode, &vfs_file)`:
   - `validate_path()` — longitud, componentes, caracteres prohibidos.
   - `check_dir_traverse()` — permiso de ejecución en cada directorio (no root).
   - `ops_for_path()` → `find_mount()` prefijo más largo.
   - `O_CREAT` / comprobaciones de acceso / `O_TRUNC` vía `vfs_truncate`.
   - Asignar `struct vfs_file`; read/write delegan en el backend.
6. La capa syscall asocia el fd al fichero VFS.

### Ruta B — `/proc/meminfo`

1. El recorrido entra en `/proc` como en cualquier montaje: proc tiene
   inodos por nombre (`<ir0/libfs.h>`), uno nuevo por búsqueda.
2. `vfs_open()` da un `vfs_file` con ese inodo; `read`/`write` llegan a las
   operaciones de inodo de procfs, cuyo `pseudo_fs_acquire_path()` encuentra el nodo del registry
   (estático o dinámico) asociado al lector procfs.

### Ruta C — `/dev/console`

1. El recorrido encuentra el nodo de caracteres en devtmpfs (lo creó
   `devtmpfs_mount()` para el dispositivo registrado).
2. `devfs_find_node_by_rdev(st_rdev, st_mode)`, `devfs_file_open()`.
3. `devfs_bind_fd_slot()` — ops TTY/consola vía facades `console_backend`.

### Ruta D — montaje root en boot

1. `vfs_init_root()` en el arranque del kernel.
2. `vfs_init()` registra fstypes habilitados.
3. `vfs_mount(/dev/<CONFIG_ROOT_BLOCK_DEVICE>, "/", CONFIG_ROOT_FILESYSTEM)`.
4. Si falla: fallback `vfs_mount("none", "/", "tmpfs")` si tmpfs está activo.

### Mapa ASCII (compatible mandoc)

```text
  open(path)
      |
      v
  +---+-------------------+
  | fs/open_sys.c         |
  +---+-------------------+
      |
      +-- resolver cwd/raíz, ".." en el recorrido -> vfs_open()
      |      /proc, /sys: inodos por nombre -> pseudo_fs_registry
      |      /dev: nodo devtmpfs -> devfs por st_rdev
                |
                v
            find_mount(prefijo mas largo)
                |
                v
            mount->fs->ops->stat/read/write/...
                |
                +-- minix ----> block_dev (almacen real)
                +-- tmpfs ----> arbol inode en RAM
```

Fuente Mermaid: `Documentation/mandocs/diagrams/vfs-routing.mmd`

## 4. Responsabilidades

**VFS (`fs/vfs_namei.c`) debe:**

- Validar rutas y aplicar política genérica open/create/truncate.
- Elegir montaje y tabla ops correctos.
- Aplicar credenciales vía `generic_permission` sobre el stat del objeto y `ir0_current_cred`.
- Mantener semántica syscall para `O_TRUNC`, rutas relativas (resueltas por el caller), errno negativo.

**Capa syscall debe:**

- Traducir flags Linux antes de que VFS los vea.
- Enrutar `/proc`, `/sys`, `/dev` sin asumir montajes VFS.
- Copiar rutas de usuario con seguridad; resolver `cwd` por proceso.

**Backends deben:**

- Implementar solo su namespace.
- Respetar límites propios (páginas e inodos de tmpfs, etc.).

**Los callers no deben:**

- Incluir `drivers/*` desde `fs/`.
- Llamar `minix_*` o `tmpfs_*` desde syscalls — usar helpers `vfs_*`.

## 5. Límites del subsistema

| Regla | Refuerzo |
|-------|----------|
| Sin `#include <drivers/...>` en `fs/` | `scripts/architecture_guard.py` |
| Sin `#include <arch/...>` en `fs/` | usar `ir0/arch_port.h` |
| Sin `#include <mm/...>` en `fs/` | usar `ir0/mm_port.h`, `ir0/kmem.h` |
| mount/umount privilegiados | requieren credencial root |
| Backends agnósticos al workload | `vfs_backend.h` |

Deuda conocida: `fs/vfs_namei.c` incluye `<ir0/vga.h>` y `<ir0/serial_io.h>` para
diagnóstico — aceptable en T0, no ideal a largo plazo.

## 6. Relación con otros subsistemas

| Vecino | Interacción |
|--------|-------------|
| Syscalls | `fs/open_sys.c` y los archivos de cada dueño; dispatch en `kernel/entry/syscall_dispatch.c` |
| MM | `kmalloc` para montajes y `vfs_file`; ELF usa `vfs_open_exec` / `vfs_read_all` |
| Proceso | `cwd` por proceso; tabla fd; contexto `/proc/[pid]/` |
| Drivers | ops devfs → block, net, fb, input vía facades |
| Config | `CONFIG_ENABLE_FS_*` (objetos y registro en `scripts/make/fs/`), `CONFIG_ROOT_*` |
| Layout root | `kernel/boot/rootfs_base.c` crea `/dev`, `/proc`, … con `vfs_mkdir` |

## 7. Mapas visuales

Ver mapa ASCII de la sección 3 y `Documentation/mandocs/diagrams/vfs-routing.mmd`.

**Clasificación de endpoints:**

| Prefijo | Etapa router | Respaldo | ¿Hardware? |
|---------|--------------|----------|-------------|
| `/` (minix) | VFS | Bloques disco vía `block_dev` | Sí |
| `/tmp` (tmpfs) | VFS | Árbol inode RAM | No |
| `/tmp/*` (ARM ALL) | Adaptador → `vfs_*` | tmpfs | No |
| `/proc/*` | Syscall | Texto kernel/proceso generado | No |
| `/sys/*` | Syscall | Registry + estado kernel | Mixto |
| `/dev/fb0`, `/dev/events0` | Syscall/devfs | Ops con driver | Sí |
| `/dev/null`, `/dev/zero` | Syscall/devfs | Sumideros en kernel | No |

## 8. Invariantes importantes

1. **Gana el prefijo de montaje más largo** — `find_mount()`; coherente con registry pseudo.
2. **Solo IR0_O_* dentro de VFS** — flags Linux crudos rechazados.
3. **Prohibido umount de `/`** — devuelve `-EBUSY`.
4. **Montaje anidado ocupado** — no se puede desmontar si hay hijos montados, salvo
   con `MNT_DETACH`: el montaje y los de abajo salen del árbol en el acto y
   se liberan cuando nada los usa. `MNT_EXPIRE` requiere dos llamadas sin
   que nadie entre al montaje entre ellas; `MNT_FORCE` no afecta a ningún tipo.
5. **ramfs es tmpfs** — alias en `vfs_mount`.
6. **Aislamiento fd proc** — contexto pseudo-fd por proceso.
7. **errno negativo** — VFS y backends no devuelven códigos de error positivos.
8. **Archivos especiales** — symlinks, FIFOs, sockets y nodos de dispositivo sólo vía `symlink`/`mknod` del backend; `EPERM` sin ellos.
9. **statfs reconoce primero los prefijos pseudo** — `vfs_statfs()` chequea `/proc`, `/sys` y `/dev` antes de `find_mount()`. No son montajes, así que el prefijo más largo les asignaría el montaje raíz y `df` mostraría `/proc` con el tamaño del disco.

### statfs (`vfs_statfs`)

| Ruta | `f_type` | Bloques |
|---|---|---|
| `/proc` | `IR0_PROC_SUPER_MAGIC` | 0 |
| `/sys` | `IR0_SYSFS_MAGIC` | 0 |
| `/dev` | `IR0_TMPFS_MAGIC` (como devtmpfs) | 0 |
| montaje minix | `IR0_MINIX_SUPER_MAGIC` | `minix_fs_statfs()` |
| montaje tmpfs | `IR0_TMPFS_MAGIC` | 0 |
| montaje 9p | `IR0_9P_MAGIC` | `Tstatfs` del host, si no 0 |
| desconocido | 0 | 0 |

Los magics viven en `includes/ir0/statfs.h`. Cero bloques hace que `df` omita la fila sin `-a`, que es la intención en las filas pseudo.

## 9. Consejos de depuración

Tags serial (grep en log):

- `[ts] [INFO] [VFS] CLASSIFY VFS_FS_CONTRACT_ACTIVE` (`klog_info`)
- `[ts] [INFO] [VFS] CLASSIFY VFS_LINUX_RAW_FLAGS_REJECTED`

Introspección en runtime:

- `/proc/mounts`, `/proc/filesystems`, `/proc/drivers`
- ktest / auditorías linux-abi

Fallos frecuentes:

| Síntoma | Causa probable |
|---------|----------------|
| `-ENODEV` en ruta VFS | Sin montaje; fallo de root |
| `-ENOENT` en `/dev/x` | Nodo no registrado en devfs |
| `-EACCES` en create | Padre sin escritura o búsqueda (`may_create`) o traverse fallido |
| `-EACCES` / `-EPERM` en unlink, rmdir, rename | Padre sin escritura o búsqueda (`may_delete`); `-EPERM`: padre sticky y el llamador no es dueño ni de la víctima ni del padre |
| `-EINVAL` en open | Flags Linux sin traducir |

## 10. Roadmap futuro

**No implementado / deuda:**

- Registro VFS unificado para proc/dev/sys como montajes reales (hoy: router dual).
- Namespace de montajes por proceso; bind mounts.
- Modelo de permisos rico (ACLs).
- Lógica FS nueva de syscalls en `fs/<x>_sys.c` (Q2) o `includes/ir0/`.
- Sacar diagnóstico VFS de `vga.h`/`serial_io.h`.

**Tradeoffs aceptados:**

- Fast paths en syscall reducen indirección pero duplican reglas de enrutamiento.
- Lista enlazada de montajes: simple para T0 uniprocesador, no escalada a muchos montajes.
- Límites tmpfs: fidelidad POSIX vs RAM predecible.

Docs legacy: `Documentation/FILESYSTEM.md`, `Documentation/VIRTUAL_FILESYSTEMS.md`
— preferir este capítulo para semántica de enrutamiento.
