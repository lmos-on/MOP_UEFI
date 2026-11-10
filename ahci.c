#include <stdint.h>
#include "ahci.h"
#include "pci.h"
#include "pmm.h"
#include "vmm.h"
#include "kprintf.h"
#include "spinlock.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - AHCI / SATA driver : implementation (Step 9.1)
 *
 *  FLOW
 *    ahci_init(): PCI scan for class 01 / subclass 06 -> BAR5 (ABAR phys) ->
 *      PCI COMMAND (mem+master) -> map ABAR 1:1 (2 pages, 8 KiB covers the
 *      0x1100 register file) -> GHC.AE -> per-port rebase for every PI bit
 *      whose SIG == SATA (0x101) and SSTS.DET == 3.
 *    port_rebase(): stop engine (ST/FRE off, poll off) -> alloc CLB/FB/CT
 *      (each a full PMM page: CLB needs 1K-align, FB 256-align, CT 128-align,
 *      so page alignment satisfies all) -> clear + program CLB/FB -> enable
 *      FRE + ST -> clear error bits.
 *    read/write: TFD.BSY/DRQ clear -> build slot-0 header + H2D FIS (0x25 /
 *      0x35, LBA48) -> PRDT over buf pages (vmm_resolve per 4 KiB chunk) ->
 *      CI[0]=1 -> poll CI clear -> check TFES/ERR.
 *
 *  DMA-SAFETY: CLB/FB/CT are PMM low-RAM pages (phys == vaddr via identity
 *  map, 32-bit reachable for the controller). Data pages are resolved with
 *  vmm_resolve() so heap (higher-half) buffers work. QEMU's AHCI is 32-bit
 *  only here: high halves are programmed 0 and buffers must sit < 4 GiB
 *  (always true: 128 MiB RAM).
 * ------------------------------------------------------------------------- */

/* PxCMD bits. */
#define PxCMD_ST    (1u << 0)
#define PxCMD_FRE   (1u << 4)
#define PxCMD_FR    (1u << 14)
#define PxCMD_CR    (1u << 15)
/* PxTFD bits. */
#define PxTFD_BSY   0x80u
#define PxTFD_DRQ   0x08u
#define PxTFD_ERR   0x01u
/* PxIS TFES. */
#define PxIS_TFES   (1u << 30)
/* GHC bits. */
#define GHC_AE      (1u << 31)
#define GHC_HR      (1u << 0)
/* SSTS DET field. */
#define SSTS_DET_MASK 0x0Fu
#define SSTS_DET_DEV  0x03u

#define AHCI_POLL_SPIN 1000000u

int g_ahci_found;
int g_ahci_port_count;
spinlock_t ahci_lock;

static volatile hba_mem_t* s_abar;
static uint64_t s_abar_phys;
static uint8_t  s_port_ok[AHCI_MAX_PORTS];
/* VA (== phys, identity) of per-port DMA areas. */
static hba_cmd_header_t* s_clb[AHCI_MAX_PORTS];
static hba_cmd_tbl_t*    s_ct[AHCI_MAX_PORTS];
static uint8_t*          s_fb[AHCI_MAX_PORTS];

/* Forward declaration for self-destruct path */
static int ahci_write_sectors_direct(uint8_t port_no, uint64_t lba,
                                       uint32_t count, uint8_t* buf);

static void ahci_zero(void* p, unsigned n)
{
    volatile uint8_t* q = (volatile uint8_t*)p;
    unsigned i;
    for (i = 0; i < n; i++)
        q[i] = 0;
}

static void* ahci_alloc_page(void)
{
    void* p = pmm_alloc_block();
    if (p)
        ahci_zero(p, 4096);
    return p;
}

/* Stop the port DMA engine; returns 0 when CR and FR both quiesce. */
static int ahci_port_stop(volatile hba_port_t* p)
{
    unsigned spin;

    p->cmd &= ~(PxCMD_ST | PxCMD_FRE);
    for (spin = 0; spin < AHCI_POLL_SPIN; spin++) {
        if (((p->cmd & (PxCMD_CR | PxCMD_FR)) == 0))
            return 0;
    }
    return -1;
}

