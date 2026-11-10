#include <stdint.h>
#include "fat32.h"
#include "ahci.h"
#include "pmm.h"
#include "heap.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - FAT32 driver : implementation (Steps 9.2 + 9.3)
 *
 *  All disk I/O funnels through ahci_read/write_sectors() in whole-sector
 *  units; multi-sector cluster transfers are single DMA calls (count = spc
 *  <= 8, the AHCI PRDT cap). Scratch sector memory is one static BSS page
 *  (resolved to phys by the AHCI layer, so higher-half is fine);
 *  cluster-sized windows are kmalloc'd per call (freed before return).
 *
 *  WRITE DISCIPLINE (9.3): FAT updates are mirrored to every FAT copy
 *  (read-modify-write of the owning sector per copy). Order per mutation is
 *  data-first, FAT-second, directory-last, so a torn write can only leak a
 *  cluster, never expose garbage bytes through a committed entry.
 * ------------------------------------------------------------------------- */

int g_fat32_ready;

static uint8_t  s_port;
static uint16_t s_bytes_per_sector;
static uint8_t  s_sectors_per_cluster;
static uint16_t s_reserved_sectors;
static uint8_t  s_num_fats;
static uint32_t s_fat_size;
static uint32_t s_part_lba;           /* partition offset (0 = superfloppy) */
static uint32_t s_fat_start_lba;      /* first sector of FAT #0             */
static uint32_t s_data_start_lba;     /* first sector of cluster #2         */
static uint32_t s_root_cluster;
static uint32_t s_total_sectors;

/* One scratch DMA sector (BSS: AHCI resolves its phys per page). */
static uint8_t s_scratch[FAT32_SECTOR_SIZE];

static int fat32_rd(uint32_t lba, uint32_t count, uint8_t* buf)
{
    return ahci_read_sectors(s_port, (uint64_t)(s_part_lba + lba),
                             count, buf);
}

static int fat32_wr(uint32_t lba, uint32_t count, const uint8_t* buf)
{
    return ahci_write_sectors(s_port, (uint64_t)(s_part_lba + lba),
                              count, buf);
}

uint32_t fat32_root_cluster(void)        { return s_root_cluster; }
uint32_t fat32_sectors_per_cluster(void) { return s_sectors_per_cluster; }
uint32_t fat32_fat_start(void)           { return s_part_lba + s_fat_start_lba; }
uint32_t fat32_data_start(void)          { return s_part_lba + s_data_start_lba; }

/* Uppercase one ASCII char (names compare case-insensitively). */
static char fat_up(char c)
{
    if (c >= 'a' && c <= 'z')
        return (char)(c - 32);
    return c;
}

/* Build an 11-char padded 8.3 image of `filename` into out83. */
static void fat83(const char* filename, char out83[11])
{
    unsigned i, n = 0, e = 0;
    for (i = 0; i < 11; i++)
        out83[i] = ' ';
    while (filename[n] && filename[n] != '.' && n < 8) {
        out83[n] = fat_up(filename[n]);
        n++;
    }
    while (filename[n] && filename[n] != '.')
        n++;
    if (filename[n] == '.') {
        n++;
        while (filename[n] && e < 3)
            out83[8 + e++] = fat_up(filename[n++]);
    }
}

