#ifndef DM_LOOKUP_H
#define DM_LOOKUP_H

#include <stdint.h>
#include "dm_catalog.h"

/* Lookup the embedded catalog; returns NULL when no entry matches. */
/* البحث في الكتالوج المدمج؛ يُرجع NULL عند الغياب. */
const dm_catalog_entry_t* dm_lookup_by_pci(
    uint16_t vendor, uint16_t device, uint8_t class_code);

#endif /* DM_LOOKUP_H */
