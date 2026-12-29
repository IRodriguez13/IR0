/*
 * The kernel is linked in the top 2 GiB, at KERNEL_MAP plus the physical
 * address it is loaded at (Linux __START_KERNEL_map, -mcmodel=kernel). The
 * load addresses (p_paddr) are what the Multiboot loader uses.
 */
KERNEL_MAP = 0xffffffff80000000;
/* What the boot page tables map there (asm/boot/boot_x64.asm). */
KERNEL_IMAGE_SIZE = 512M;

ENTRY(_start)
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)

SECTIONS
{
    . = KERNEL_MAP + 1M;

    .multiboot : AT(ADDR(.multiboot) - KERNEL_MAP) ALIGN(4K)
    {
        KEEP(*(.multiboot))
    }

    .text : AT(ADDR(.text) - KERNEL_MAP) ALIGN(4K)
    {
        _stext = .;
        *(.text)
        *(.text.*)
        PROVIDE(_etext = .);
    }

    .rodata : AT(ADDR(.rodata) - KERNEL_MAP) ALIGN(4K)
    {
        *(.rodata)
        *(.rodata.*)
        . = ALIGN(4);
        __start___ex_table = .;
        KEEP(*(__ex_table))
        __stop___ex_table = .;
    }

    .data : AT(ADDR(.data) - KERNEL_MAP) ALIGN(4K)
    {
        *(.data)
        *(.data.*)
    }

    /* Sección específica para tablas de páginas - dentro del rango mapeado */
    .paging : AT(ADDR(.paging) - KERNEL_MAP) ALIGN(4K)
    {
        *(.paging)
    }

    .bss : AT(ADDR(.bss) - KERNEL_MAP) ALIGN(4K)
    {
        *(COMMON)
        *(.bss)
        *(.bss.*)
    }

    /* The kernel heap follows it (mm_kernel_heap_start()). */
    _end = .;
    ASSERT(_end - KERNEL_MAP <= KERNEL_IMAGE_SIZE, "kernel image larger than its boot mapping")

    /DISCARD/ :
    {
        *(.comment)
        *(.note.*)
    }
}
