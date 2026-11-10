#ifndef MOP_AHCI_H
#define MOP_AHCI_H

#include <stdint.h>
#include "spinlock.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - AHCI / SATA controller driver (Step 9.1)
 *
 *  Discovers AHCI HBAs on PCI (class 0x01 / subclass 0x06), maps BAR5 (ABAR),
 *  brings up active SATA ports (signature 0x00000101) with DMA-safe command
 *  lists / FIS buffers / command tables, and performs 48-bit LBA sector
 *  DMA reads/writes (ATA READ DMA EXT 0x25 / WRITE DMA EXT 0x35).
 *
 *  Addressing discipline (same as e1000): DMA structures live in PMM low RAM
 *  (< 128 MiB, identity-mapped) so phys == vaddr for the CPU; data buffers
 *  passed to read/write may be anywhere - each 4 KiB chunk is resolved to
 *  its physical frame via vmm_resolve() and described by a PRDT entry.
 * ------------------------------------------------------------------------- */

/* PCI class codes for AHCI. */
#define AHCI_PCI_CLASS_STORAGE  0x01u
#define AHCI_PCI_SUBCLASS_AHCI  0x06u

/* SATA drive signature (PxSIG when a SATA disk is attached). */
#define AHCI_SIG_SATA           0x00000101u

/* ATA commands issued inside the H2D FIS. */
#define AHCI_ATA_READ_DMA_EXT   0x25u
#define AHCI_ATA_WRITE_DMA_EXT  0x35u

#define AHCI_MAX_PORTS          32u
#define AHCI_CMD_SLOTS          32u
#define AHCI_PRDT_MAX           8u        /* entries per command table */
#define AHCI_SECTOR_SIZE        512u

/* HBA memory registers (ABAR), Intel AHCI spec 1.3 section 3. */
typedef struct __attribute__((packed)) hba_port {
    volatile uint32_t clb;        /* 0x00 command list base (low)  */
    volatile uint32_t clbu;       /* 0x04 command list base (high) */
    volatile uint32_t fb;         /* 0x08 FIS base (low)           */
    volatile uint32_t fbu;        /* 0x0C FIS base (high)          */
    volatile uint32_t is;         /* 0x10 interrupt status         */
    volatile uint32_t ie;         /* 0x14 interrupt enable         */
    volatile uint32_t cmd;        /* 0x18 command and status       */
    volatile uint32_t rsv0;       /* 0x1C reserved                 */
    volatile uint32_t tfd;        /* 0x20 task file data           */
    volatile uint32_t sig;        /* 0x24 signature                */
    volatile uint32_t ssts;       /* 0x28 SATA status (SCR0)       */
    volatile uint32_t sctl;       /* 0x2C SATA control (SCR2)      */
    volatile uint32_t serr;       /* 0x30 SATA error (SCR1)        */
    volatile uint32_t sact;       /* 0x34 SATA active              */
    volatile uint32_t ci;         /* 0x38 command issue            */
    volatile uint32_t sntf;       /* 0x3C notification             */
    volatile uint32_t fbs;        /* 0x40 FIS-based switching      */
    volatile uint32_t rsv1[11];
    volatile uint32_t vendor[4];
} hba_port_t;

typedef struct __attribute__((packed)) hba_mem {
    volatile uint32_t cap;        /* 0x00 capabilities             */
    volatile uint32_t ghc;        /* 0x04 global host control      */
    volatile uint32_t is;         /* 0x08 interrupt status         */
    volatile uint32_t pi;         /* 0x0C ports implemented        */
    volatile uint32_t vs;         /* 0x10 version                  */
    volatile uint32_t boc;        /* 0x14 BIOS/OS handoff          */
    volatile uint32_t ccc_ctl;    /* 0x18 CCC control              */
    volatile uint32_t ccc_pts;    /* 0x1C CCC ports                */
    volatile uint32_t em_loc;     /* 0x20 enclosure management     */
    volatile uint32_t em_ctl;     /* 0x24 enclosure management     */
    volatile uint32_t cap2;       /* 0x28 capabilities extended    */
    volatile uint32_t bohc;       /* 0x2C BIOS/OS handoff control  */
    uint8_t           rsv[0xA0 - 0x30];
    uint8_t           vendor[0x100 - 0xA0];
    hba_port_t        ports[32];  /* 0x100..0x8FF                  */
} hba_mem_t;

