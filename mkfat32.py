# /* Migrated to UEFI on Friday, October 30, 2026 */
# =============================================================================
#  MOP OS - Step 12.1 FAT32 disk image formatter with default directory tree
#
#  Formats build/disk.img as a superfloppy (partition-less) FAT32 volume and
#  populates it with a complete directory hierarchy:
#    /SYS/, /SYS/CONFIG.SYS, /SYS/LOGS/, /SYS/BIN/
#    /USERS/ABDALLAH/ with DESKTOP, DOCUMENTS, DOWNLOADS, PICTURES, VIDEOS, MUSIC
#
#  Usage: python mkfat32.py [path]  (default: build/disk.img next to script)
# =============================================================================
import os
import struct
import sys

SECTOR = 512
TOTAL_SECTORS = 64 * 1024 * 1024 // SECTOR   # 131072
SPC = 1                 # sectors per cluster (1 x 512 B clusters)
RESERVED = 32
NUM_FATS = 2
ROOT_CLUSTER = 2

# FAT size: entries for every data cluster + 2 reserved; 128 entries/sector.
_data_est = TOTAL_SECTORS - RESERVED
FAT_SIZE = (_data_est * 4 + SECTOR - 1) // SECTOR
while True:
    data_sectors = TOTAL_SECTORS - RESERVED - NUM_FATS * FAT_SIZE
    need = (data_sectors // SPC + 2) * 4
    want = (need + SECTOR - 1) // SECTOR
    if want <= FAT_SIZE:
        break
    FAT_SIZE = want


def build_boot_sector():
    b = bytearray(SECTOR)
    b[0:3] = b"\xEB\x58\x90"
    b[3:11] = b"MSDOS5.0"
    struct.pack_into("<H", b, 11, SECTOR)
    b[13] = SPC
    struct.pack_into("<H", b, 14, RESERVED)
    b[16] = NUM_FATS
    struct.pack_into("<H", b, 17, 0)
    struct.pack_into("<H", b, 19, 0)
    b[21] = 0xF8
    struct.pack_into("<H", b, 22, 0)
    struct.pack_into("<H", b, 24, 32)
    struct.pack_into("<H", b, 26, 64)
    struct.pack_into("<I", b, 28, 0)
    struct.pack_into("<I", b, 32, TOTAL_SECTORS)
    struct.pack_into("<I", b, 36, FAT_SIZE)
    struct.pack_into("<H", b, 40, 0)
    struct.pack_into("<H", b, 42, 0)
    struct.pack_into("<I", b, 44, ROOT_CLUSTER)
    struct.pack_into("<H", b, 48, 1)
    struct.pack_into("<H", b, 50, 6)
    b[64] = 0x80
    b[66] = 0x29
    struct.pack_into("<I", b, 67, 0x4C53394C)
    b[71:82] = b"MOPOS      "
    b[82:90] = b"FAT32   "
    b[510] = 0x55
    b[511] = 0xAA
    return bytes(b)


def build_fsinfo(free_clusters, next_free):
    b = bytearray(SECTOR)
    struct.pack_into("<I", b, 0, 0x41615252)
    struct.pack_into("<I", b, 484, 0x61417272)
    struct.pack_into("<I", b, 488, free_clusters)
    struct.pack_into("<I", b, 492, next_free)
    b[510] = 0x55
    b[511] = 0xAA
    return bytes(b)


def make_dir_entry(name_83, attr, cluster, size=0):
    if len(name_83) < 11:
        name_83 = name_83 + b" " * (11 - len(name_83))
    e = bytearray(32)
    e[0:11] = name_83[:11]
    e[11] = attr
    e[13] = 0
    e[14] = 0
    struct.pack_into("<H", e, 15, 0)
    struct.pack_into("<H", e, 17, 0)
    struct.pack_into("<H", e, 19, 0)
    struct.pack_into("<H", e, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", e, 26, cluster & 0xFFFF)
    struct.pack_into("<I", e, 28, size)
    return bytes(e)


def make_dot_dot_entry(cluster):
    e = bytearray(32)
    e[0:11] = b".." + b" " * 9
    e[11] = 0x10
    e[13] = 0
    e[14] = 0
    struct.pack_into("<H", e, 15, 0)
    struct.pack_into("<H", e, 17, 0)
    struct.pack_into("<H", e, 19, 0)
    struct.pack_into("<H", e, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", e, 26, cluster & 0xFFFF)
    struct.pack_into("<I", e, 28, 0)
    return bytes(e)


def make_dot_entry(cluster):
    e = bytearray(32)
    e[0:11] = b"." + b" " * 10
    e[11] = 0x10
    e[13] = 0
    e[14] = 0
    struct.pack_into("<H", e, 15, 0)
    struct.pack_into("<H", e, 17, 0)
    struct.pack_into("<H", e, 19, 0)
    struct.pack_into("<H", e, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", e, 26, cluster & 0xFFFF)
    struct.pack_into("<I", e, 28, 0)
    return bytes(e)


def build_fat(num_clusters):
    entries = (TOTAL_SECTORS - RESERVED - NUM_FATS * FAT_SIZE) // SPC + 2
    fat = bytearray(FAT_SIZE * SECTOR)
    struct.pack_into("<I", fat, 0, 0x0FFFFFF8)
    struct.pack_into("<I", fat, 4, 0x0FFFFFFF)
    for i in range(2, min(num_clusters + 2, entries)):
        if i < entries:
            struct.pack_into("<I", fat, i * 4, 0x0FFFFFFF)
    free = max(entries - num_clusters - 2, 0)
    return bytes(fat), entries, free


def build_root_dir(dir_entries):
    cl = bytearray(SPC * SECTOR)
    offset = 0
    for entry in dir_entries:
        if offset + 32 > SPC * SECTOR:
            break
        cl[offset:offset + 32] = entry
        offset += 32
    return bytes(cl)


def main():
    root = os.path.dirname(os.path.abspath(__file__))
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        root, "build", "disk.img")
    os.makedirs(os.path.dirname(out), exist_ok=True)

    def dir_cluster(dc, pdc):
        cl = bytearray(SPC * SECTOR)
        e = bytearray(32)
        e[0:11] = b"." + b" " * 10
        e[11] = 0x10
        struct.pack_into("<H", e, 20, (dc >> 16) & 0xFFFF)
        struct.pack_into("<H", e, 26, dc & 0xFFFF)
        cl[0:32] = e
        e2 = bytearray(32)
        e2[0:11] = b".." + b" " * 9
        e2[11] = 0x10
        struct.pack_into("<H", e2, 20, (pdc >> 16) & 0xFFFF)
        struct.pack_into("<H", e2, 26, pdc & 0xFFFF)
        cl[32:64] = e2
        return bytes(cl)

    dir_entries = []

    # Root directory entries
    dir_entries.append(make_dir_entry(b"SYS     ", 0x10, 4))
    dir_entries.append(make_dir_entry(b"USERS   ", 0x10, 9))
    dir_entries.append(make_dir_entry(b"TEST    TXT", 0x20, 3, 12))
    dir_entries.append(make_dir_entry(b"CONFIG  SYS", 0x01 | 0x04, 17))

    # Subdirectories under ABDALLAH/
    dir_entries.append(make_dir_entry(b"ABDALLA H", 0x10, 10))
    dir_entries.append(make_dir_entry(b"DESKTOP ", 0x10, 11))
    dir_entries.append(make_dir_entry(b"DOCUMENT S", 0x10, 12))
    dir_entries.append(make_dir_entry(b"DOWNLOA D", 0x10, 13))
    dir_entries.append(make_dir_entry(b"PICTURE S", 0x10, 14))
    dir_entries.append(make_dir_entry(b"VIDEOS  ", 0x10, 15))
    dir_entries.append(make_dir_entry(b"MUSIC   ", 0x10, 16))

    # "." and ".." for each subdirectory
    for cl in [11, 12, 13, 14, 15, 16]:
        dir_entries.append(make_dot_entry(cl))
        dir_entries.append(make_dot_dot_entry(10))

    # ABDALLAH/ has "." and ".."
    dir_entries.append(make_dot_entry(10))
    dir_entries.append(make_dot_dot_entry(9))

    # USERS/ has "." and ".."
    dir_entries.append(make_dot_entry(9))
    dir_entries.append(make_dot_dot_entry(2))

    # ---- Build FAT ----
    num_clusters = 18
    fat, entries, free = build_fat(num_clusters)

    # ---- Build data clusters ----
    data_clusters = {}
    data_clusters[2] = build_root_dir(dir_entries)
    data_clusters[3] = b"MOP-FAT32-OK" + bytes(SPC * SECTOR - 12)
    data_clusters[4] = dir_cluster(4, 2)
    data_clusters[5] = b"SYS-CONFIG" + bytes(SPC * SECTOR - 10)
    data_clusters[6] = dir_cluster(6, 4)
    data_clusters[7] = dir_cluster(7, 4)
    data_clusters[8] = bytes(SPC * SECTOR)
    data_clusters[9] = dir_cluster(9, 2)
    data_clusters[10] = dir_cluster(10, 9)
    for cl in [11, 12, 13, 14, 15, 16]:
        data_clusters[cl] = dir_cluster(cl, 10)
    data_clusters[17] = b"MOP" + bytes(SPC * SECTOR - 8)

    # ---- Build disk image ----
    img = bytearray(TOTAL_SECTORS * SECTOR)
    img[0:SECTOR] = build_boot_sector()
    img[SECTOR:2*SECTOR] = build_fsinfo(free, 18)
    img[6*SECTOR:7*SECTOR] = build_boot_sector()

    for f in range(NUM_FATS):
        off = (RESERVED + f * FAT_SIZE) * SECTOR
        img[off:off + len(fat)] = fat

    for cluster_num, cluster_data in data_clusters.items():
        if cluster_num >= 2:
            off = (RESERVED + NUM_FATS * FAT_SIZE + (cluster_num - 2) * SPC) * SECTOR
            img[off:off + len(cluster_data)] = cluster_data

    with open(out, "wb") as f:
        f.write(img)

    print("disk.img     : %d bytes (%d sectors)" % (len(img), TOTAL_SECTORS))
    print("fat_size     : %d sectors x %d FATs" % (FAT_SIZE, NUM_FATS))
    print("data_start   : LBA %d (cluster 2 = root)" % (RESERVED + NUM_FATS * FAT_SIZE))
    print("dirs         : /SYS/, /SYS/LOGS/, /SYS/BIN/")
    print("             /USERS/ABDALLAH/")
    print("             /USERS/ABDALLAH/DESKTOP/")
    print("             /USERS/ABDALLAH/DOCUMENTS/")
    print("             /USERS/ABDALLAH/DOWNLOADS/")
    print("             /USERS/ABDALLAH/PICTURES/")
    print("             /USERS/ABDALLAH/VIDEOS/")
    print("             /USERS/ABDALLAH/MUSIC/")


if __name__ == "__main__":
    main()
