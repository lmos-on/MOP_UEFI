#include <stdint.h>
#include "dm_lookup.h"

/* Match vendor/device/base-class only; subsystem IDs stay wildcards in A. */
const dm_catalog_entry_t* dm_lookup_by_pci(
    uint16_t vendor, uint16_t device, uint8_t class_code)
{
    uint32_t i;

    for (i = 0u; i < g_dm_catalog_count; i++) {
        const dm_catalog_entry_t* e = &g_dm_catalog[i];
        if (e->vendor == vendor && e->device == device &&
            e->class_code == class_code)
            return e;
    }
    return (const dm_catalog_entry_t*)0;
}
