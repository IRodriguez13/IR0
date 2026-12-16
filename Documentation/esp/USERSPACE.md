# IR0 kernel ↔ usuarios ISD

> **Última verificación:** 2026-11-06
> **Fuente de verdad:** este archivo, `Makefile` raíz, `IR0_ISD_INTERFACE`,
> hermano [ISD](https://github.com/IRodriguez13/ISD), [SETUP.md](../../SETUP.md).
> **English:** [`../USERSPACE.md`](../USERSPACE.md)

## Frontera

El kernel no es una distro. PID1 (**runit**), **BusyBox**, login, paquetes,
rootfs y `disk.img` viven en **ISD**. IR0 compila el kernel y arranca una
imagen de usuarios que otro árbol construyó.

| Vive en **IR0** | Vive en **ISD** |
|-----------------|-----------------|
| Kernel, drivers, UAPI (`includes/uapi/`) | Paquetes, servicios, rootfs, perfiles |
| ISO de kernel / imágenes ARM64 | `out/<arch>/images/<profile>/disk.img` |
| Launcher QEMU (`scripts/run_qemu.sh`) | Extras `.isdconfig`, stage/pack |

**Regla dura:** el Makefile de IR0 no clona, compila ni empaqueta ISD. No hay
targets `first-boot`, `isd`, `run PROFILE=…`, `kmang` ni `poweron`. El grafo del
kernel se completa sin un checkout hermano.

## Construir y arrancar

### 1. Kernel

```bash
git clone https://github.com/IRodriguez13/IR0.git
cd IR0
make check-env
make defconfig
make ir0
```

Equivalente ARM64:

```bash
make ir0 arm64
make ir0 arm64 rpi4
```

### 2. Imagen de usuarios

Construí el hermano ISD con su propio Makefile/herramientas:

```bash
git clone https://github.com/IRodriguez13/ISD.git ../ISD
make -C ../ISD help
```

Los nombres de targets de ISD pertenecen a ese repositorio; IR0 no los envuelve.

### 3. Arrancar

```bash
make run DISK=../ISD/out/x86_64/images/minimal/disk.img
```

`DISK` es opcional. Sin disco, el kernel arranca el ISO y entra en pánico en el
handoff a `/sbin/init` — no hay shell de respaldo en el kernel. `DISK=none` evita
adjuntar un `disk.img` local.

`make run` nunca compila. Reconstruí el kernel con `make ir0` tras cambiar
fuentes, y la imagen de usuarios con ISD tras cambiar usuarios.

## Contrato de interfaz

| Archivo | Repo | Rol |
|---------|------|-----|
| `IR0/IR0_ISD_INTERFACE` | IR0 | Versión de integración (`VERSION=1`) + adapters requeridos |
| `ISD/IR0_ISD_INTERFACE_SUPPORTED` | ISD | Versión máxima soportada por ese checkout |

IR0 exporta UAPI con `make headers_install` (por defecto:
`build/uapi-install/usr/include`; se puede sobreescribir con `DESTDIR=…`). Un
build externo de usuarios consume esa exportación. ISD valida la versión antes
de empaquetar.

La exportación sigue el layout UAPI de Linux: headers neutrales de
`includes/uapi/` (`linux/`, `asm-generic/`, `mtd/` importados textualmente de
`make headers_install` de Linux v7.4, más `ir0/`) y `asm/` de
`arch/$(ARCH)/include/uapi/` (`make headers_install arm64` para AArch64).
`asm/unistd.h` lista exactamente los números de syscall Linux que despacha el
decodificador de la ISA, que usa esos nombres: una sola tabla.
`make uapi-check` (en `test-fast`) compila cada header de
`tests/host/uapi/required_headers.txt` por ISA con `-nostdinc` contra el árbol
instalado y musl. Si un programa Linux sin modificar necesita un header, se
importa de Linux y se agrega a esa lista; el programa no se parchea.

## Capas de configuración

| Archivo | Dueño | Significado |
|---------|-------|-------------|
| `IR0/.config` | kernel | Kconfig |
| `ISD/profiles/<p>/profile.conf` | ISD | login/root/fsck |
| `ISD/profiles/<p>/packages.txt` | ISD | paquetes obligatorios |
| `ISD/.isdconfig` | ISD | paquetes/applets opcionales |

`PROFILE=…` es un concepto de ISD. Ya no es una variable del build del kernel;
el kernel elige `ARCH` y, en ARM64, `BOARD`.

## ARM64

ARM64 QEMU es un target de **kernel** (`qemu-virt`; RPi3/4/5 sólo compilan). **ISD**
separa usuarios por ISA en **`out/<ARCH>/`** (véase `ISD/mk/paths.mk`, p. ej.
`out/x86_64/`, `out/aarch64/`). Construís el disco aarch64 desde el checkout
ISD y lo adjuntás al kernel ARM64:

```bash
make -C ../ISD build ARCH=aarch64 PROFILE=minimal
make run ARCH=arm64 console DISK=../ISD/out/aarch64/images/minimal/disk.img
```

No adjuntes un **`x86_64`** `disk.img` a un boot ARM64.

**Elevación (tests):** el perfil `minimal` incluye el paquete **`sudo`** y
`ADMIN_ELEVATION=sudo` en `profile.conf`. `resolve-packages.sh` solo agrega
`opendoas`/`sudo` si el paquete está en `packages.txt` o activado en
`.isdconfig` — **no** basta con la variable `ADMIN_ELEVATION` sola.

## Contratos del lado kernel

### Scripts con shebang (`#!`)

`execve` / `exec_replace_current` en `fs/binfmt_elf.c` reconocen una línea
`#!` antes de validar ELF: ruta del intérprete, argumento opcional y luego la
ruta del script agregada a `argv`. Como en Linux, el sexto intérprete de una cadena es `-ELOOP`; archivos no
ELF sin shebang válido devuelven `-ENOEXEC`.

### Login / getty

Tras el firstboot de ISD, `etc/runit/sv/console/run` (`runit_console_run`) pide
usuario/password. Los marcadores de smoke (`LOGIN_USER_READ`) van solo a
**`/dev/serial`**. Emitir el tag en cada lectura vacía/`EINTR`/`EOF` generaba un
busy-loop; corregido en ISD (`ir0_read_line` reintenta `EINTR`, `r==0` es EOF,
tag solo con username no vacío).

## Versionado de usuarios (ISD)

| Capa | Mecanismo |
|------|-----------|
| Release ISD | `ISD/VERSION` → `VERSION_ID` + `/usr/share/isd/release.txt` |
| Orígenes de paquetes | `/usr/share/isd/package-manifest.txt` |
| Base userland | `USERLAND_BASE=busybox` (`coreutils` reservado) |
| Guest | `ir0-status version \| packages \| userland` |
| Host | `python3 scripts/userspace_manager.py` (inspector ISD; no es target make) |

IR0 se adapta al ABI Linux/musl; no se parchean clientes upstream. Ver
[`../DESKTOP_ABI.md`](../DESKTOP_ABI.md).
