/* ============================================================================
 *  MOP OS - Linux KPI bridge initialisation (Ring 0)
 *
 *  Publishes the bridge entry points into g_lkm_ksym_table so a signed LKM
 *  can bind to them by name at load time.  This is the ONLY place that calls
 *  lkm_export_symbol() for the KPI API; the 11 implementation units under
 *  src/ stay free of export-table code.
 * ========================================================================== */
#include "lkm.h"
#include "kprintf.h"
#include "kpi_api.h"
#include "linux/module.h"

struct module __this_module = { "linuxkpi_test" };

typedef struct {
    const char *name;
    uint64_t addr;
    uint8_t type;
} kpi_export_t;

#define KPI_FN(f) { #f, (uint64_t)(uintptr_t)(f), LKM_SYM_FUNC }

static const kpi_export_t kpi_exports[] = {
    KPI_FN(kpi_kmalloc), KPI_FN(kpi_kzalloc), KPI_FN(kpi_kfree),
    KPI_FN(kpi_spin_init), KPI_FN(kpi_spin_lock), KPI_FN(kpi_spin_unlock),
    KPI_FN(kpi_spin_lock_irqsave), KPI_FN(kpi_spin_unlock_irqrestore),
    KPI_FN(kpi_spin_trylock),
    KPI_FN(kpi_list_init), KPI_FN(kpi_list_add), KPI_FN(kpi_list_add_tail),
    KPI_FN(kpi_list_del), KPI_FN(kpi_list_empty),
    KPI_FN(kpi_jiffies), KPI_FN(kpi_hz),
    KPI_FN(kpi_pci_read16), KPI_FN(kpi_pci_read32),
    KPI_FN(kpi_pci_write16), KPI_FN(kpi_pci_write32),
    KPI_FN(kpi_ioremap), KPI_FN(kpi_iounmap),
    KPI_FN(kpi_readb), KPI_FN(kpi_readw), KPI_FN(kpi_readl),
    KPI_FN(kpi_writeb), KPI_FN(kpi_writew), KPI_FN(kpi_writel),
    KPI_FN(kpi_memset), KPI_FN(kpi_memcpy),
    KPI_FN(kpi_strlen), KPI_FN(kpi_strcmp),
    KPI_FN(kpi_puts), KPI_FN(kpi_print_u64),
    KPI_FN(kpi_udelay), KPI_FN(kpi_mdelay), KPI_FN(kpi_msleep),
    KPI_FN(kpi_request_irq), KPI_FN(kpi_free_irq),
    KPI_FN(kpi_enable_irq), KPI_FN(kpi_disable_irq),
    KPI_FN(kpi_schedule_work),
};

void linuxkpi_init(void)
{
    unsigned int i;
    for (i = 0; i < sizeof(kpi_exports) / sizeof(kpi_exports[0]); i++)
        lkm_export_symbol(kpi_exports[i].name, kpi_exports[i].addr,
                          kpi_exports[i].type);
    kprintf("[linuxkpi] core APIs exported\r\n");
}