int fat32_init(uint8_t ahci_port)
{
    fat32_bpb_t* bpb = (fat32_bpb_t*)s_scratch;
    uint32_t     boot_lba = 0;
    unsigned     pi;

    g_fat32_ready = 0;
    s_port = ahci_port;

    if (fat32_rd(0, 1, s_scratch) != 0) {
        kprintf("FAT32: LBA 0 read failed\r\n");
        return -1;
    }
    if (s_scratch[510] != 0x55u || s_scratch[511] != 0xAAu) {
        kprintf("FAT32: bad boot signature\r\n");
        return -1;
    }

    /* Superfloppy (boot sector at LBA 0) when "FAT32" sits at offset 82
     * ("FAT32   ": F=82 A=83 T=84 3=85 2=86); otherwise treat LBA 0 as an
     * MBR and follow the first non-empty partition with a FAT32 type. */
    if (s_scratch[82] == 'F' && s_scratch[83] == 'A' &&
        s_scratch[84] == 'T' && s_scratch[85] == '3' &&
        s_scratch[86] == '2') {
        boot_lba = 0;
    } else {
        int found = 0;
        for (pi = 0; pi < 4; pi++) {
            const uint8_t* pe = s_scratch + 446 + pi * 16;
            uint8_t  ptype    = pe[4];
            uint32_t start    = (uint32_t)pe[8] | ((uint32_t)pe[9] << 8) |
                                ((uint32_t)pe[10] << 16) | ((uint32_t)pe[11] << 24);
            if ((ptype == 0x0Bu || ptype == 0x0Cu) && start != 0) {
                boot_lba = start;
                found    = 1;
                break;
            }
        }
        if (!found) {
            kprintf("FAT32: no FAT32 boot sector or MBR partition\r\n");
            return -1;
        }
        if (fat32_rd(boot_lba, 1, s_scratch) != 0) {
            kprintf("FAT32: partition boot sector read failed\r\n");
            return -1;
        }
        if (s_scratch[510] != 0x55u || s_scratch[511] != 0xAAu) {
            kprintf("FAT32: bad partition boot signature\r\n");
            return -1;
        }
    }

    if (bpb->bytes_per_sector != FAT32_SECTOR_SIZE) {
        kprintf("FAT32: unsupported sector size %u\r\n",
                (unsigned)bpb->bytes_per_sector);
        return -1;
    }
    if (bpb->sectors_per_cluster == 0 || bpb->sectors_per_cluster > 8 ||
        bpb->num_fats == 0 || bpb->fat_size_32 == 0) {
        kprintf("FAT32: insane geometry (spc=%u fats=%u fatsz=%u)\r\n",
                (unsigned)bpb->sectors_per_cluster,
                (unsigned)bpb->num_fats, (unsigned)bpb->fat_size_32);
        return -1;
    }
    if (bpb->root_cluster < 2) {
        kprintf("FAT32: bad root cluster %u\r\n", (unsigned)bpb->root_cluster);
        return -1;
    }

    s_part_lba            = boot_lba;
    s_bytes_per_sector    = bpb->bytes_per_sector;
    s_sectors_per_cluster = bpb->sectors_per_cluster;
    s_reserved_sectors    = bpb->reserved_sectors;
    s_num_fats            = bpb->num_fats;
    s_fat_size            = bpb->fat_size_32;
    s_root_cluster        = bpb->root_cluster;
    s_total_sectors       = bpb->total_sectors_32 ?
                            bpb->total_sectors_32 : bpb->total_sectors_16;
    s_fat_start_lba       = s_reserved_sectors;
    s_data_start_lba      = s_reserved_sectors +
                            (uint32_t)s_num_fats * s_fat_size;

    kprintf("FAT32: BPB part_lba=%u spc=%u res=%u fats=%u fatsz=%u root=%u total=%u\r\n",
            (unsigned)s_part_lba, (unsigned)s_sectors_per_cluster,
            (unsigned)s_reserved_sectors, (unsigned)s_num_fats,
            (unsigned)s_fat_size, (unsigned)s_root_cluster,
            (unsigned)s_total_sectors);
    kprintf("FAT32: fat_lba=%u data_lba=%u\r\n",
            (unsigned)(s_part_lba + s_fat_start_lba),
            (unsigned)(s_part_lba + s_data_start_lba));
    g_fat32_ready = 1;
    return 0;
}

uint32_t fat32_get_next_cluster(uint32_t cluster)
{
    uint32_t fat_off;
    uint32_t fat_sec;
    uint32_t ent_off;
    uint32_t* tab;
    uint32_t  next;

    if (!g_fat32_ready || cluster < 2)
        return 0;
    fat_off = cluster * 4u;
    fat_sec = s_fat_start_lba + fat_off / FAT32_SECTOR_SIZE;
    ent_off = (fat_off % FAT32_SECTOR_SIZE) / 4u;
    if (fat32_rd(fat_sec, 1, s_scratch) != 0)
        return 0;
    tab  = (uint32_t*)s_scratch;
    next = tab[ent_off] & 0x0FFFFFFFu;
    return next;
}

