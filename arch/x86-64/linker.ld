ENTRY(_start)
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)

SECTIONS
{
    . = 0x100000;

    .multiboot : ALIGN(4K)
    {
        KEEP(*(.multiboot))
    }

    .text : ALIGN(4K)
    {
        *(.text)
        *(.text.*)
        PROVIDE(_etext = .);
    }

    .rodata : ALIGN(4K)
    {
        *(.rodata)
        *(.rodata.*)
    }

    .data : ALIGN(4K)
    {
        *(.data)
        *(.data.*)
    }

    /* Sección específica para tablas de páginas - dentro del rango mapeado */
    .paging : ALIGN(4K)
    {
        *(.paging)
    }

    .bss : ALIGN(4K)
    {
        *(COMMON)
        *(.bss)
        *(.bss.*)
    }

    /* Definir símbolo _end para el bump_allocator */
    _end = .;
    /*
     * The image runs at its physical address and every process root maps it
     * below the first user page (mm_user_va_start(), 4 MiB): it must end there.
     */
    ASSERT(_end <= 0x400000, "kernel image reaches the user address space (4 MiB)")

    /DISCARD/ :
    {
        *(.comment)
        *(.note.*)
    }
}
