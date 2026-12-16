/* Signed LKM that exercises the Linux KPI bridge from Ring 0. */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/jiffies.h>
#include <linux/pci.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/interrupt.h>
#include <linux/errno.h>

MODULE_LICENSE("GPL");
__attribute__((section(".modinfo"), used))
static const char kpi_test_name[] = "name=linuxkpi_test";

struct kpi_node {
    struct list_head link;
    unsigned int tag;
};

static spinlock_t kpi_test_lock;
static struct list_head kpi_test_head;

static int kpi_test_check_kmalloc(void)
{
    void *p = kmalloc(64, GFP_KERNEL);
    if (!p) return -ENOMEM;
    memset(p, 0xA5, 64);
    kfree(p);
    printk("KPI_KMALLOC_OK\r\n");
    return 0;
}

static void kpi_test_check_spinlock(void)
{
    spinlock_flags_t flags = 0;
    spin_lock_init(&kpi_test_lock);
    spin_lock_irqsave(&kpi_test_lock, flags);
    spin_unlock_irqrestore(&kpi_test_lock, flags);
    spin_lock(&kpi_test_lock);
    spin_unlock(&kpi_test_lock);
    printk("KPI_SPINLOCK_OK\r\n");
}

static void kpi_test_check_list(void)
{
    struct kpi_node n1, n2;
    struct kpi_node *pos;
    int count = 0;

    INIT_LIST_HEAD(&kpi_test_head);
    INIT_LIST_HEAD(&n1.link);
    INIT_LIST_HEAD(&n2.link);
    list_add(&n1.link, &kpi_test_head);
    list_add_tail(&n2.link, &kpi_test_head);
    list_for_each_entry(pos, &kpi_test_head, link)
        count++;
    list_del(&n1.link);
    list_del(&n2.link);
    if (count == 2 && list_empty(&kpi_test_head))
        printk("KPI_LIST_OK\r\n");
    else
        printk("KPI_LIST_FAIL\r\n");
}

static void kpi_test_check_jiffies(void)
{
    uint64_t a = jiffies;
    msleep(20);
    uint64_t b = jiffies;
    if (time_after(b, a))
        printk("KPI_JIFFIES_OK (%llu -> %llu)\r\n",
               (unsigned long long)a, (unsigned long long)b);
    else
        printk("KPI_JIFFIES_FAIL (%llu -> %llu)\r\n",
               (unsigned long long)a, (unsigned long long)b);
}

static void kpi_test_check_pci(void)
{
    unsigned int slot;
    for (slot = 0; slot < 32u; slot++) {
        if (pci_read_config_word(0, slot, 0, 0) == PCI_VENDOR_ID_INTEL) {
            printk("KPI_PCI_OK (vendor=8086)\r\n");
            return;
        }
    }
    printk("KPI_PCI_FAIL (no Intel PCI device)\r\n");
}

static int kpi_test_init(void)
{
    if (kpi_test_check_kmalloc() != 0)
        return -ENOMEM;
    kpi_test_check_spinlock();
    kpi_test_check_list();
    kpi_test_check_jiffies();
    kpi_test_check_pci();
    printk("HELLO_LINUXKPI_OK\r\n");
    return 0;
}

static void kpi_test_exit(void)
{
    printk("linuxkpi_test: unloaded\r\n");
}

module_init(kpi_test_init);
module_exit(kpi_test_exit);
