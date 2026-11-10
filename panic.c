/* Migrated to UEFI on Friday, October 30, 2026 */
/* MOP OS - Exception handler: dumps fault info to COM1, then halts. */
#include <stdint.h>
#include "serial.h"

static void serial_hex(uint64_t v)
{
    const char* digits = "0123456789abcdef";
    char buf[19];
    int i;
    buf[0] = '0';
    buf[1] = 'x';
    for (i = 0; i < 16; i++)
        buf[2 + i] = digits[(v >> ((15 - i) * 4)) & 0xF];
    buf[18] = '\0';
    serial_puts(buf);
}

static void serial_dec(uint64_t v)
{
    char buf[21];
    int i = 0;
    if (v == 0) { serial_puts("0"); return; }
    while (v > 0 && i < 20) {
        buf[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i > 0)
        serial_putc(buf[--i]);
}

void exc_handler(uint64_t vector, uint64_t error_code, uint64_t rip, uint64_t cr2)
{
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    serial_puts("\r\n!!! CPU EXCEPTION !!!\r\n");
    serial_puts("Vector: ");
    serial_dec(vector);
    serial_puts("\r\nError code: ");
    serial_hex(error_code);
    serial_puts("\r\nRIP: ");
    serial_hex(rip);
    serial_puts("\r\nCR3: ");
    serial_hex(cr3);
    serial_puts("\r\n");
    if (vector == 14) {
        serial_puts("Faulting address (CR2): ");
        serial_hex(cr2);
        serial_puts("\r\n");
        /* Walk page tables for faulting address using current CR3 */
        uint64_t* pml4 = (uint64_t*)(uintptr_t)cr3;
        uint64_t pml4e = pml4[(cr2 >> 39) & 0x1FF];
        serial_puts("PML4E: ");
        serial_hex(pml4e);
        serial_puts("\r\n");
        if (pml4e & 1) {
            uint64_t* pdpt = (uint64_t*)(uintptr_t)(pml4e & ~0xFFFULL);
            uint64_t pdpte = pdpt[(cr2 >> 30) & 0x1FF];
            serial_puts("PDPTE: ");
            serial_hex(pdpte);
            serial_puts("\r\n");
            if (pdpte & 1) {
                uint64_t* pd = (uint64_t*)(uintptr_t)(pdpte & ~0xFFFULL);
                uint64_t pde = pd[(cr2 >> 21) & 0x1FF];
                serial_puts("PDE: ");
                serial_hex(pde);
                serial_puts("\r\n");
                if (pde & 1) {
                    if (pde & (1 << 7)) {
                        /* 2M huge page */
                        serial_puts("2M huge page, PA: ");
                        serial_hex(pde & ~0x1FFFFFULL);
                        serial_puts("\r\n");
                    } else {
                        uint64_t* pt = (uint64_t*)(uintptr_t)(pde & ~0xFFFULL);
                        uint64_t pte = pt[(cr2 >> 12) & 0x1FF];
                        serial_puts("PTE: ");
                        serial_hex(pte);
                        serial_puts("\r\n");
                    }
                }
            }
        }
    }
    serial_puts("Halting.\r\n");
    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}
