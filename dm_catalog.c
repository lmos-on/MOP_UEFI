#include <stddef.h>
#include <stdint.h>
#include "dm_catalog.h"

/* Wildcard subsystem IDs (0) and reserved hash (0) for Phase A. */
/* subsystem_vendor/device = 0 : لا تقييد في المرحلة A (البحث بـ vendor/device/class فقط). */
/* expected_hash = 0          : لم يُعطَ هاش متوقع؛ الحقل محجوز للمرحلة التالية. */
const dm_catalog_entry_t g_dm_catalog[] = {
    /* Intel 82540EM - بطاقة QEMU الافتراضية، التعريف مدمج في النواة. */
    { 0x8086u, 0x100Eu, 0u, 0u, 0x02u, "e1000", NULL, 0u },

    /* Intel Wireless-AC 8260 - الرابط المطلوب لم يُعطَ، إذن NULL لا رابط مُختلق. */
    { 0x8086u, 0x24F3u, 0u, 0u, 0x02u, "iwlwifi-8260", NULL, 0u },

    /* QEMU VGA (Bochs) - التعريد مدمج في النواة. */
    { 0x1234u, 0x1111u, 0u, 0u, 0x03u, "bochs-drm", NULL, 0u },
};

const uint32_t g_dm_catalog_count =
    (uint32_t)(sizeof(g_dm_catalog) / sizeof(g_dm_catalog[0]));
