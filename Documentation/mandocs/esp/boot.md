# Pipeline de arranque de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.2 |
| Fase IR0 | T0 / T1 producto |
| Estado | stable (producto: solo runit; dbgshell eliminado) |
| Depende de | memory, drivers, vfs, process |
| Página man | IR0-boot (sección 7) |
| Fuentes principales | `arch/x86-64/asm/boot_x64.asm`, `arch/x86-64/sources/early.c`, `kernel/main.c`, `fs/vfs_namei.c`, `fs/binfmt_elf.c`, `includes/ir0/klog_event.h`, `ktm/klog.c` |

## 1. Visión general

La ruta de arranque en x86-64 va desde una carga GRUB compatible con Multiboot
hasta tablas de páginas mínimas, `kmain`, puesta en marcha de drivers y VFS,
habilitación de syscalls/IRQ, y `kexecve("/sbin/init")` (runit desde
**ISD**). El dbgshell / `debug_bins/` in-kernel se **eliminó**
(2026-07-25); ver [`USERSPACE.md`](../../USERSPACE.md) /
[`esp/USERSPACE.md`](../../esp/USERSPACE.md). Logging estructurado:
[`KLOG.md`](../../KLOG.md) / [`esp/KLOG.md`](../../esp/KLOG.md).

## 2. Arquitectura interna

| Etapa | Componente | Archivo |
|-------|------------|---------|
| Entrada del loader | Comprobación Multiboot, PAE, long mode | `arch/x86-64/asm/boot_x64.asm` |
| CPU temprana | GDT, TSS, SSE | `arch/x86-64/sources/early.c` |
| Entrada del kernel | Init ordenado de subsistemas; pasos en `kernel/boot/boot_init.c` | `kernel/main.c` (`kmain`) |
| Event core | `klog_record` + early clock | `ktm/klog.c`, `arch_early_clock_*` |
| Drivers | Bootstrap por etapas + probe events | `drivers/init_drv.c` |
| FS raíz | Init de tabla de montajes | `fs/vfs_mount.c` (`vfs_init_root`) |
| Milestone bare-metal | `/etc/ir0-baremetal-booted` | `kernel/boot/boot_init.c` (`boot_rootfs_init`) |
| Userspace | Carga ELF + schedule | `fs/binfmt_elf.c` (`kexecve`) |

**Paginación temprana (`boot_x64.asm`):** los primeros 512 MiB de RAM dos veces,
con páginas de 2 MiB: en 0 y en `0xffffffff80000000`, donde está enlazada la
imagen. La entrada de 32 bits usa direcciones de carga y salta a las de enlace
al activar la paginación. La pila son 64 KiB del BSS; la información Multiboot va
en `RDI` para `kmain`. `early_init()` quita el mapeo bajo y, del alto, todo menos
la imagen (`x86_boot_identity_drop()`); un AP arranca con una raíz propia que lo
conserva.

## 3. Flujo de datos

```
GRUB → boot_x64.asm
         → kmain(multiboot_info) → set_boot_params(MULTIBOOT1, info)
              → early_init
              → heap_init (24 MiB después de la imagen)
              → [CONFIG_ENABLE_VBE] video_backend_init_from_multiboot
              → console_backend_init
              → pmm_init (32–48 MiB)
              → logging_init + klog_promote_normal_ring
              → ir0_driver_registry_init + serial_init
              → fase EARLY_ARCH: klog_boot_banner() (banner BOOT)
              → líneas PLATFORM / HYPERVISOR
              → fase DRIVERS: init_all_drivers() + DRIVER_PROBE_RESULT*
              → vfs_init_root() + sentinel opcional FIRST_BAREMETAL_BOOT
              → process_init + ipc_init + clock_system_init (MONOTONIC)
              → syscall_init + syscalls_init
              → irq_init + ir0_boot_port_unmask_irqs + sti
              → fase USERSPACE: kexecve("/sbin/init")
              → schedule → ring 3
```

## 4. Responsabilidades

