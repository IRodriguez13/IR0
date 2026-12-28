# Gestión de memoria de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.1 |
| Fase IR0 | T0–T1 |
| Estado | stable |
| Depende de | boot, process, syscalls |
| Página man | IR0-memory (sección 7) |
| Fuentes principales | `mm/alloc/pmm.c`, `mm/paging/paging.c`, `mm/alloc/allocator.c`, `mm/alloc/kmem.c`, `mm/reclaim/oom.c`, `mm/reclaim/oom_kill.c`, `mm/fault/page_fault.c`, `mm/mm_sys.c`, `fs/binfmt_elf.c` |

## 1. Visión general

IR0 usa un layout fijo de memoria baja: región de arranque mapeada por identidad,
heap dedicado del kernel, pool de frames PMM y directorios de páginas por proceso
para tareas de usuario. **No hay higher-half del kernel**; kernel y usuario usan
ambos VAs canónicas bajas con PML4s separados para procesos de usuario.

## 2. Arquitectura interna

| Capa | Archivo | Rol |
|------|---------|-----|
| PMM | `mm/alloc/pmm.c` | Frames de 4 KiB: bloques libres de 2^n, algunos por CPU (`pmm_alloc_frame`, `pmm_free_frame`) |
| Heap | `mm/alloc/allocator.c` | Allocador boundary-tag, 24 MiB después de la imagen del kernel (x86-64) |
| kmem | `mm/alloc/kmem.c` | `kmalloc`/`kfree` → `alloc()` |
| Paging | `mm/paging/paging.c` | `map_page_in_directory`, mapas user/supervisor, auditoría OOM |
| Política OOM | `mm/reclaim/oom.c` | Badness/eligibilidad pura y orden determinista de víctimas |
| Killer OOM | `mm/reclaim/oom_kill.c` | Recorrido del registro, `SIGKILL`, hook de reintento (`oom_handle_alloc_failure`) |
| Syscalls | `mm/mm_sys.c`, `mm_brk.c` | `sys_mmap`, `sys_brk`, `sys_munmap` |
| ELF | `fs/binfmt_elf.c` | PT_LOAD como mapeos privados del archivo (`mm_mmap_region`) |

**Layout fijo (`config.h` / boot):**

```text
  x86-64, espacio de direcciones de un proceso
  0                            nunca mapeada (punteros nulos)
  4 KiB …                      programa: imagen ELF (0x400000 por defecto) y
                               después su heap (brk); debajo de 64 KiB mmap(2)
                               pide CAP_SYS_RAWIO
  USER_MMAP_START  0x20000000  arena mmap, se llena de arriba hacia abajo
  tope pila user   0x7FFFF000
  0xffff8880_00000000          mapa directo de toda la RAM; el heap del kernel,
                               los 24 MiB de RAM que siguen a la imagen, se
                               usa por ahí
  0xffffffff_80000000          imagen del kernel, en esta dirección más la
                               física donde se carga (1 MiB)
```

## 3. Flujo de datos

**Asignación kernel:** `kmalloc` → `alloc()` en los 24 MiB de RAM que siguen a la imagen del kernel, por el mapa directo.

**Puesta en marcha de proceso user (ELF):**

1. `exec_program_load` abre el programa y su intérprete y verifica los dos.
2. `exec_flush_mm` suelta el espacio de direcciones viejo; desde acá no hay vuelta.
3. `elf_map_segment`: cada PT_LOAD es un mapeo privado del archivo, leído página a
   página al primer acceso; BSS, heap y pila son regiones anónimas.
4. `elf_setup_stack` — argc/argv/envp/auxv en la pila de usuario.

**`sys_brk`:** extiende desde el final de la imagen del programa hasta `USER_HEAP_MAX_SIZE` (tope 256 MiB).

**`sys_mmap`:**