/* Command header (one per slot, 32 per port; table is 1 KiB, 1K-aligned). */
typedef struct __attribute__((packed)) hba_cmd_header {
    uint8_t  cfl   : 5;           /* command FIS length (dwords)   */
    uint8_t  a     : 1;           /* ATAPI                         */
    uint8_t  w     : 1;           /* write (1) / read (0)          */
    uint8_t  p     : 1;           /* prefetchable                  */
    uint8_t  r     : 1;           /* reset                         */
    uint8_t  b     : 1;           /* BIST                          */
    uint8_t  c     : 1;           /* clear busy on R_OK            */
    uint8_t  rsv0  : 1;
    uint8_t  pmp   : 4;           /* port multiplier port          */
    uint16_t prdtl;               /* PRDT entries count            */
    volatile uint32_t prdbc;      /* bytes transferred             */
    uint32_t ctba;                /* command table base (low)      */
    uint32_t ctbau;               /* command table base (high)     */
    uint32_t rsv1[4];
} hba_cmd_header_t;

/* PRDT entry: 4 MiB max per entry (byte-count field is 22 bits, 0-based). */
typedef struct __attribute__((packed)) hba_prdt {
    uint32_t dba;                 /* data base address (low)       */
    uint32_t dbau;                /* data base address (high)      */
    uint32_t rsv0;
    uint32_t dbc   : 22;          /* byte count - 1 (max 4M-1)     */
    uint32_t rsv1  : 9;
    uint32_t i     : 1;           /* interrupt on completion       */
} hba_prdt_t;

/* Command table: CFIS + ATAPI + reserved + PRDT (128-byte aligned). */
typedef struct __attribute__((packed)) hba_cmd_tbl {
    uint8_t  cfis[64];
    uint8_t  acmd[16];
    uint8_t  rsv[48];
    hba_prdt_t prdt[AHCI_PRDT_MAX];
} hba_cmd_tbl_t;

/* Register FIS, Host-to-Device (27h). LBA48, one command per FIS. */
typedef struct __attribute__((packed)) fis_reg_h2d {
    uint8_t  fis_type;            /* 0x27 = Reg H2D                */
    uint8_t  pmport : 4;
    uint8_t  rsv0   : 3;
    uint8_t  c      : 1;           /* 1 = command                   */
    uint8_t  command;
    uint8_t  featurel;
    uint8_t  lba0, lba1, lba2;
    uint8_t  device;
    uint8_t  lba3, lba4, lba5;
    uint8_t  featureh;
    uint8_t  countl, counth;
    uint8_t  icc;
    uint8_t  control;
    uint8_t  rsv1[4];
} fis_reg_h2d_t;

extern int g_ahci_found;          /* 1 when an AHCI HBA was initialised */
extern int g_ahci_port_count;     /* number of active SATA ports set up */
extern spinlock_t ahci_lock;      /* Step 10.2: guards per-port DMA structures + command queues */

/* Discover the AHCI HBA, map ABAR, and bring up every active SATA port.
 * Returns 0 on success (at least one port), -1 when no HBA/port found. */
int ahci_init(void);

/* DMA one or more 512 B sectors. count: 1..AHCI_PRDT_MAX (one 4 KiB-safe
 * PRDT entry per 4 KiB page of buf). buf may be any mapped VA (heap or
 * identity); each page is resolved to phys via vmm_resolve().
 * Returns 0 on success, -1 on error/timeout. */
int ahci_read_sectors(uint8_t port_no, uint64_t lba, uint32_t count,
                      uint8_t* buf);
int ahci_write_sectors(uint8_t port_no, uint64_t lba, uint32_t count,
                       const uint8_t* buf);

/* First usable (initialised SATA) port number, or -1 when none. */
int ahci_first_port(void);

/* Step 10.3: Hardware self-destruct via AHCI DMA - wipes MBR/VBR, partition headers,
 * and kernel sectors with zeros. Called on authentication failure after 4 attempts.
 * Does not return; halts CPU after wipe. */
void hw_self_destruct(void);

#endif /* MOP_AHCI_H */
