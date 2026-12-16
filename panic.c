/* Migrated to UEFI on Friday, October 30, 2026 */
/* MOP OS - Exception handler: dumps fault info to COM1.
 *
 * Ring-3 faults are RECOVERABLE: a #GP/#PF whose CS slot says CPL=3 (user
 * mode, 0x1B) means a broken USER program - not a broken kernel.  Instead
 * of halting the machine, the handler notifies COM1 and unwinds via
 * ring3_crash_abort() back to the kernel call site (the shell's gui/exec
 * path), which prints a recovery line and re-anchors the mop_8> prompt.
 * g_ring3_fault records the event so callers can distinguish a clean
 * SYS_EXIT from a crash.  Kernel-mode faults keep the old behaviour
 * (dump + halt): the CPU is in an unknown state, halting is the only
 * safe action. */
#include <stdint.h>
#include "serial.h"

volatile uint8_t g_ring3_fault;   /* set by a recovered CPL=3 fault */

void ring3_crash_abort(void);     /* syscall_entry.asm                     */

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

void exc_handler(uint64_t vector, uint64_t error_code, uint64_t rip, uint64_t cr2,
                 uint64_t cs)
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
    serial_puts("\r\nCS: ");
    serial_hex(cs);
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
    /* ---- Crash recovery: a fault raised by Ring-3 code (user CS, e.g. the
     *     0x1B of our apps) kills only the app, never the machine.  Dump
     *     says what happened on COM1, g_ring3_fault tells the shell, and
     *     ring3_crash_abort() unwinds straight back to the kernel call site
     *     (the instruction after `call switch_to_user`).  Kernel-mode
     *     faults fall through to the halt as before. */
    if ((cs & 3u) == 3u && (vector == 13u || vector == 14u)) {
        serial_puts("!!! RING-3 FAULT - application killed; returning to the MOP shell !!!\r\n");
        g_ring3_fault = 1u;
        ring3_crash_abort();   /* never returns                                    */
    }
    serial_puts("Halting.\r\n");
    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}
