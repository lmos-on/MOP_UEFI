#ifndef _LINUX_PCI_H
#define _LINUX_PCI_H
#include <linux/types.h>

#define PCI_VENDOR_ID_INTEL 0x8086u
#define PCI_DEVICE_ID_INTEL_82540EM 0x100Eu
#define PCI_ANY_ID 0xFFFFu

struct pci_dev {
    unsigned int bus;
    unsigned int slot;
    unsigned int func;
    unsigned short vendor;
    unsigned short device;
};

/* Low-level config access; the MOP bridge works on BDF triples. */
unsigned short kpi_pci_read16(unsigned int bus, unsigned int slot,
                              unsigned int func, unsigned int off);
unsigned int kpi_pci_read32(unsigned int bus, unsigned int slot,
                            unsigned int func, unsigned int off);
void kpi_pci_write16(unsigned int bus, unsigned int slot, unsigned int func,
                     unsigned int off, unsigned short val);
void kpi_pci_write32(unsigned int bus, unsigned int slot, unsigned int func,
                     unsigned int off, unsigned int val);

#define pci_read_config_word(b, s, f, o) kpi_pci_read16((b), (s), (f), (o))
#define pci_read_config_dword(b, s, f, o) kpi_pci_read32((b), (s), (f), (o))
#define pci_write_config_word(b, s, f, o, v) kpi_pci_write16((b), (s), (f), (o), (v))
#define pci_write_config_dword(b, s, f, o, v) kpi_pci_write32((b), (s), (f), (o), (v))

static inline unsigned short kpi_pci_vendor(struct pci_dev *p)
{
    return kpi_pci_read16(p->bus, p->slot, p->func, 0);
}
#endif
