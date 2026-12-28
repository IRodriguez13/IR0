# ir0-mm — Memory Management

| Field | Value |
|-------|-------|
| Version | 0.3 |
| IR0 phase | T0–T1 |
| Status | stable |
| Depends on | boot, process, syscalls |
| Man page | ir0-mm (section 7) |
| Primary sources | `mm/alloc/pmm.c`, `mm/paging/paging.c`, `mm/alloc/allocator.c`, `mm/alloc/kmem.c`, `mm/mm_sys.c`, `fs/binfmt_elf.c`, `arch/x86-64/sources/fault.c` |

> **Last verified:** 2026-07-10  
> **Source of truth:** `mm/paging/paging.c` (`copy_process_memory`), `mm/alloc/pmm.c` (`pmm_frame_get`/`put`), `arch/x86-64/sources/fault.c`, `make smoke-mm-cow-lazy`

## 1. Overview

IR0 uses a fixed low-memory layout: identity-mapped boot region, dedicated kernel
heap, a PMM frame pool, and per-process page directories for user tasks. There is
**no kernel higher-half**; kernel and user both use canonical low VAs with separate
PML4s for user processes.

## 2. Internal architecture

| Layer | File | Role |
|-------|------|------|
| PMM | `mm/alloc/pmm.c` | 4 KiB frames: free blocks of 2^n, a few free frames per CPU, atomic refcounts (`pmm_alloc_frame`, `pmm_frame_get`/`put`, `pmm_free_frame` ≡ put) |
| Heap | `mm/alloc/allocator.c` | Boundary-tag allocator, 24 MiB after the kernel image (x86-64) |
| kmem | `mm/alloc/kmem.c` | `kmalloc`/`kfree` → `alloc()` |
| Paging | `mm/paging/paging.c` | `map_page_in_directory`, fork share-on-fork (`PAGE_COW`), OOM audit |
| Fault | `arch/x86-64/sources/fault.c` | Lazy heap/stack fill; write-fault COW break |
| Syscalls | `mm/mm_sys.c` | `sys_mmap`, `sys_brk`, `sys_munmap`, `sys_mprotect` |
| ELF | `fs/binfmt_elf.c` | PT_LOAD as private file mappings (`mm_mmap_region`) |
| NUMA | `mm/mempolicy.c` | `set_mempolicy`/`get_mempolicy`/`mbind` keep per-task and per-mapping policies; one node (0), so `migrate_pages` has nothing to move and `move_pages` reports node 0, `-ENOENT` or `-EFAULT` per page |

**Fixed layout (`config.h` / boot):**

```text
  x86-64, process address space
  0                            never mapped (null pointers)
  4 KiB …                      program: ELF image (0x400000 by default), then
                               its heap (brk); below 64 KiB mmap(2) asks for
                               CAP_SYS_RAWIO
  USER_MMAP_START  0x20000000  mmap arena, filled from the top down
  user stack top   0x7FFFF000
  0xffff8880_00000000          direct map of all RAM; the kernel heap, the
                               24 MiB of RAM after the image, is used
                               through it
  0xffffffff_80000000          kernel image, at this address plus the
                               physical one it is loaded at (1 MiB)
```

## 3. Data flow

**Kernel allocation:** `kmalloc` → `alloc()` on the 24 MiB of RAM after the kernel image, through the direct map.

**User process bring-up (ELF):**

1. `exec_program_load` opens the program and its interpreter and checks both.
2. `exec_flush_mm` drops the old address space; from here on there is no way back.
3. `elf_map_segment`: each PT_LOAD is a private mapping of the file, read page by
   page on first access; the BSS, the heap and the stack are anonymous regions.
4. `elf_setup_stack` — argc/argv/envp/auxv on the user stack.

**`sys_brk`:** extends from the end of the program image up to `USER_HEAP_MAX_SIZE` (256 MiB cap).

**`sys_mmap`:**

```text
  sys_mmap → mm_mmap_region: struct mmap_region + get_file
     ├─ private anonymous      → no vm_ops; zeros on touch
     ├─ shared anonymous       → shmem object
     └─ file->op->mmap(vma)    → filemap, shmem, /dev/zero, /dev/fb0
```

- pages come at the first access (`handle_mm_fault()`); whose `mmap` operation fills the region.

**Fork (`copy_process_memory`):** share-on-fork for present `PAGE_USER` 4 KiB leaves.
Writable pages lose `PAGE_RW` and gain software `PAGE_COW` (PTE bit 9) in parent and
child; `pmm_frame_get` bumps the shared frame. Read-only pages are shared as-is.
First write `#PF` breaks COW (exclusive upgrade if refcount==1, else alloc+copy+`put`).
Unmap/exit drop refs via `pmm_free_frame` → `pmm_frame_put`. Proof: `make smoke-mm-cow-lazy`
(FASE40 A–F). Out of scope: huge-page COW, file-backed COW.

## 4. Responsibilities

- PMM: track physical frames in configured pool only.
- Paging: never assume `active_cr3` when target is another process — use explicit `page_directory`.
- `copy_user`: walk **current process** page tables via MM facades.
- ELF loader: complete mapping before adding to scheduler.

## 5. Subsystem boundaries

- `fs/` must not `#include <mm/...>` — use `ir0/mm_port.h`, `ir0/kmem.h`.
- `mm/` must not `#include <arch/...>` — use `ir0/arch_port.h`.
- User copies from pipes/wake paths must use `copy_*_region_in_directory(pml4, …)`.

## 6. Relations to other subsystems

| Neighbor | Interaction |
|----------|---------------|
| Boot | Identity map in `boot_x64.asm`; PMM init range from `kmain` |
| Process | `page_directory`, `mmap_list`, `owns_page_directory` |
| VFS | ELF `vfs_open_exec`; mmap file-backed I/O |
| Devfs | Framebuffer mmap via fb0 device id |
| Syscalls | brk/mmap/mprotect/munmap |

## 7. Visual maps

See the layout in section 2.

## 8. Important invariants

1. The PMM manages all RAM the firmware reports as usable, less what the kernel reserves.
2. Kernel heap is bounded; no grow into PMM at runtime.
3. User/kernel isolation via separate PML4 per process (except idle shares kernel CR3).
4. OOM paths classified: `FASE43` boot_fatal / kernel_fatal / user_recoverable.
5. `process_destroy` unmaps under **process PML4**, not necessarily active CR3.

## 9. Debugging tips

Tags: `[PMM]`, `[FASE43][OOM_CLASS]`, `SERIAL: ELF: Mapping segment`.

- `/proc/meminfo` — runtime memory stats (procfs generated text).
- Page fault loops: check unmapped mmap or heap overrun.
- Framebuffer mmap fails: verify `CONFIG_ENABLE_VBE` and fb0 open.

## 10. Future roadmap

- Huge-page (2 MiB) COW and file-backed COW — not implemented.
- Higher-half kernel VA — not planned in current tree.
- Larger PMM pool / dynamic physical memory discovery beyond Multiboot mem map debt.