```text
  sys_mmap
     ├─ MAP_ANONYMOUS → map pages + mmap_list VMA
     ├─ respaldado por fichero → ruta read VFS + map
     └─ /dev/fb0 (devfs id 15, CONFIG_ENABLE_VBE)
            → ir0_fb_get_info()
            → map physical FB pages PAGE_USER|PAGE_RW
            → entrada mmap_list
```

**Page fault (`arch/x86-64/sources/fault.c`):** valida contra rangos de heap user y VMA mmap.

## 4. Responsabilidades

- PMM: rastrear frames físicos solo en el pool configurado.
- Paging: nunca asumir `active_cr3` cuando el objetivo es otro proceso — usar `page_directory` explícito.
- `copy_user`: recorrer tablas de páginas del **proceso actual** vía fachadas MM.
- ELF loader: completar mapeo antes de añadir al scheduler.

## 5. Límites del subsistema

- `fs/` no debe `#include <mm/...>` — usar `ir0/mm_port.h`, `ir0/kmem.h`.
- `mm/` no debe `#include <arch/...>` — usar `ir0/arch_port.h`.
- Copias user desde rutas pipe/wake deben usar `copy_*_region_in_directory(pml4, …)`.

## 6. Relaciones con otros subsistemas

| Vecino | Interacción |
|--------|-------------|
| Boot | Mapa identidad en `boot_x64.asm`; rango init PMM desde `kmain` |
| Process | `page_directory`, `mmap_list`, `owns_page_directory` |
| VFS | ELF `vfs_open_exec`; I/O mmap respaldado por fichero |
| Devfs | Mmap framebuffer vía id dispositivo fb0 |
| Syscalls | brk/mmap/mprotect/munmap |

## 7. Mapas visuales

Ver el layout en la sección 2.

## 8. Invariantes importantes

1. El PMM gestiona toda la RAM que el firmware informa como usable, menos lo que reserva el kernel.
2. El heap del kernel está acotado; no crece hacia PMM en runtime.
3. Aislamiento user/kernel vía PML4 separado por proceso (excepto idle comparte CR3 kernel).
4. Política OOM: las candidatas deben ser tareas user, vivas, con `mm`,
   `pid > 1` y `oom_score_adj > -1000`. La badness es páginas residentes +
   páginas de tablas, escalada por `oom_score_adj`; la tarea que asigna se
   marca como origen y gana la selección.
5. El fallo de asignación user (`mm/fault/page_fault.c`) corre `mm_reclaim_run`
   primero. Si libera páginas, el fallo reintenta sin matar. Si no, elige una
   víctima y reintenta una vez, como Linux `__alloc_pages_slowpath` tras el
   reclaim directo.
6. `process_destroy` desmapea bajo **PML4 del proceso**, no necesariamente CR3 activo.

## 9. Consejos de depuración

Tags: `[PMM]`, `[PF] COW OOM`, `[OOM] kill`, `SERIAL: ELF: Mapping segment`, `FB_MMAP_*`.

- `/proc/meminfo` — estadísticas de memoria en runtime (texto generado procfs).
- `/proc/<pid>/oom_score_adj` — sesgo escribible (`-1000..1000`; `-1000` excluye).
- `/proc/<pid>/oom_score` — badness normalizada (`0..1000`) desde un snapshot fijado.
- Bucles de page fault: comprobar mmap no mapeado o desbordamiento de heap.
- Fallo mmap framebuffer: verificar `CONFIG_ENABLE_VBE` y apertura fb0.

## 10. Hoja de ruta futura

- Fork copy-on-write — **no implementado** (copia completa hoy).
- Demand paging para mmap anónimo — parcial; el manejador de fault cubre algunos casos.
- Killer OOM — implementado para fallos user de demand-zero/COW;
  las asignaciones kernel siguen devolviendo `NULL` para que el llamador decida.
- VA higher-half del kernel — no planificada en el árbol actual.
- Pool PMM mayor / descubrimiento dinámico de memoria física más allá de deuda del mapa mem Multiboot.