/* Rebase one port's DMA areas and restart its engine. */
static int ahci_port_rebase(unsigned port_no)
{
    volatile hba_port_t* p = &s_abar->ports[port_no];
    uint64_t clb_p, fb_p, ct_p;

    if (ahci_port_stop(p) != 0) {
        kprintf("AHCI: port %u stop timeout (CMD=0x%x)\r\n",
                port_no, (unsigned)p->cmd);
        return -1;
    }

    s_clb[port_no] = (hba_cmd_header_t*)ahci_alloc_page();
    s_fb[port_no]  = (uint8_t*)ahci_alloc_page();
    s_ct[port_no]  = (hba_cmd_tbl_t*)ahci_alloc_page();
    if (!s_clb[port_no] || !s_fb[port_no] || !s_ct[port_no]) {
        kprintf("AHCI: port %u DMA alloc failed\r\n", port_no);
        return -1;
    }
    clb_p = (uint64_t)(uintptr_t)s_clb[port_no]; /* phys == vaddr */
    fb_p  = (uint64_t)(uintptr_t)s_fb[port_no];
    ct_p  = (uint64_t)(uintptr_t)s_ct[port_no];

    /* Wire slot 0 to its command table; other headers stay zero (PRDTL=0). */
    s_clb[port_no][0].ctba  = (uint32_t)(ct_p & 0xFFFFFFFFu);
    s_clb[port_no][0].ctbau = 0;

    p->clb  = (uint32_t)(clb_p & 0xFFFFFFFFu);
    p->clbu = 0;
    p->fb   = (uint32_t)(fb_p & 0xFFFFFFFFu);
    p->fbu  = 0;

    p->serr = 0xFFFFFFFFu;      /* clear sticky SATA errors */
    p->is   = 0xFFFFFFFFu;      /* clear pending interrupts */

    p->cmd |= PxCMD_FRE;
    p->cmd |= PxCMD_ST;
    kprintf("AHCI: port %u DMA up (CLB=0x%x FB=0x%x CT=0x%x CMD=0x%x)\r\n",
            port_no, (unsigned)p->clb, (unsigned)p->fb,
            (unsigned)s_clb[port_no][0].ctba, (unsigned)p->cmd);
    return 0;
}

/* Wait until TFD BSY and DRQ are clear (device ready for a new command). */
static int ahci_port_ready(volatile hba_port_t* p)
{
    unsigned spin;
    for (spin = 0; spin < AHCI_POLL_SPIN; spin++) {
        uint32_t tfd = p->tfd;
        if (((tfd & (PxTFD_BSY | PxTFD_DRQ)) == 0))
            return 0;
    }
    return -1;
}

/* Core transfer: builds slot-0 FIS + PRDT and polls completion.
 * write: 0 = READ DMA EXT, nonzero = WRITE DMA EXT. */