int fat32_read_cluster(uint32_t cluster, uint8_t* buf)
{
    uint32_t lba;

    if (!g_fat32_ready || cluster < 2 || !buf)
        return -1;
    lba = s_data_start_lba + (cluster - 2u) * s_sectors_per_cluster;
    return fat32_rd(lba, s_sectors_per_cluster, buf);
}

int fat32_write_cluster(uint32_t cluster, const uint8_t* buf)
{
    uint32_t lba;

    if (!g_fat32_ready || cluster < 2 || !buf)
        return -1;
    lba = s_data_start_lba + (cluster - 2u) * s_sectors_per_cluster;
    return fat32_wr(lba, s_sectors_per_cluster, buf);
}

/* Number of usable data clusters on the volume. */
static uint32_t fat32_data_clusters(void)
{
    uint32_t data_sectors;

    if (s_total_sectors <= s_data_start_lba)
        return 0;
    data_sectors = s_total_sectors - s_data_start_lba;
    return data_sectors / s_sectors_per_cluster;
}

/* Raw FAT entry read (single FAT #0 copy). Returns 1 with *out set, 0 on
 * disk error. */
static int fat_get_raw(uint32_t cluster, uint32_t* out)
{
    uint32_t fat_off = cluster * 4u;
    uint32_t fat_sec = s_fat_start_lba + fat_off / FAT32_SECTOR_SIZE;
    uint32_t ent_off = (fat_off % FAT32_SECTOR_SIZE) / 4u;

    if (!g_fat32_ready || cluster < 2 || !out)
        return 0;
    if (fat32_rd(fat_sec, 1, s_scratch) != 0)
        return 0;
    *out = ((uint32_t*)s_scratch)[ent_off] & 0x0FFFFFFFu;
    return 1;
}

/* Raw FAT entry write, mirrored to every FAT copy (preserves the upper
 * nibble of each stored dword). Returns 0 on success, -1 on disk error. */
static int fat_set_raw(uint32_t cluster, uint32_t value)
{
    uint32_t fat_off = cluster * 4u;
    uint32_t rel_sec = fat_off / FAT32_SECTOR_SIZE;
    uint32_t ent_off = (fat_off % FAT32_SECTOR_SIZE) / 4u;
    uint8_t  f;

    if (!g_fat32_ready || cluster < 2)
        return -1;
    value &= 0x0FFFFFFFu;
    for (f = 0; f < s_num_fats; f++) {
        uint32_t sec = s_fat_start_lba + f * s_fat_size + rel_sec;
        uint32_t* tab;
        uint32_t  cur;

        if (fat32_rd(sec, 1, s_scratch) != 0)
            return -1;
        tab = (uint32_t*)s_scratch;
        cur = tab[ent_off] & 0xF0000000u;
        tab[ent_off] = cur | value;
        if (fat32_wr(sec, 1, s_scratch) != 0)
            return -1;
    }
    return 0;
}

/* Release a whole chain (every entry -> 0x00000000). Best-effort: stops on
 * the first disk error, still returning the walk so callers can proceed. */
static void fat_free_chain(uint32_t cluster)
{
    while (cluster >= 2 && cluster < FAT32_EOC_MIN) {
        uint32_t next = 0;

        fat_get_raw(cluster, &next);
        fat_set_raw(cluster, 0x00000000u);
        if (next < 2 || next >= FAT32_EOC_MIN)
            break;
        cluster = next;
    }
}

