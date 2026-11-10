#ifndef MOP_FAT32_H
#define MOP_FAT32_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - FAT32 volume driver (Steps 9.2 + 9.3)
 *
 *  FAT32 volume over the Step 9.1 AHCI DMA engine: BPB parse, FAT
 *  cluster-chain walks, directory scans, whole-file loads (9.2) plus free
 *  cluster allocation, 8.3 entry creation and file writing with AHCI DMA
 *  (9.3). Root directory is a cluster chain (no fixed region).
 *
 *  LIMITS (documented, FAT32 spec subset): 512 B sectors only, short (8.3)
 *  names, root-directory files only, no LFN (0x0F entries skipped), no
 *  subdirectory traversal, no FSInfo free-count maintenance (counts go
 *  stale - harmless: the driver scans the FAT for free clusters).
 * ------------------------------------------------------------------------- */

#define FAT32_SECTOR_SIZE   512u
#define FAT32_EOC_MIN       0x0FFFFFF8u   /* >= this = end-of-chain marker */

/* BIOS Parameter Block + FAT32 extended block (offsets per FAT spec).
 * Packed to overlay sector 0 (or the partition boot sector) directly. */
typedef struct __attribute__((packed)) fat32_bpb {
    uint8_t  jmp[3];
    uint8_t  oem[8];
    uint16_t bytes_per_sector;    /* +11, must be 512               */
    uint8_t  sectors_per_cluster; /* +13                             */
    uint16_t reserved_sectors;    /* +14                             */
    uint8_t  num_fats;            /* +16                             */
    uint16_t root_entries;        /* +17, 0 on FAT32                 */
    uint16_t total_sectors_16;    /* +19, 0 when >= 65535            */
    uint8_t  media;               /* +21                             */
    uint16_t fat_size_16;         /* +22, 0 on FAT32                 */
    uint16_t sectors_per_track;   /* +24                             */
    uint16_t num_heads;           /* +26                             */
    uint32_t hidden_sectors;      /* +28                             */
    uint32_t total_sectors_32;    /* +32                             */
    uint32_t fat_size_32;         /* +36 sectors per FAT             */
    uint16_t ext_flags;           /* +40                             */
    uint16_t fs_version;          /* +42                             */
    uint32_t root_cluster;        /* +44 first data cluster of root  */
    uint16_t fs_info;             /* +48                             */
    uint16_t backup_boot;         /* +50                             */
    uint8_t  reserved[12];        /* +52                             */
    uint8_t  drive_number;        /* +64                             */
    uint8_t  reserved1;           /* +65                             */
    uint8_t  boot_sig;            /* +66 (0x29 = extended present)   */
    uint32_t volume_id;           /* +67                             */
    uint8_t  volume_label[11];    /* +71                             */
    uint8_t  fs_type[8];          /* +82 ("FAT32   ")                */
} fat32_bpb_t;

/* Classic 32-byte directory entry (short name only). */
typedef struct __attribute__((packed)) fat32_dir_entry {
    uint8_t  name[11];            /* 8.3, space-padded, uppercase    */
    uint8_t  attr;                /* 0x01 RO, 0x02 HID, 0x04 SYS,    */
                                  /* 0x08 VOL, 0x0F LFN, 0x10 DIR   */
    uint8_t  nt_res;              /* NT reserved                     */
    uint8_t  crt_time_tenth;
    uint16_t crt_time, crt_date, last_access;
    uint16_t cluster_hi;
    uint16_t write_time, write_date;
    uint16_t cluster_lo;
    uint32_t file_size;
} fat32_dir_entry_t;

/* Attribute bits. */
#define FAT32_ATTR_READ_ONLY  0x01u
#define FAT32_ATTR_HIDDEN     0x02u
#define FAT32_ATTR_SYSTEM     0x04u
#define FAT32_ATTR_VOLUME     0x08u
#define FAT32_ATTR_DIR        0x10u
#define FAT32_ATTR_ARCHIVE    0x20u
#define FAT32_ATTR_LFN        0x0Fu

extern int g_fat32_ready;         /* 1 after a successful fat32_init() */

/* Parse the volume on `ahci_port`: reads LBA 0 (superfloppy boot sector or
 * MBR + partition offset), validates 0x55AA, derives fat_start_lba,
 * cluster_start_lba and latches geometry. Returns 0 on success, -1. */
int fat32_init(uint8_t ahci_port);

/* FAT lookup: next cluster in the chain, or >= FAT32_EOC_MIN at the end.
 * Returns 0 on disk error (cluster 0/1 are never valid data clusters). */
uint32_t fat32_get_next_cluster(uint32_t cluster);

/* Read one whole cluster (sectors_per_cluster x 512 B) into buf
 * (buf must hold a full cluster). Returns 0 on success, -1. */
int fat32_read_cluster(uint32_t cluster, uint8_t* buf);

/* Scan the directory chain starting at dir_cluster for `filename`
 * ("TEST.TXT", case-insensitive, "NAME" or "NAME.EXT"). Found entry is
 * copied to out_entry. Returns 0 on success, -1 when missing/error. */
int fat32_find_entry(uint32_t dir_cluster, const char* filename,
                     fat32_dir_entry_t* out_entry);

/* Load a root-directory file's payload: resolve + follow the chain into buf
 * (cap max_size). Returns bytes copied, or -1 on error/truncation risk
 * (file larger than max_size is an error, never a silent cut). */
int fat32_read_file(const char* filename, uint8_t* buf, uint32_t max_size);

/* ---- Step 9.3 write path (AHCI DMA via ahci_write_sectors) ---- */

/* Scan the FAT for a free entry (0x00000000) from cluster 2 up, mark it
 * 0x0FFFFFFF (EOC) in every FAT copy, zero its data cluster on disk, and
 * return it. Returns 0 when the volume is full or on disk error. */
uint32_t fat32_alloc_cluster(void);

/* Write one whole cluster (sectors_per_cluster x 512 B) from buf.
 * Returns 0 on success, -1. */
int fat32_write_cluster(uint32_t cluster, const uint8_t* buf);

/* Create a fresh 8.3 entry in dir_cluster's chain (fails when the name
 * already exists): format the name, take the first 0x00/0xE5 slot, extend
 * the directory by one zeroed cluster when full, then commit to disk.
 * Returns 0 on success, -1. */
int fat32_create_entry(uint32_t dir_cluster, const char* filename,
                       uint32_t start_cluster, uint32_t size);

/* Create or overwrite a root-directory file: grow/shrink its FAT chain
 * (freeing surplus clusters), stream buf through ahci_write_sectors(),
 * and commit the directory entry. Empty files (size 0) get start_cluster 0.
 * Returns bytes written, or -1 on error. */
int fat32_write_file(const char* filename, const uint8_t* buf, uint32_t size);

/* Volume introspection for logs / shell. */
uint32_t fat32_root_cluster(void);
uint32_t fat32_sectors_per_cluster(void);
uint32_t fat32_fat_start(void);
uint32_t fat32_data_start(void);

#endif /* MOP_FAT32_H */
