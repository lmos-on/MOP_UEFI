#ifndef MOP_PCI_H
#define MOP_PCI_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - PCI bus enumeration (Step 7.1)
 *
 *  Configuration space is reached through the two legacy x86 ports:
 *    0xCF8  CONFIG_ADDRESS - bus/slot/func/register selector (+ enable bit)
 *    0xCFC  CONFIG_DATA    - the selected 32-bit config register
 *  (the Step 7.1 spec text prints "0xCFA" for the data port; the PCI standard
 *  and every chipset wire it at 0xCFC, which is what this driver uses).
 *
 *  pci_init() scans buses 0..255 x slots 0..31 (functions 1..7 only when the
 *  header type says multifunction), logs every present device, and latches
 *  the first Intel 82540EM (8086:100E, the QEMU `-net nic,model=e1000` card)
 *  into g_e1000_dev for the e1000 driver.
 * ------------------------------------------------------------------------- */

#define PCI_CONFIG_ADDRESS  0xCF8u
#define PCI_CONFIG_DATA     0xCFCu

#define PCI_VENDOR_INTEL    0x8086u
#define PCI_DEVICE_E1000    0x100Eu   /* 82540EM Gigabit Ethernet (QEMU e1000) */

typedef struct pci_dev {
    uint8_t  bus, slot, func;
    uint16_t vendor, device;
    uint8_t  dev_class, subclass;
    uint8_t  irq_line;
    uint32_t bar0;                    /* BAR0 masked to its base address       */
    uint8_t  bar0_is_io;              /* nonzero if BAR0 is PIO (not MMIO)     */
} pci_dev_t;

uint8_t  pci_read_u8 (uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
uint16_t pci_read_u16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
uint32_t pci_read_u32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
void     pci_write_u32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                       uint32_t value);
void     pci_write_u16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                       uint16_t value);

/* Full bus scan + e1000 latch.  Returns 1 when an 8086:100E was found. */
int pci_init(void);

extern pci_dev_t g_e1000_dev;
extern int       g_e1000_found;

#endif /* MOP_PCI_H */