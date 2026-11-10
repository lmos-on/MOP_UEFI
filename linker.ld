/* ----------------------------------------------------------------------------
 *  MOP OS - kernel linker script (Step 2.1)
 *
 *  The C kernel is a freestanding ELF linked at physical 0x100000 and then
 *  flattened to a raw binary with objcopy. The 64-bit bootstrap copies those
 *  raw bytes verbatim to 0x100000 and calls 0x100000 as kernel_main.
 *
 *  Rules that make the flat image correct:
 *    1. The output BASE is exactly 0x100000, so file_offset == (addr - 0x100000)
 *       in the flattened blob (objcopy emits load contents from the lowest LMA).
 *    2. kernel_main() is placed FIRST via .text.entry so byte 0 of the flat
 *       blob IS the first instruction of the C entry.
 *    3. All sections are keepable allocatable (SHF_ALLOC) so objcopy -O binary
 *       includes .rodata/.data/.bss after .text and we never silently drop
 *       globals used by the VGA driver or kernel.
 * ------------------------------------------------------------------------- */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(kernel_main)

SECTIONS
{
    /* Load address = virtual address = physical = 0x100000 (identity map). */
    . = 0x100000;

    .text : ALIGN(4)
    {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.gnu.linkonce.t*)
    }

    .rodata : ALIGN(4)
    {
        *(.rodata .rodata.*)
        *(.gnu.linkonce.r*)
    }

    .data : ALIGN(4)
    {
        *(.data .data.*)
        *(.gnu.linkonce.d*)
    }

    .bss : ALIGN(4)
    {
        __bss_start = .;
        *(COMMON)
        *(.bss .bss.*)
        __bss_end = .;
    }

    __image_end = .;
}