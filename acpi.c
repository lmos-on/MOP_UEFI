#include <stdint.h>
#include <stddef.h>
#include "acpi.h"
#include "kprintf.h"
#include "pit.h"
#include "vmm.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - ACPI / QEMU power management : implementation (Step 6.1)
 *
 *  TABLE WALK
 *
 *  The ACPI Root System Description Pointer (RSDP) is searched in the legacy
 *  BIOS data window 0xE0000..0xFFFFF (identity-mapped by the bootstrap's
 *  2 MiB huge-page PD) and validated by its first-20-byte checksum.  The RSDT
 *  and FADT live in HIGH physical memory (QEMU/seabios parks them near the
 *  2 GiB mark), so they are pulled in through scratch mappings made on the
 *  live PML4 (vmm_map_page) into a free 3 GiB VA window - the rest of the
 *  kernel never touches those addresses.
 *
 *  POWEROFF STRATEGY
 *
 *  Writing SLP_EN|SLP_TYP5 to PM1a_CNT is the ACPI "soft-off": QEMU's PIIX
 *  power-management device (base 0x600, PM1a_CNT at +4 = 0x604) latches S5 and
 *  signals the host to power the machine down.  Bochs and older QEMU builds
 *  respond to 0xB004, VirtualBox to the legacy PM1 base at 0x400; a few
 *  emulator/APM hooks listen on 0x5307.  We write all candidate ports (all
 *  harmless when absent) and only fall back to reboot if the machine is still
 *  running.
 * ------------------------------------------------------------------------- */

#define RSDP_SCAN_LO      0x000E0000ULL
#define RSDP_SCAN_HI      0x000FFFFFULL
#define RSDP_CM_LEN       20u            /* ACPI 1.0 RSDP checksum covers 20  */
#define EBDA_PTR_ADDR     0x40EULL       /* BDA word: EBDA segment base       */
#define EBDA_SCAN_LEN     1024u
#define RSDT_PTR_OFF      16u            /* RSDP -> RSDT physical address     */
#define TABLE_HDR_LEN     36u            /* RSDT entry count lives after this */
#define FADT_PM1A_CNT     0x40u          /* FADT PM1a_CNT_BLK (32-bit)        */
#define SCRATCH_VA_BASE   0xC0000000ULL   /* free VA window for table pages   */
#define SCRATCH_SLOTS     16u

/* Phase 10.10: UEFI loader passes the ACPI 2.0 RSDP physical address via
 * BOOT_INFO at 0x538.  Under OVMF/UEFI no RSDP lives in the legacy BIOS
 * window, so this is the only reliable source. */
#define BOOT_INFO_ACPI_RSDP   ((volatile uint64_t*)0x538)

static uint32_t s_pm1a_cnt_blk;          /* 0 until a table provides one      */

/* ---- little-endian table reads (FADT/RSDT fields are unaligned at times) --- */
static uint32_t acpi_rd32(const volatile uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Map the physical page containing `phys` into the scratch window and return
 * a VA that reads the very same byte.  Slots rotate so a table walk stays
 * coherent no matter how many pages it touches. */
static volatile uint8_t* acpi_map(uint64_t phys)
{
    static unsigned s_slot;
    const uint64_t  page = phys & ~0xFFFULL;
    const unsigned  slot = (s_slot++) & (SCRATCH_SLOTS - 1u);
    const uint64_t  va   = SCRATCH_VA_BASE + (uint64_t)slot * 0x1000u;

    vmm_map_page(va, page, PAGE_WRITABLE);
    return (volatile uint8_t*)(uintptr_t)(va + (phys & 0xFFFULL));
}

static uint64_t acpi_scan_range(uint64_t lo, uint64_t hi)
{
    uint64_t addr;

    for (addr = lo; addr + 20u <= hi + 1u; addr += 16u) {
        const volatile uint8_t* p = (const volatile uint8_t*)(uintptr_t)addr;
        uint8_t                 sum  = 0;
        unsigned                i;

        /* RSDP signature is "RSD PTR " - note the space at index 3. */
        if (p[0] != 'R' || p[1] != 'S' || p[2] != 'D' || p[3] != ' ' ||
            p[4] != 'P' || p[5] != 'T' || p[6] != 'R' || p[7] != ' ')
            continue;
        for (i = 0; i < RSDP_CM_LEN; i++)
            sum = (uint8_t)(sum + p[i]);
        if (sum == 0)
            return addr;
    }
    return 0;
}

static uint64_t acpi_find_rsdp(void)
{
    /* Phase 10.10: UEFI passes the ACPI 2.0 RSDP physical address via
     * BOOT_INFO_ACPI_RSDP (0x538).  Check that first: OVMF/UEFI does not
     * place an RSDP in the legacy 0xE0000..0xFFFFF BIOS window, so the
     * EBDA/ROM scan alone cannot find it under UEFI.  If the loader provided
     * a non-zero pointer, use it directly without scanning. */
    uint64_t uefi_rsdp = *BOOT_INFO_ACPI_RSDP;
    if (uefi_rsdp)
        return uefi_rsdp;

    const volatile uint8_t* bda = (const volatile uint8_t*)(uintptr_t)EBDA_PTR_ADDR;
    const uint16_t          seg = (uint16_t)(bda[0] | ((uint16_t)bda[1] << 8));
    uint64_t                hit;

    /* ACPI search order: (1) the EBDA, (2) the BIOS ROM window. */
    if (seg >= 0x400u && seg < 0xA000u) {
        hit = acpi_scan_range((uint64_t)seg << 4, ((uint64_t)seg << 4) + EBDA_SCAN_LEN);
        if (hit)
            return hit;
    }
    return acpi_scan_range(RSDP_SCAN_LO, RSDP_SCAN_HI);
}

static uint64_t acpi_find_fadt(uint64_t rsdp)
{
    const uint32_t             src = RSDT_PTR_OFF;
    const uint32_t             hdr = TABLE_HDR_LEN;
    uint32_t                   rsdt_addr;
    uint32_t                   len, count, i;
    const volatile uint8_t*    h;

    rsdt_addr = acpi_rd32((const volatile uint8_t*)(uintptr_t)(rsdp + src));
    h         = acpi_map(rsdt_addr);
    len       = acpi_rd32(h + 4);
    if (len < hdr)
        return 0;
    count = (len - hdr) / 4u;
    if (count > 512u)
        count = 512u;

    for (i = 0; i < count; i++) {
        const volatile uint8_t* th;
        uint32_t                addr = acpi_rd32(acpi_map((uint64_t)rsdt_addr +
                                                          (uint64_t)hdr + 4u * i));
        th = acpi_map(addr);
        if (th[0] == 'F' && th[1] == 'A' && th[2] == 'C' && th[3] == 'P')
            return addr;
    }
    return 0;
}

/* ---- 8042 / I/O helpers ---------------------------------------------------- */
static inline void acpi_outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" :: "a"(value), "Nd"(port));
}

