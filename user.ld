/* ============================================================================
 *  MOP OS - userspace app link script (Step 4.3)
 *
 *  Links the freestanding demo application as an ET_EXEC ELF64 tied to
 *  virtual address 0x800000.  0x800000 sits inside the identity-mapped 1 GiB
 *  below the kernel heap; the loader explodes the covering 2 MiB huge page on
 *  demand, so this also exercises the loader's page-alignment handling.
 *
 *  Layout: VA 0x800000 onward - .text, .rodata, .data, .bss - all allocatable
 *  sections collapse into one or two PT_LOAD program headers (the linker
 *  generates them); .bss contributes footprint but no file bytes, which is
 *  exactly the p_memsz > p_filesz case elf.c must BSS-fill.
 * ==========================================================================*/

ENTRY(main)

SECTIONS
{
    . = 0x800000;

    .text : { *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss :  { *(.bss*) *(COMMON) }
}