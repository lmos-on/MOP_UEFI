/* Linux PCI config-space wrappers over pci.c (legacy CF8/CFC access).
 * pci.h is NOT included: its `typedef struct pci_dev` collides with the
 * Linux-compatible `struct pci_dev` in linux/pci.h.  The native entry points
 * are declared here with their exact MOP signatures instead. */
#include "kpi_api.h"
#include "linux/pci.h"

extern uint8_t  pci_read_u8 (uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
extern uint16_t pci_read_u16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
extern uint32_t pci_read_u32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
extern void     pci_write_u16(uint8_t bus, uint8_t slot, uint8_t func,
                              uint8_t off, uint16_t value);
extern void     pci_write_u32(uint8_t bus, uint8_t slot, uint8_t func,
                              uint8_t off, uint32_t value);

unsigned short kpi_pci_read16(unsigned int bus, unsigned int slot,
                              unsigned int func, unsigned int off)
{
    return pci_read_u16((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                        (uint8_t)off);
}

unsigned int kpi_pci_read32(unsigned int bus, unsigned int slot,
                            unsigned int func, unsigned int off)
{
    return pci_read_u32((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                        (uint8_t)off);
}

void kpi_pci_write16(unsigned int bus, unsigned int slot, unsigned int func,
                     unsigned int off, unsigned short val)
{
    pci_write_u16((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                  (uint8_t)off, val);
}

void kpi_pci_write32(unsigned int bus, unsigned int slot, unsigned int func,
                     unsigned int off, unsigned int val)
{
    pci_write_u32((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                  (uint8_t)off, val);
}