static inline void acpi_outw(uint16_t port, uint16_t value)
{
    __asm__ volatile ("outw %0, %1" :: "a"(value), "Nd"(port));
}

/* ---- public API ------------------------------------------------------------ */
void acpi_init(void)
{
    const volatile uint8_t* bda = (const volatile uint8_t*)(uintptr_t)EBDA_PTR_ADDR;
    const uint16_t          seg = (uint16_t)(bda[0] | ((uint16_t)bda[1] << 8));
    const uint64_t          rsdp = acpi_find_rsdp();
    uint64_t                fadt = 0;

    /* Self-diagnosing probe: if the BIOS window reads all-ones the area is
     * unmapped/empty from the guest's point of view; otherwise it is real
     * ROM/RAM and a missing RSDP means the firmware simply put it elsewhere. */
    kprintf("ACPI: probe EBDAseg=0x%x [0xE0000]=0x%x [0xF0000]=0x%x [0xFFFF0]=0x%x\r\n",
            (unsigned)seg,
            (unsigned)*(volatile const uint32_t*)(uintptr_t)0xE0000,
            (unsigned)*(volatile const uint32_t*)(uintptr_t)0xF0000,
            (unsigned)*(volatile const uint32_t*)(uintptr_t)0xFFFF0);

    if (rsdp)
        fadt = acpi_find_fadt(rsdp);

    if (fadt)
        s_pm1a_cnt_blk = acpi_rd32(acpi_map(fadt + FADT_PM1A_CNT));

    kprintf("ACPI: RSDP %s", rsdp ? "found" : "NOT found");
    if (rsdp)
        kprintf(" @ 0x%x", (unsigned)rsdp);
    if (fadt)
        kprintf(" | FADT @ 0x%x", (unsigned)fadt);
    if (!s_pm1a_cnt_blk) {
        s_pm1a_cnt_blk = 0x604;          /* seabios/QEMU reserved base        */
        kprintf(" | PM1a_CNT_BLK = 0x604 (QEMU default fallback)");
    } else {
        kprintf(" | PM1a_CNT_BLK = 0x%x", (unsigned)s_pm1a_cnt_blk);
    }
    kprintf("\r\n");
    kprintf("ACPI: sys_shutdown() -> PM1a_CNT 0x%x (SLP_TYP5+SLP_EN) | "
            "sys_reboot() -> 8042 pulse then triple-fault fallback\r\n",
            (unsigned)s_pm1a_cnt_blk);
}

void sys_shutdown(void)
{
    const uint32_t pm = s_pm1a_cnt_blk;

    kprintf("\r\nACPI: sys_shutdown() - latching soft-off S5 on PM1a_CNT "
            "(port 0x%x)\r\n", (unsigned)pm);
    kprintf("ACPI: powerdown requested - fans off, lights out...\r\n");

    if (pm) {
        acpi_outw((uint16_t)pm, 0x2000);   /* SLP_EN with already-latched S5  */
        acpi_outw((uint16_t)pm, 0x3400);   /* SLP_TYP5 << 10 | SLP_EN         */
    }
    acpi_outw(0x604, 0x2000);              /* QEMU PM1a_CNT (default base)    */
    acpi_outw(0x604, 0x3400);
    acpi_outw(0xB004, 0x2000);             /* Bochs / older QEMU poweroff     */
    acpi_outw(0x400, 0x3400);              /* legacy PM1 base (VirtualBox)    */
    acpi_outw(0x5307, 0x2000);             /* emulator/APM hook (harmless)    */

    /* If any write above latched S5, the CPU never reaches this line. */
    sleep_ms(300);

    kprintf("ACPI: machine did not power off - falling back to reboot\r\n");
    sys_reboot();
}

void sys_reboot(void)
{
    unsigned i;

    kprintf("sys_reboot(): pulsing the 8042 reset line (port 0x64 <- 0xFE)\r\n");
    for (i = 0; i < 8; i++) {
        acpi_outb(0x64, 0xFE);
        sleep_ms(25);
    }

    kprintf("sys_reboot(): 8042 did not reset - forcing a triple fault\r\n");
    {
        struct idt_zero {
            uint16_t limit;
            uint32_t base;
        } __attribute__((packed)) zero_idt = { 0, 0 };

        __asm__ volatile ("lidt %0" :: "m"(zero_idt));
    }
    __asm__ volatile ("int3");            /* #BP with no IDT -> triple fault   */

    for (;;)
        __asm__ volatile ("hlt");
}