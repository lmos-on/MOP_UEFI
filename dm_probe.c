#include <stdint.h>
#include "pci.h"
#include "kprintf.h"
#include "dm_lookup.h"

/* Probe one PCI function and print the catalog verdict. */
/* يفحص دالة PCIe واحدة ويطبع نتيجة البحث في الكتالوج. */
static void dm_probe_func(uint8_t bus, uint8_t slot, uint8_t func)
{
    uint32_t id  = pci_read_u32(bus, slot, func, 0x00u);
    uint32_t cls = pci_read_u32(bus, slot, func, 0x08u);
    uint16_t vendor = (uint16_t)(id & 0xFFFFu);
    uint16_t device = (uint16_t)(id >> 16);
    uint8_t  cc     = (uint8_t)(cls >> 24);
    const dm_catalog_entry_t* e;

    if (vendor == 0xFFFFu)
        return;

    e = dm_lookup_by_pci(vendor, device, cc);
    if (e)
        kprintf("[DM] found %s for %04x:%04x\r\n",
                e->driver_name, (unsigned)vendor, (unsigned)device);
    else
        kprintf("[DM] no driver for %04x:%04x class %02x\r\n",
                (unsigned)vendor, (unsigned)device, (unsigned)cc);
}

/* Called from kernel.c after pci_init(): full rescan + catalog match. */
/* يُستدعى من kernel.c بعد pci_init(): مسح كامل + مطابقة الكتالوج، بلا شبكة. */
void dm_probe_hardware(void)
{
    unsigned bus, slot;

    kprintf("[DM] Scanning PCI for catalog drivers (local only)\r\n");

    for (bus = 0; bus < 256u; bus++) {
        for (slot = 0; slot < 32u; slot++) {
            uint8_t hdr;

            if (pci_read_u16((uint8_t)bus, (uint8_t)slot, 0u, 0x00u) == 0xFFFFu)
                continue;

            dm_probe_func((uint8_t)bus, (uint8_t)slot, 0u);

            hdr = pci_read_u8((uint8_t)bus, (uint8_t)slot, 0u, 0x0Eu);
            if (hdr & 0x80u) {
                uint8_t func;
                for (func = 1u; func < 8u; func++)
                    dm_probe_func((uint8_t)bus, (uint8_t)slot, func);
            }
        }
    }
}
