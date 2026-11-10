#include <stdint.h>
#include "pci.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - PCI bus enumeration : implementation (Step 7.1)
 *
 *  A config access is two port I/Os: the 32-bit selector goes to 0xCF8
 *  (bit 31 = enable, bits 23:16 = bus, 15:11 = slot, 10:8 = function,
 *  7:2 = register index), then the data register is read/written at 0xCFC
 *  (+ the low 2 offset bits for sub-dword accesses).
 * ------------------------------------------------------------------------- */

pci_dev_t g_e1000_dev;
int       g_e1000_found;

static inline void pci_outl(uint16_t port, uint32_t value)
{
    __asm__ volatile ("outl %0, %1" :: "a"(value), "Nd"(port));
}

static inline uint32_t pci_inl(uint16_t port)
{
    uint32_t v;
    __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static uint32_t pci_cfg_addr(uint8_t bus, uint8_t slot, uint8_t func,
                             uint8_t off)
{
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)(slot & 0x1Fu) << 11) |
           ((uint32_t)(func & 0x07u) << 8) | (off & 0xFCu);
}

uint32_t pci_read_u32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    pci_outl(PCI_CONFIG_ADDRESS, pci_cfg_addr(bus, slot, func, off));
    return pci_inl(PCI_CONFIG_DATA + (off & 3u));
}

uint16_t pci_read_u16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    return (uint16_t)(pci_read_u32(bus, slot, func, off) >> ((off & 2u) * 8));
}

uint8_t pci_read_u8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    return (uint8_t)(pci_read_u32(bus, slot, func, off) >> ((off & 3u) * 8));
}

void pci_write_u32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                   uint32_t value)
{
    pci_outl(PCI_CONFIG_ADDRESS, pci_cfg_addr(bus, slot, func, off));
    pci_outl(PCI_CONFIG_DATA + (off & 3u), value);
}

void pci_write_u16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                   uint16_t value)
{
    uint32_t cur;
    uint32_t shift;
    uint32_t mask;

    /* Config space has no sub-dword write port: read-modify-write the
     * containing dword so the neighbour half is preserved. */
    cur   = pci_read_u32(bus, slot, func, off & ~3u);
    shift = (uint32_t)(off & 2u) * 8u;
    mask  = ~(0xFFFFu << shift);
    pci_write_u32(bus, slot, func, off & ~3u,
                  (cur & mask) | ((uint32_t)value << shift));
}

/* Inspect one function; logs it when present and latches 8086:100E. */
static void pci_probe_func(uint8_t bus, uint8_t slot, uint8_t func)
{
    uint32_t id;
    uint32_t cls;
    uint32_t bar0;
    uint8_t  irq;

    id = pci_read_u32(bus, slot, func, 0x00);
    if ((id & 0xFFFFu) == 0xFFFFu)
        return;                                   /* nothing here              */

    cls  = pci_read_u32(bus, slot, func, 0x08);
    bar0 = pci_read_u32(bus, slot, func, 0x10);
    irq  = pci_read_u8(bus, slot, func, 0x3C);

    kprintf("PCI: %u:%u.%u  %x:%x  class %x:%x  irq %u  bar0 0x%x  cmd 0x%x\r\n",
            (unsigned)bus, (unsigned)slot, (unsigned)func,
            (unsigned)(id & 0xFFFFu), (unsigned)(id >> 16),
            (unsigned)((cls >> 24) & 0xFFu), (unsigned)((cls >> 16) & 0xFFu),
            (unsigned)irq, (unsigned)bar0,
            (unsigned)pci_read_u16(bus, slot, func, 0x04));

    if (!g_e1000_found &&
        (id & 0xFFFFu) == PCI_VENDOR_INTEL &&
        (id >> 16) == PCI_DEVICE_E1000) {
        g_e1000_dev.bus       = bus;
        g_e1000_dev.slot      = slot;
        g_e1000_dev.func      = func;
        g_e1000_dev.vendor    = (uint16_t)(id & 0xFFFFu);
        g_e1000_dev.device    = (uint16_t)(id >> 16);
        g_e1000_dev.dev_class = (uint8_t)((cls >> 24) & 0xFFu);
        g_e1000_dev.subclass  = (uint8_t)((cls >> 16) & 0xFFu);
        g_e1000_dev.irq_line  = irq;
        g_e1000_dev.bar0_is_io = (uint8_t)(bar0 & 1u);
        g_e1000_dev.bar0       = g_e1000_dev.bar0_is_io ? (bar0 & ~3u)
                                                       : (bar0 & ~0xFu);
        g_e1000_found = 1;
        kprintf("PCI: Intel 82540EM/e1000 latched (mmio 0x%x irq %u)\r\n",
                (unsigned)g_e1000_dev.bar0, (unsigned)irq);
    }
}

int pci_init(void)
{
    unsigned bus, slot;

    g_e1000_found = 0;
    kprintf("PCI: scanning buses 0..255, slots 0..31 (cfg 0xCF8/0xCFC)...\r\n");

    for (bus = 0; bus < 256; bus++) {
        for (slot = 0; slot < 32; slot++) {
            uint8_t hdr;

            /* Function 0 tells us whether the slot exists at all and whether
             * it is multifunction (header-type bit 7). */
            if (pci_read_u16((uint8_t)bus, (uint8_t)slot, 0, 0x00) == 0xFFFFu)
                continue;
            pci_probe_func((uint8_t)bus, (uint8_t)slot, 0);

            hdr = pci_read_u8((uint8_t)bus, (uint8_t)slot, 0, 0x0E);
            if (hdr & 0x80u) {
                uint8_t func;
                for (func = 1; func < 8; func++)
                    pci_probe_func((uint8_t)bus, (uint8_t)slot, func);
            }
        }
    }

    if (!g_e1000_found)
        kprintf("PCI: no 8086:100E (e1000) on any bus\r\n");
    return g_e1000_found;
}