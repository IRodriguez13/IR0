# Gestión de memoria de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.3 |
| Fase IR0 | T0–T1 |
| Estado | stable |
| Depende de | boot, process, syscalls |
| Página man | ir0-mm (sección 7) |
| Fuentes principales | `mm/alloc/pmm.c`, `mm/paging/paging.c`, `mm/alloc/allocator.c`, `mm/alloc/kmem.c`, `mm/mm_sys.c`, `fs/binfmt_elf.c`, `arch/x86-64/sources/fault.c` |

> **Última verificación:** 2026-07-10  
> **Fuente de verdad:** `copy_process_memory`, `pmm_frame_get`/`put`, `fault.c`, `make smoke-mm-cow-lazy`

## 1. Visión general

IR0 usa un layout fijo de memoria baja: región de arranque mapeada por identidad,
heap dedicado del kernel, pool de frames PMM y directorios de páginas por proceso
para tareas de usuario. **No hay higher-half del kernel**; kernel y usuario usan
ambos VAs canónicas bajas con PML4s separados para procesos de usuario.

## 2. Arquitectura interna

| Capa | Archivo | Rol |
|------|---------|-----|
| PMM | `mm/alloc/pmm.c` | Frames de 4 KiB: bloques libres de 2^n, algunos frames libres por CPU, refcounts atómicos (`pmm_alloc_frame`, `pmm_frame_get`/`put`) |
| Heap | `mm/alloc/allocator.c` | Allocador boundary-tag, 24 MiB después de la imagen del kernel (x86-64) |
| kmem | `mm/alloc/kmem.c` | `kmalloc`/`kfree` → `alloc()` |
| Paging | `mm/paging/paging.c` | `map_page_in_directory`, share-on-fork (`PAGE_COW`), auditoría OOM |
| Fault | `arch/x86-64/sources/fault.c` | Lazy heap/stack; break-COW en write fault |
| Syscalls | `mm/mm_sys.c` | `sys_mmap`, `sys_brk`, `sys_munmap` |
| ELF | `fs/binfmt_elf.c` | PT_LOAD como mapeos privados del archivo (`mm_mmap_region`) |
| NUMA | `mm/mempolicy.c` | `set_mempolicy`/`get_mempolicy`/`mbind` guardan políticas por tarea y por mapping; un solo nodo (0): `migrate_pages` no tiene nada que mover y `move_pages` informa nodo 0, `-ENOENT` o `-EFAULT` por página |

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
  sys_mmap → mm_mmap_region: struct mmap_region + get_file
     ├─ private anonymous      → no vm_ops; zeros on touch
     ├─ shared anonymous       → shmem object
     └─ file->op->mmap(vma)    → filemap, shmem, /dev/zero, /dev/fb0
```

- las páginas llegan en el primer acceso (`handle_mm_fault()`); cuya operación `mmap` completa la región.

**Page fault (`arch/x86-64/sources/fault.c`):** valida contra rangos de heap user y VMA mmap;
también rompe COW en write fault (`PAGE_COW` + !`PAGE_RW`).

**Fork (`copy_process_memory`):** share-on-fork de hojas user presentes; páginas RW → RO +
`PAGE_COW` (bit 9) en padre e hijo; `pmm_frame_get`. Prueba: `make smoke-mm-cow-lazy`.
Fuera de alcance: COW huge-page / file-backed.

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
4. Rutas OOM clasificadas: `FASE43` boot_fatal / kernel_fatal / user_recoverable.
5. `process_destroy` desmapea bajo **PML4 del proceso**, no necesariamente CR3 activo.

## 9. Consejos de depuración

Tags: `[PMM]`, `[FASE43][OOM_CLASS]`, `SERIAL: ELF: Mapping segment`.

- `/proc/meminfo` — estadísticas de memoria en runtime (texto generado procfs).
- Bucles de page fault: comprobar mmap no mapeado o desbordamiento de heap.
- Fallo mmap framebuffer: verificar `CONFIG_ENABLE_VBE` y apertura fb0.

## 10. Hoja de ruta futura

- COW de huge-page (2 MiB) y file-backed — no implementado.
- VA higher-half del kernel — no planificada en el árbol actual.
- Pool PMM mayor / descubrimiento dinámico de memoria física más allá de deuda del mapa mem Multiboot.