- **boot_x64.asm:** solo transición de modo CPU; sin runtime C.
- **kmain:** init ordenado de subsistemas; no debe volver a userspace sin scheduler.
- **init_all_drivers:** registrar e init de stacks de hardware condicionados por Kconfig; emitir probe results.
- **vfs_init_root:** proporcionar un `/` usable antes de cualquier exec basado en fichero.
- **kexecve:** cargar ELF desde VFS, mapear segmentos, encolar proceso.

## 5. Límites del subsistema

- El ensamblador de arranque no debe llamar a VFS ni a kmalloc antes de `heap_init`.
- La init de drivers corre antes del montaje raíz VFS para que existan dispositivos de bloque para MINIX.
- La init de vídeo es opcional (`CONFIG_ENABLE_VBE`); fallback VGA vía `video_backend_init_fallback`.

## 6. Relaciones con otros subsistemas

| Vecino | Enlace |
|--------|--------|
| Memory | `heap_init`, `pmm_init` antes de la mayoría de subsistemas |
| Drivers | `init_all_drivers` antes del chequeo de bloque en `vfs_init_root` |
| VFS | Montaje raíz usa `CONFIG_ROOT_BLOCK_DEVICE`, `CONFIG_ROOT_FILESYSTEM` |
| Process | `process_init` antes del primer `kexecve` |
| Scheduler | Primera tarea de usuario entra vía `schedule` |

## 7. Mapas visuales

```text
  [GRUB]──►[boot_x64]──►[kmain]──►[drivers]──►[VFS /]
                                      │              │
                                      ▼              ▼
                                 [block_dev]    [kexecve /sbin/init]
```

Fuente Mermaid: `Documentation/mandocs/diagrams/boot.mmd`

## 8. Invariantes importantes

1. La magia Multiboot debe ser `0x2BADB002` o el arranque se detiene con `"MN"` en VGA.
2. La RAM reservada llega hasta el final del heap del kernel, que sigue a la imagen; el PMM reparte el resto.
3. `sti` solo corre tras init de IDT/PIC y tablas de syscall.
4. Si `schedule` retorna tras el handoff de init, `kmain` entra en pánico.
5. La mitad baja de las direcciones es del proceso: el kernel vive entero en la alta.

## 9. Consejos de depuración

Nuevos contribuidores: `man ir0 onboarding`. Boot log opcional en el
host: activá `CONFIG_BOOT_LOG_HOSTSHARE=y` en `make menuconfig` y adjuntá un
share 9p con tag `ir0share` vía `IR0_QEMU_EXTRA` (`BOOT_LOG_HOSTSHARE_OK` /
`_SKIP`).

Tags serial: `[ARCH]`, COMP `BOOT` vía klog, `[DRIVERS]`, `DRIVER_SUMMARY_OK`,
`FIRST_BAREMETAL_BOOT*` (solo bare-metal), handoff userspace,
`[ts] [INFO] [FASE…] CLASSIFY ROOTFS_LAYOUT_OK`.

| Síntoma | Comprobar |
|---------|-----------|
| `"MN"` en pantalla | Desajuste de cabecera Multiboot |
| Fallo montaje raíz | `block_dev_is_present(CONFIG_ROOT_BLOCK_DEVICE)`; fallback tmpfs |
| GUI en blanco | `[BOOT] vbe_fail_reason=` (1=mb_null, 2=no_fb, 3=bad_dims, 4=map_fail) |
| Init no encontrado | Imagen MINIX sin `/sbin/init`; usar scripts inject |
| Sin `ir0-boot.log` en host | Hace falta `BOOT_LOG_HOSTSHARE=y` + share 9p `ir0share` vía `IR0_QEMU_EXTRA` |

Build: `make ir0` (kernel ISO); usuarios: construí `disk.img` con ISD y usá
`make run DISK=…`.

## 10. Hoja de ruta futura

- Arranque temprano ARM64 usa `ir0_boot_*` portable + `arm64_board` (`qemu-virt` /
  `rpi4` / `rpi5`); las placas RPi sólo compilan y linkean. Hello sin CRT
  musl: fallback freestanding en `musl-aarch64-hello`.
- Arranque SMP/APIC-first no es primario (`CONFIG_SMP=n`).
- Mapa higher-half del kernel no implementado (solo mapa bajo de identidad).
- Arranque directo UEFI no está en el árbol (solo ruta GRUB Multiboot).