uint32_t fat32_alloc_cluster(void)
{
    uint32_t max_cl;
    uint32_t cluster;
    uint32_t cached_sec = 0xFFFFFFFFu;
    uint8_t  f;

    if (!g_fat32_ready)
        return 0;
    max_cl = fat32_data_clusters() + 2u;  /* clusters are 2-based */
    if (max_cl < 3)
        return 0;

    /* Linear scan of FAT #0; the owning sector is read once and re-scanned
     * from cache while consecutive clusters share it. */
    for (cluster = 2; cluster < max_cl; cluster++) {
        uint32_t fat_off = cluster * 4u;
        uint32_t rel_sec = fat_off / FAT32_SECTOR_SIZE;
        uint32_t ent_off = (fat_off % FAT32_SECTOR_SIZE) / 4u;
        uint32_t entry;

        if (rel_sec != cached_sec) {
            if (fat32_rd(s_fat_start_lba + rel_sec, 1, s_scratch) != 0)
                return 0;
            cached_sec = rel_sec;
        }
        entry = ((uint32_t*)s_scratch)[ent_off] & 0x0FFFFFFFu;
        if (entry != 0)
            continue;

        /* Claim it in every FAT copy (fresh read-modify-write per copy -
         * s_scratch is reused, so re-derive the pointer each time). */
        for (f = 0; f < s_num_fats; f++) {
            uint32_t sec = s_fat_start_lba + f * s_fat_size + rel_sec;
            uint32_t* tab;
            uint32_t  cur;

            if (fat32_rd(sec, 1, s_scratch) != 0)
                return 0;
            tab = (uint32_t*)s_scratch;
            cur = tab[ent_off] & 0xF0000000u;
            tab[ent_off] = cur | 0x0FFFFFFFu;
            if (fat32_wr(sec, 1, s_scratch) != 0)
                return 0;
        }

        /* Zero the data cluster so no stale payload is ever readable. */
        {
            uint32_t clbytes =
                (uint32_t)s_sectors_per_cluster * FAT32_SECTOR_SIZE;
            uint8_t* zero = (uint8_t*)kmalloc(clbytes);
            int      rc;

            if (!zero)
                return 0;
            {
                uint32_t k;
                for (k = 0; k < clbytes; k++)
                    zero[k] = 0;
            }
            rc = fat32_write_cluster(cluster, zero);
            kfree(zero);
            if (rc != 0) {
                fat_set_raw(cluster, 0x00000000u);  /* unwind the claim */
                return 0;
            }
        }
        return cluster;
    }
    return 0;                           /* volume full */
}

/* Compare one raw 32 B entry against an 11-char 8.3 image. */
static int fat_match(const fat32_dir_entry_t* e, const char want[11])
{
    unsigned i;
    for (i = 0; i < 11; i++)
        if ((char)e->name[i] != want[i])
            return 0;
    return 1;
}

int fat32_find_entry(uint32_t dir_cluster, const char* filename,
                     fat32_dir_entry_t* out_entry)
{
    char     want[11];
    uint32_t cluster;
    uint32_t clbytes;
    uint8_t* clbuf;
    int      rc = -1;

    if (!g_fat32_ready || !filename || !out_entry || dir_cluster < 2)
        return -1;
    fat83(filename, want);
    clbytes = (uint32_t)s_sectors_per_cluster * FAT32_SECTOR_SIZE;
    clbuf   = (uint8_t*)kmalloc(clbytes);
    if (!clbuf)
        return -1;

    for (cluster = dir_cluster; cluster >= 2 && cluster < FAT32_EOC_MIN;) {
        unsigned i, nent;

        if (fat32_read_cluster(cluster, clbuf) != 0)
            break;
        nent = clbytes / 32u;
        for (i = 0; i < nent; i++) {
            const fat32_dir_entry_t* e =
                (const fat32_dir_entry_t*)(clbuf + i * 32u);
            if (e->name[0] == 0x00u) {   /* end of directory */
                cluster = FAT32_EOC_MIN; /* stop outer walk   */
                break;
            }
            if (e->name[0] == 0xE5u)     /* deleted slot      */
                continue;
            if (e->attr == FAT32_ATTR_LFN)
                continue;                /* long-name part    */
            if (fat_match(e, want)) {
                *out_entry = *e;
                rc = 0;
                cluster = FAT32_EOC_MIN;
                break;
            }
        }
        if (rc == 0 || cluster >= FAT32_EOC_MIN)
            break;
        cluster = fat32_get_next_cluster(cluster);
        if (cluster == 0)
            break;                       /* disk error        */
    }

    kfree(clbuf);
    return rc;
}