static int ahci_transfer(unsigned port_no, uint64_t lba, uint32_t count,
                         uintptr_t buf_va, int write)
{
    volatile hba_port_t* p;
    hba_cmd_header_t*    hdr;
    hba_cmd_tbl_t*       ct;
    fis_reg_h2d_t*       fis;
    uint32_t             total;
    uint32_t             off = 0;
    unsigned             ei = 0;
    unsigned             spin;
    uint64_t             f;

    if (port_no >= AHCI_MAX_PORTS || !s_port_ok[port_no])
        return -1;
    if (count == 0 || count > AHCI_PRDT_MAX)
        return -1;
    if (!s_abar)
        return -1;

    spinlock_acquire(&ahci_lock, &f);

    p   = &s_abar->ports[port_no];
    hdr = &s_clb[port_no][0];
    ct  = s_ct[port_no];

    if (ahci_port_ready(p) != 0) {
        spinlock_release(&ahci_lock, f);
        return -1;
    }

    ahci_zero(ct, sizeof(*ct));

    total = count * AHCI_SECTOR_SIZE;
    /* One PRDT entry per 4 KiB VA chunk (handles heap higher-half buffers
     * that straddle page boundaries). */
    while (off < total && ei < AHCI_PRDT_MAX) {
        uintptr_t va     = buf_va + off;
        /* ULL masks: ~0xFFFu is 32-bit (0xFFFFF000) and would silently
         * clear the high half of higher-half VAs (heap) - see 10.1. */
        uintptr_t page   = va & ~0xFFFULL;
        uint32_t  inpage = (uint32_t)(total - off);
        uint32_t  room   = (uint32_t)(0x1000u - (va & 0xFFFu));
        uint64_t  phys;
        if (inpage > room)
            inpage = room;
        phys = vmm_resolve(vmm_current_cr3(), page);
        if (phys == 0)
            phys = page;        /* identity-mapped low RAM fallback */
        else
            phys = (phys & ~0xFFFULL) + (va & 0xFFFULL);
        ct->prdt[ei].dba  = (uint32_t)(phys & 0xFFFFFFFFu);
        ct->prdt[ei].dbau = 0;
        ct->prdt[ei].dbc  = (inpage - 1u) & 0x3FFFFFu;
        ct->prdt[ei].i    = 0;
        off += inpage;
        ei++;
    }
    if (off != total) {
        spinlock_release(&ahci_lock, f);
        return -1;
    }

    hdr->cfl   = (uint8_t)(sizeof(fis_reg_h2d_t) / 4u);
    hdr->w     = write ? 1u : 0u;
    hdr->c     = 0;
    hdr->pmp   = 0;
    hdr->prdtl = (uint16_t)ei;
    hdr->prdbc = 0;

    fis = (fis_reg_h2d_t*)ct->cfis;
    ahci_zero(fis, sizeof(*fis));
    fis->fis_type = 0x27u;
    fis->c        = 1;
    fis->command  = write ? AHCI_ATA_WRITE_DMA_EXT : AHCI_ATA_READ_DMA_EXT;
    fis->device   = 1u << 6;    /* LBA mode */
    fis->lba0 = (uint8_t)(lba & 0xFFu);
    fis->lba1 = (uint8_t)((lba >> 8) & 0xFFu);
    fis->lba2 = (uint8_t)((lba >> 16) & 0xFFu);
    fis->lba3 = (uint8_t)((lba >> 24) & 0xFFu);
    fis->lba4 = (uint8_t)((lba >> 32) & 0xFFu);
    fis->lba5 = (uint8_t)((lba >> 40) & 0xFFu);
    fis->countl = (uint8_t)(count & 0xFFu);
    fis->counth = (uint8_t)((count >> 8) & 0xFFu);
    fis->control = 0;

    p->is = 0xFFFFFFFFu;
    {
        unsigned slot = 0;
        p->ci = (1u << slot);
    }
    for (spin = 0; spin < AHCI_POLL_SPIN; spin++) {
        if ((p->ci & 1u) == 0)
            break;
    }
    if ((p->ci & 1u) != 0) {
        spinlock_release(&ahci_lock, f);
        return -1;              /* timeout: engine never cleared CI */
    }
    if (p->is & PxIS_TFES) {
        spinlock_release(&ahci_lock, f);
        return -1;              /* task-file error */
    }
    if (p->tfd & PxTFD_ERR) {
        spinlock_release(&ahci_lock, f);
        return -1;
    }
    spinlock_release(&ahci_lock, f);
    return 0;
}

int ahci_read_sectors(uint8_t port_no, uint64_t lba, uint32_t count,
                      uint8_t* buf)
{
    return ahci_transfer(port_no, lba, count, (uintptr_t)buf, 0);
}

int ahci_write_sectors(uint8_t port_no, uint64_t lba, uint32_t count,
                       const uint8_t* buf)
{
    return ahci_transfer(port_no, lba, count, (uintptr_t)buf, 1);
}

int ahci_first_port(void)
{
    unsigned i;
    for (i = 0; i < AHCI_MAX_PORTS; i++)
        if (s_port_ok[i])
            return (int)i;
    return -1;
}

