#ifndef MOP_ATA_H
#define MOP_ATA_H

/* ----------------------------------------------------------------------------
 *  MOP OS - ATA / IDE hard disk driver, 28-bit LBA, PIO mode (Step 3.3)
 *
 *  The host's classic ATA (IDE) interface lives on TWO sibling 8-port blocks
 *  mapped into the legacy ISA I/O space; this driver owns the PRIMARY pair
 *  (also called "channel 0"):
 *
 *      PRIMARY IO registers        offset      access used here
 *      -----------------------------------------------------------------
 *      Data                     0x1F0 + 0     inw/outw  (16-bit PIO bus)
 *      Error/Features           0x1F0 + 1     on writes: features slot
 *      Sector Count             0x1F0 + 2     N sectors (we always use 1)
 *      LBA Low                  0x1F0 + 3     lba bits [ 7:0]
 *      LBA Mid                  0x1F0 + 4     lba bits [15:8]
 *      LBA High                 0x1F0 + 5     lba bits [23:16]
 *      Drive/Head               0x1F0 + 6     0xE0 | lba bits [27:24]
 *      Status (read) / Command
 *        (write)                0x1F0 + 7     polling target + command latch
 *
 *  LBA28 ADDRESSING: a 28-bit LBA reaches 2^28 * 512 B = 128 GiB.  Bits
 *  27..24 ride in the Drive/Head register (OR'd into 0xE0 = LBA mode +
 *  master drive); the low 24 bits are split across the three LBA byte ports.
 *
 *  The Data register is a 16-bit-wide FIFO: sector data moves as 256 words
 *  of 16 bits each (256 * 2 = 512 bytes), transferred with the x86 inw/outw
 *  instructions.  Each 16-bit word is little-endian on the wire: the LSB of
 *  the first word lands at buffer[0].
 * ------------------------------------------------------------------------- */

/* Primary ATA channel register block base (0x1F0). */
#define ATA_PRIMARY_BASE    0x1F0u
#define ATA_DATA            (ATA_PRIMARY_BASE + 0u)   /* 16-bit data FIFO     */
#define ATA_ERROR_FEATURES  (ATA_PRIMARY_BASE + 1u)   /* error on read/iowrite */
#define ATA_SECTOR_COUNT    (ATA_PRIMARY_BASE + 2u)   /* sectors per command  */
#define ATA_LBA_LO          (ATA_PRIMARY_BASE + 3u)   /* lba[7:0]             */
#define ATA_LBA_MID         (ATA_PRIMARY_BASE + 4u)   /* lba[15:8]            */
#define ATA_LBA_HI          (ATA_PRIMARY_BASE + 5u)   /* lba[23:16]           */
#define ATA_DRIVE_SELECT    (ATA_PRIMARY_BASE + 6u)   /* lba[27:24] | 0xE0    */
#define ATA_COMMAND         (ATA_PRIMARY_BASE + 7u)   /* command (write)      */
#define ATA_STATUS          (ATA_PRIMARY_BASE + 7u)   /* status  (read)       */

/* Status register bit definitions (read of 0x1F7). */
#define ATA_STAT_BSY        0x80u   /* controller busy; ignore other bits     */
#define ATA_STAT_DRDY       0x40u   /* drive ready for a command              */
#define ATA_STAT_DRQ        0x08u   /* data request: 256 words are pending    */
#define ATA_STAT_ERR        0x01u   /* previous command failed (see Error reg) */

/* ATA command codes used by this driver. */
#define ATA_CMD_READ        0x20u   /* "Read Sectors"  (PIO, LBA28)           */
#define ATA_CMD_WRITE       0x30u   /* "Write Sectors" (PIO, LBA28)           */
#define ATA_CMD_IDENTIFY    0xECu   /* "Identify Drive" - 256 words of ID      */
#define ATA_CMD_CACHE_FLUSH 0xE7u   /* flush the drive's write cache          */

/* Drive/Head select: 0xE0 = LBA mode + master (drive 0) on the primary bus.
 * LBA28 bits 27..24 are OR'ed into the low nibble. */
#define ATA_DRIVE_MASTER    0xE0u

/* Sector geometry constants. */
#define ATA_SECTOR_SIZE     512u    /* bytes per logical sector               */
#define ATA_SECTOR_WORDS    (ATA_SECTOR_SIZE / 2u)   /* = 256 words of 16 bits */

/* Poll timeouts (poll loops must terminate if no drive is attached). */
#define ATA_POLL_TIMEOUT    1000000u

int  ata_init(void);                 /* 0 = drive present, -1 = bus empty */
int  ata_read_sector(uint32_t lba, uint8_t* buffer);
int  ata_write_sector(uint32_t lba, const uint8_t* buffer);

#endif /* MOP_ATA_H */