int fat32_read_file(const char* filename, uint8_t* buf, uint32_t max_size)
{
    fat32_dir_entry_t e;
    uint32_t          cluster;
    uint32_t          size;
    uint32_t          copied = 0;
    uint32_t          clbytes;
    uint8_t*          clbuf;
    int              rc = -1;

    if (!g_fat32_ready || !filename || !buf)
        return -1;
    if (fat32_find_entry(s_root_cluster, filename, &e) != 0)
        return -1;
    if (e.attr & FAT32_ATTR_DIR)
        return -1;
    size    = e.file_size;
    cluster = ((uint32_t)e.cluster_hi << 16) | e.cluster_lo;
    if (size == 0)
        return 0;                        /* empty file: nothing to copy */
    if (cluster < 2)
        return -1;
    if (size > max_size)
        return -1;                       /* never silently truncate */
    clbytes = (uint32_t)s_sectors_per_cluster * FAT32_SECTOR_SIZE;
    clbuf   = (uint8_t*)kmalloc(clbytes);
    if (!clbuf)
        return -1;

    while (copied < size && cluster >= 2 && cluster < FAT32_EOC_MIN) {
        uint32_t take = size - copied;
        unsigned k;

        if (fat32_read_cluster(cluster, clbuf) != 0)
            break;
        if (take > clbytes)
            take = clbytes;
        for (k = 0; k < take; k++)
            buf[copied + k] = clbuf[k];
        copied += take;
        if (copied >= size) {
            rc = (int)copied;
            break;
        }
        cluster = fat32_get_next_cluster(cluster);
        if (cluster == 0)
            break;                       /* disk error */
    }

    kfree(clbuf);
    return rc;
}

/* Locate `filename` in dir_cluster's chain: when present, *found = 1 with
 * the entry's (dir_cl, index); otherwise *found = 0 with the first free
 * (0x00/0xE5) slot's (dir_cl, index), extending the directory by one fresh
 * cluster when no slot exists. Returns 0 on success, -1 on disk error. */
static int fat32_locate(uint32_t dir_cluster, const char want[11],
                        uint32_t* out_cl, unsigned* out_idx, int* found)
{
    uint32_t clbytes = (uint32_t)s_sectors_per_cluster * FAT32_SECTOR_SIZE;
    uint8_t* clbuf   = (uint8_t*)kmalloc(clbytes);
    uint32_t cluster;
    int      have_free = 0;
    uint32_t free_cl   = 0;
    unsigned free_idx  = 0;

    if (!clbuf)
        return -1;
    *found = 0;

    for (cluster = dir_cluster; cluster >= 2 && cluster < FAT32_EOC_MIN;) {
        unsigned i, nent;

        if (fat32_read_cluster(cluster, clbuf) != 0) {
            kfree(clbuf);
            return -1;
        }
        nent = clbytes / 32u;
        for (i = 0; i < nent; i++) {
            const fat32_dir_entry_t* e =
                (const fat32_dir_entry_t*)(clbuf + i * 32u);
            unsigned k;
            int      match;

            if (e->name[0] == 0x00u) {   /* terminator: free + end */
                if (!have_free) {
                    have_free = 1;
                    free_cl   = cluster;
                    free_idx  = i;
                }
                goto done_scan;
            }
            if (e->name[0] == 0xE5u) {   /* deleted slot: reusable */
                if (!have_free) {
                    have_free = 1;
                    free_cl   = cluster;
                    free_idx  = i;
                }
                continue;
            }
            if (e->attr == FAT32_ATTR_LFN)
                continue;                /* long-name part */
            match = 1;
            for (k = 0; k < 11; k++)
                if ((char)e->name[k] != want[k]) {
                    match = 0;
                    break;
                }
            if (match) {
                *out_cl  = cluster;
                *out_idx = i;
                *found   = 1;
                kfree(clbuf);
                return 0;
            }
        }
        cluster = fat32_get_next_cluster(cluster);
        if (cluster == 0) {
            kfree(clbuf);
            return -1;                   /* disk error */
        }
    }

done_scan:
    if (have_free) {
        *out_cl  = free_cl;
        *out_idx = free_idx;
        kfree(clbuf);
        return 0;
    }

    /* Directory full: append one zeroed cluster (alloc zeroes it) and take
     * its slot 0. The EOC mark from alloc already terminates the chain. */
    {
        uint32_t tail = dir_cluster;
        uint32_t next;
        uint32_t fresh;

        while ((next = fat32_get_next_cluster(tail)) >= 2 &&
               next < FAT32_EOC_MIN)
            tail = next;
        if (next == 0) {
            kfree(clbuf);
            return -1;
        }
        fresh = fat32_alloc_cluster();
        if (fresh == 0) {
            kfree(clbuf);
            return -1;
        }
        if (fat_set_raw(tail, fresh) != 0) {
            fat_set_raw(fresh, 0x00000000u);
            kfree(clbuf);
            return -1;
        }
        *out_cl  = fresh;
        *out_idx = 0;
        kfree(clbuf);
        return 0;
    }
}