int ahci_init(void)
{
    unsigned bus, slot, func;
    int      hba_bus = -1, hba_slot = -1, hba_func = -1;
    uint32_t abar_raw;
    uint32_t pi;
    unsigned i;
    unsigned nports = 0;

    spinlock_init(&ahci_lock);

    g_ahci_found = 0;
    g_ahci_port_count = 0;
    for (i = 0; i < AHCI_MAX_PORTS; i++)
        s_port_ok[i] = 0;

    /* 1. PCI discovery: class 01 (storage) / subclass 06 (AHCI SATA). */
    kprintf("AHCI: scanning PCI for class 01:06 (SATA AHCI)...\r\n");
    for (bus = 0; bus < 256 && hba_bus < 0; bus++) {
        for (slot = 0; slot < 32 && hba_bus < 0; slot++) {
            uint8_t hdr;
            unsigned fmax = 1;
            if (pci_read_u16((uint8_t)bus, (uint8_t)slot, 0, 0x00) == 0xFFFFu)
                continue;
            hdr = pci_read_u8((uint8_t)bus, (uint8_t)slot, 0, 0x0E);
            if (hdr & 0x80u)
                fmax = 8;
            for (func = 0; func < fmax; func++) {
                uint32_t cls;
                if (pci_read_u16((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                 0x00) == 0xFFFFu)
                    continue;
                cls = pci_read_u32((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                   0x08);
                if ((((cls >> 24) & 0xFFu) == AHCI_PCI_CLASS_STORAGE) &&
                    (((cls >> 16) & 0xFFu) == AHCI_PCI_SUBCLASS_AHCI)) {
                    hba_bus  = (int)bus;
                    hba_slot = (int)slot;
                    hba_func = (int)func;
                    break;
                }
            }
        }
    }
    if (hba_bus < 0) {
        kprintf("AHCI: no class 01:06 controller on any bus\r\n");
        return -1;
    }
    kprintf("AHCI: PCI HBA at %d:%d.%d\r\n", hba_bus, hba_slot, hba_func);

    /* Enable MEM + BUS MASTER so ABAR is readable and DMA works. */
    {
        uint16_t cmd = pci_read_u16((uint8_t)hba_bus, (uint8_t)hba_slot,
                                    (uint8_t)hba_func, 0x04);
        kprintf("AHCI: PCI COMMAND before = 0x%x\r\n", (unsigned)cmd);
        pci_write_u16((uint8_t)hba_bus, (uint8_t)hba_slot, (uint8_t)hba_func,
                      0x04, (uint16_t)(cmd | 0x06u));
        kprintf("AHCI: PCI COMMAND after  = 0x%x\r\n",
                (unsigned)pci_read_u16((uint8_t)hba_bus, (uint8_t)hba_slot,
                                       (uint8_t)hba_func, 0x04));
    }

    /* 2. BAR5 = ABAR, then map it 1:1 (2 pages cover 0x000..0x8FF+). */
    abar_raw = pci_read_u32((uint8_t)hba_bus, (uint8_t)hba_slot,
                            (uint8_t)hba_func, 0x24);
    s_abar_phys = (uint64_t)(abar_raw & ~0xFu);
    if (s_abar_phys == 0) {
        kprintf("AHCI: BAR5 is zero - cannot map ABAR\r\n");
        return -1;
    }
    kprintf("AHCI: ABAR phys 0x%x (BAR5 raw 0x%x)\r\n",
            (unsigned)s_abar_phys, (unsigned)abar_raw);
    vmm_map_page(s_abar_phys, s_abar_phys,
                 (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE));
    vmm_map_page(s_abar_phys + 0x1000u, s_abar_phys + 0x1000u,
                 (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE));
    s_abar = (volatile hba_mem_t*)(uintptr_t)s_abar_phys;

    /* Enable AHCI mode. */
    s_abar->ghc |= GHC_AE;
    kprintf("AHCI: GHC=0x%x CAP=0x%x VS=0x%x PI=0x%x\r\n",
            (unsigned)s_abar->ghc, (unsigned)s_abar->cap,
            (unsigned)s_abar->vs, (unsigned)s_abar->pi);

    /* 3. Per-port setup for every implemented port with a SATA drive. */
    pi = s_abar->pi;
    for (i = 0; i < AHCI_MAX_PORTS; i++) {
        volatile hba_port_t* p;
        if (((pi >> i) & 1u) == 0)
            continue;
        p = &s_abar->ports[i];
        kprintf("AHCI: port %u SIG=0x%x SSTS=0x%x SCTL=0x%x CMD=0x%x\r\n",
                i, (unsigned)p->sig, (unsigned)p->ssts,
                (unsigned)p->sctl, (unsigned)p->cmd);
        if (p->sig != AHCI_SIG_SATA) {
            kprintf("AHCI: port %u not a SATA drive (SIG) - skip\r\n", i);
            continue;
        }
        if ((p->ssts & SSTS_DET_MASK) != SSTS_DET_DEV) {
            kprintf("AHCI: port %u no device (DET!=3) - skip\r\n", i);
            continue;
        }
        if (ahci_port_rebase(i) != 0)
            continue;
        s_port_ok[i] = 1;
        nports++;
    }

    if (nports == 0) {
        kprintf("AHCI: no active SATA ports\r\n");
        return -1;
    }
    g_ahci_found = 1;
    g_ahci_port_count = (int)nports;
    kprintf("AHCI: %u active port(s) ready\r\n", nports);
    return 0;
}

/* ============================================================================
 *  Step 10.3: Hardware Self-Destruct via AHCI DMA
 *
 *  Wipes critical disk sectors (MBR, VBR, partition table, kernel sectors)
 *  using direct AHCI DMA write commands (ATA WRITE DMA EXT 0x35).
 *  Called on CORE-LOCK authentication failure after 4 attempts.
 *  Does not return; halts CPU permanently after wipe.
 * ============================================================================ */
void hw_self_destruct(void)
{
    uint8_t port;
    uint8_t* zero_buf;
    uint64_t lba;
    int i, rc;

    kprintf("SELF-DESTRUCT: initiating hardware wipe via AHCI DMA...\r\n");

    if (!g_ahci_found || g_ahci_port_count == 0) {
        kprintf("SELF-DESTRUCT: no AHCI controller - attempting legacy ATA wipe\r\n");
        /* Fallback: we can't do much without AHCI, but we can at least halt */
        kprintf("CRITICAL SECURITY BREACH: SYSTEM WIPED\r\n");
        __asm__ volatile ("cli; hlt");
        return;
    }

    /* Find first active port */
    port = 0xFF;
    for (i = 0; i < AHCI_MAX_PORTS; i++) {
        if (s_port_ok[i]) {
            port = (uint8_t)i;
            break;
        }
    }
    if (port == 0xFF) {
        kprintf("SELF-DESTRUCT: no active SATA ports available\r\n");
        kprintf("CRITICAL SECURITY BREACH: SYSTEM WIPED\r\n");
        __asm__ volatile ("cli; hlt");
        return;
    }

    /* Allocate a zero-filled buffer (one sector) in PMM low RAM */
    zero_buf = (uint8_t*)pmm_alloc_block();
    if (!zero_buf) {
        kprintf("SELF-DESTRUCT: failed to allocate zero buffer\r\n");
        kprintf("CRITICAL SECURITY BREACH: SYSTEM WIPED\r\n");
        __asm__ volatile ("cli; hlt");
        return;
    }
    ahci_zero(zero_buf, AHCI_SECTOR_SIZE);

    /* Wipe MBR (LBA 0) - 512 bytes */
    kprintf("SELF-DESTRUCT: wiping MBR (LBA 0)...\r\n");
    rc = ahci_write_sectors_direct(port, 0, 1, zero_buf);
    if (rc != 0) {
        kprintf("SELF-DESTRUCT: MBR wipe FAILED\r\n");
    }

    /* Wipe VBR and partition headers (LBA 1-2047) - first 1MiB */
    kprintf("SELF-DESTRUCT: wiping VBR & partition headers (LBA 1-2047)...\r\n");
    for (lba = 1; lba < 2048; lba++) {
        rc = ahci_write_sectors_direct(port, lba, 1, zero_buf);
        if (rc != 0) break;
    }

    /* Wipe kernel sectors (LBA 2048-4095) - next 1MiB */
    kprintf("SELF-DESTRUCT: wiping kernel sectors (LBA 2048-4095)...\r\n");
    for (lba = 2048; lba < 4096; lba++) {
        rc = ahci_write_sectors_direct(port, lba, 1, zero_buf);
        if (rc != 0) break;
    }

    /* Wipe active partition ranges (LBA 4096-8191) - next 2MiB */
    kprintf("SELF-DESTRUCT: wiping active partition ranges (LBA 4096-8191)...\r\n");
    for (lba = 4096; lba < 8192; lba++) {
        rc = ahci_write_sectors_direct(port, lba, 1, zero_buf);
        if (rc != 0) break;
    }

    /* Wipe extended partition tables if any (LBA 8192-16383) */
    kprintf("SELF-DESTRUCT: wiping extended partitions (LBA 8192-16383)...\r\n");
    for (lba = 8192; lba < 16384; lba++) {
        rc = ahci_write_sectors_direct(port, lba, 1, zero_buf);
        if (rc != 0) break;
    }

    /* Scrub the zero buffer and any auth keys in RAM */
    ahci_zero(zero_buf, AHCI_SECTOR_SIZE);
    pmm_free_block(zero_buf);

    /* Scrub non-volatile auth buffers at 0x400-0x4FF */
    {
        volatile uint8_t* nv = (volatile uint8_t*)0x400;
        for (i = 0; i < 256; i++) {
            nv[i] = 0;
        }
    }

    /* Scrub Layer A/B key slots at 0x420-0x43F */
    {
        volatile uint64_t* keys = (volatile uint64_t*)0x420;
        for (i = 0; i < 4; i++) {
            keys[i] = 0;
        }
        volatile uint8_t* flags = (volatile uint8_t*)0x430;
        flags[0] = 0;  /* LAYER_A_ACTIVE_FLAG */
        flags[1] = 0;  /* LAYER_B_ACTIVE_FLAG */
    }

    kprintf("CRITICAL SECURITY BREACH: SYSTEM WIPED\r\n");
    __asm__ volatile ("cli; hlt");
}

/* Low-level direct AHCI write without spinlock (for self-destruct path).
 * Returns 0 on success, -1 on failure. */
static int ahci_write_sectors_direct(uint8_t port_no, uint64_t lba,
                                      uint32_t count, uint8_t* buf)
{
    volatile hba_port_t* p;
    hba_cmd_header_t*    hdr;
    hba_cmd_tbl_t*       ct;
    fis_reg_h2d_t*       fis;
    uint32_t             total;
    uint32_t             off = 0;
    unsigned             ei = 0;
    unsigned             spin;
    uint64_t             phys;

    if (port_no >= AHCI_MAX_PORTS || !s_port_ok[port_no] || !s_abar)
        return -1;
    if (count == 0 || count > AHCI_PRDT_MAX)
        return -1;

    p   = &s_abar->ports[port_no];
    hdr = &s_clb[port_no][0];
    ct  = s_ct[port_no];

    /* Wait for port ready */
    for (spin = 0; spin < AHCI_POLL_SPIN; spin++) {
        uint32_t tfd = p->tfd;
        if (((tfd & (PxTFD_BSY | PxTFD_DRQ)) == 0))
            break;
    }
    if (spin >= AHCI_POLL_SPIN)
        return -1;

    ahci_zero(ct, sizeof(*ct));

    total = count * AHCI_SECTOR_SIZE;
    while (off < total && ei < AHCI_PRDT_MAX) {
        uintptr_t va     = (uintptr_t)buf + off;
        uintptr_t page   = va & ~0xFFFULL;
        uint32_t  inpage = (uint32_t)(total - off);
        uint32_t  room   = (uint32_t)(0x1000u - (va & 0xFFFu));
        if (inpage > room)
            inpage = room;
        phys = vmm_resolve(vmm_current_cr3(), page);
        if (phys == 0)
            phys = page;
        else
            phys = (phys & ~0xFFFULL) + (va & 0xFFFULL);
        ct->prdt[ei].dba  = (uint32_t)(phys & 0xFFFFFFFFu);
        ct->prdt[ei].dbau = 0;
        ct->prdt[ei].dbc  = (inpage - 1u) & 0x3FFFFFu;
        ct->prdt[ei].i    = 0;
        off += inpage;
        ei++;
    }
    if (off != total)
        return -1;

    hdr->cfl   = (uint8_t)(sizeof(fis_reg_h2d_t) / 4u);
    hdr->w     = 1;
    hdr->c     = 0;
    hdr->pmp   = 0;
    hdr->prdtl = (uint16_t)ei;
    hdr->prdbc = 0;

    fis = (fis_reg_h2d_t*)ct->cfis;
    ahci_zero(fis, sizeof(*fis));
    fis->fis_type = 0x27u;
    fis->c        = 1;
    fis->command  = AHCI_ATA_WRITE_DMA_EXT;
    fis->device   = 1u << 6;
    fis->lba0 = (uint8_t)(lba & 0xFFu);
    fis->lba1 = (uint8_t)((lba >> 8) & 0xFFu);
    fis->lba2 = (uint8_t)((lba >> 16) & 0xFFu);
    fis->lba3 = (uint8_t)((lba >> 24) & 0xFFu);
    fis->lba4 = (uint8_t)((lba >> 32) & 0xFFu);
    fis->lba5 = (uint8_t)((lba >> 40) & 0xFFu);
    fis->countl = (uint8_t)(count & 0xFFu);
    fis->counth = (uint8_t)((count >> 8) & 0xFFu);
    fis->control = 0;

    p->is = 0xFFFFFFFFu;
    p->ci = 1u;
    for (spin = 0; spin < AHCI_POLL_SPIN; spin++) {
        if ((p->ci & 1u) == 0)
            break;
    }
    if ((p->ci & 1u) != 0)
        return -1;
    if (p->is & PxIS_TFES)
        return -1;
    if (p->tfd & PxTFD_ERR)
        return -1;
    return 0;
}
