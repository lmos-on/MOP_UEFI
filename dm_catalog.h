#ifndef DM_CATALOG_H
#define DM_CATALOG_H

#include <stdint.h>

/* Embedded driver catalog (Phase A): local lookup only, no network, no load. */
/* كتالوج التعريفات المدمج: لا شبكة، لا تحميل، بحث محلي فقط. */
typedef struct {
    uint16_t vendor, device, subsystem_vendor, subsystem_device;
    uint8_t  class_code;     /* PCI class (0x02=network, 0x03=display) */
    const char* driver_name; /* "e1000", "iwlwifi-8260", ... */
    const char* source_url;  /* git repo أو release (قد يكون NULL) */
    uint64_t expected_hash;  /* SHA-256 مقتطع 8 بايت (للتحقق السريع) */
} dm_catalog_entry_t;

extern const dm_catalog_entry_t g_dm_catalog[];
extern const uint32_t           g_dm_catalog_count;

#endif /* DM_CATALOG_H */