int fat32_create_entry(uint32_t dir_cluster, const char* filename,
                       uint32_t start_cluster, uint32_t size)
{
    char      want[11];
    uint32_t  slot_cl;
    unsigned  slot_idx;
    int       found;
    uint32_t  clbytes;
    uint8_t*  clbuf;
    fat32_dir_entry_t* e;

    if (!g_fat32_ready || !filename || dir_cluster < 2)
        return -1;
    if (start_cluster != 0 && start_cluster < 2)
        return -1;
    fat83(filename, want);
    if (fat32_locate(dir_cluster, want, &slot_cl, &slot_idx, &found) != 0)
        return -1;
    if (found)
        return -1;                       /* must not shadow an entry */

    clbytes = (uint32_t)s_sectors_per_cluster * FAT32_SECTOR_SIZE;
    clbuf   = (uint8_t*)kmalloc(clbytes);
    if (!clbuf)
        return -1;
    if (fat32_read_cluster(slot_cl, clbuf) != 0) {
        kfree(clbuf);
        return -1;
    }
    e = (fat32_dir_entry_t*)(clbuf + slot_idx * 32u);
    {
        unsigned k;
        for (k = 0; k < 11; k++)
            e->name[k] = (uint8_t)want[k];
        e->attr           = FAT32_ATTR_ARCHIVE;
        e->nt_res         = 0;
        e->crt_time_tenth = 0;
        e->crt_time = e->crt_date = e->last_access = 0;
        e->cluster_hi     = (uint16_t)((start_cluster >> 16) & 0xFFFFu);
        e->write_time = e->write_date = 0;
        e->cluster_lo     = (uint16_t)(start_cluster & 0xFFFFu);
        e->file_size      = size;
    }
    if (fat32_write_cluster(slot_cl, clbuf) != 0) {
        kfree(clbuf);
        return -1;
    }
    kfree(clbuf);
    return 0;
}

int fat32_write_file(const char* filename, const uint8_t* buf, uint32_t size)
{
    char      want[11];
    uint32_t  slot_cl = 0, start = 0;
    unsigned  slot_idx = 0;
    int       found = 0;
    uint32_t  clbytes;
    uint32_t  need, have = 0;
    uint32_t  chain[256];               /* cluster work list (128 KiB max) */
    uint32_t  cluster;
    uint32_t  i;
    uint8_t*  clbuf;

    if (!g_fat32_ready || !filename)
        return -1;
    if (size > 0 && !buf)
        return -1;
    fat83(filename, want);
    clbytes = (uint32_t)s_sectors_per_cluster * FAT32_SECTOR_SIZE;
    if (clbytes > 4096u)
        return -1;                       /* spc bound (init caps at 8) */
    need = (size + clbytes - 1u) / clbytes;
    if (need > 256)
        return -1;                       /* over the work-list cap */

    if (fat32_locate(s_root_cluster, want, &slot_cl, &slot_idx,
                     &found) != 0)
        return -1;

    if (found) {
        /* Harvest the committed chain (cap 256). */
        uint8_t* dirbuf = (uint8_t*)kmalloc(clbytes);
        const fat32_dir_entry_t* e;

        if (!dirbuf)
            return -1;
        if (fat32_read_cluster(slot_cl, dirbuf) != 0) {
            kfree(dirbuf);
            return -1;
        }
        e = (const fat32_dir_entry_t*)(dirbuf + slot_idx * 32u);
        if (e->attr & FAT32_ATTR_DIR) {
            kfree(dirbuf);
            return -1;
        }
        start = ((uint32_t)e->cluster_hi << 16) | e->cluster_lo;
        if (start != 0 && start < 2) {
            kfree(dirbuf);
            return -1;                   /* corrupt entry */
        }
        kfree(dirbuf);

        for (cluster = start;
             cluster >= 2 && cluster < FAT32_EOC_MIN && have < 256;) {
            uint32_t next = 0;

            chain[have++] = cluster;
            if (!fat_get_raw(cluster, &next))
                return -1;               /* disk error */
            if (next == 0)
                return -1;
            cluster = next;
        }
    }

    /* Reshape the chain to exactly `need` clusters (data-first: the
     * directory entry still points at the old chain until commit). */
    if (need == 0) {
        if (found && start >= 2)
            fat_free_chain(start);
        start = 0;
        have  = 0;
    } else if (have >= need) {
        for (i = need; i < have; i++)    /* free the surplus tail */
            fat_set_raw(chain[i], 0x00000000u);
        have = need;
        fat_set_raw(chain[need - 1], 0x0FFFFFFFu);
        start = chain[0];
    } else {
        for (i = have; i < need; i++) {  /* allocate the shortfall */
            uint32_t fresh = fat32_alloc_cluster();

            if (fresh == 0) {            /* unwind only what WE added */
                unsigned k;
                for (k = have; k < i; k++)
                    fat_set_raw(chain[k], 0x00000000u);
                if (have > 0)            /* restore the old tail's EOC:
                                          * it was relinked above */
                    fat_set_raw(chain[have - 1], 0x0FFFFFFFu);
                return -1;
            }
            if (i > 0)
                fat_set_raw(chain[i - 1], fresh);
            chain[i] = fresh;
        }
        have  = need;
        start = chain[0];
    }

    /* Stream the payload, zero-padding the tail cluster. */
    clbuf = (uint8_t*)kmalloc(clbytes);
    if (!clbuf)
        return -1;
    for (i = 0; i < need; i++) {
        uint32_t off  = i * clbytes;
        uint32_t take = size - off;
        uint32_t k;

        if (take > clbytes)
            take = clbytes;
        for (k = 0; k < take; k++)
            clbuf[k] = buf[off + k];
        for (; k < clbytes; k++)
            clbuf[k] = 0;
        if (fat32_write_cluster(chain[i], clbuf) != 0) {
            kfree(clbuf);
            return -1;
        }
    }
    kfree(clbuf);

    /* Commit the directory entry (create or in-place update). */
    if (!found) {
        return fat32_create_entry(s_root_cluster, filename, start, size) == 0
               ? (int)size : -1;
    }
    {
        uint8_t* dirbuf = (uint8_t*)kmalloc(clbytes);
        fat32_dir_entry_t* e;

        if (!dirbuf)
            return -1;
        if (fat32_read_cluster(slot_cl, dirbuf) != 0) {
            kfree(dirbuf);
            return -1;
        }
        e = (fat32_dir_entry_t*)(dirbuf + slot_idx * 32u);
        e->cluster_hi = (uint16_t)((start >> 16) & 0xFFFFu);
        e->cluster_lo = (uint16_t)(start & 0xFFFFu);
        e->file_size  = size;
        if (fat32_write_cluster(slot_cl, dirbuf) != 0) {
            kfree(dirbuf);
            return -1;
        }
        kfree(dirbuf);
        return (int)size;
    }
}
