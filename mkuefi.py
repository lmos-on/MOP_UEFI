#!/usr/bin/env python3
# /* Migrated to UEFI on Friday, October 30, 2026 */
# =============================================================================
#  MOP OS - UEFI GPT disk image builder
#
#  Produces build/mopos.img: a raw GPT disk with a single FAT32 EFI System
#  Partition (ESP) containing:
#
#      /EFI/BOOT/BOOTX64.EFI     - Zig UEFI loader (PE32+ EFI application)
#      /EFI/MOPOS/KERNEL.BIN     - flat C kernel blob (linked at 0x100000)
#      /EFI/MOPOS/INITRD.IMG     - USTAR initrd archive
#
#  The image is bootable by OVMF/EDK2 firmware.  No legacy MBR boot code,
#  no INT 13h, no BIOS El Torito emulation: the protective MBR only exists
#  because the GPT specification requires one.
#
#  Usage:
#      python mkuefi.py [output.img] [BOOTX64.EFI] [kernel.bin] [initrd.img]
#
#  Defaults resolve build/BOOTX64.EFI, then build/kernel.bin (or ./kernel.bin)
#  and build/initrd.img (or ./initrd.img), writing build/mopos.img.
# =============================================================================
import os
import struct
import sys
import zlib

SECTOR = 512

# ---- ESP geometry ----------------------------------------------------------
ESP_START_LBA = 2048                 # 1 MiB alignment (GPT convention)
ESP_SIZE_BYTES = 64 * 1024 * 1024    # 64 MiB EFI System Partition
ESP_SECTORS = ESP_SIZE_BYTES // SECTOR
ESP_END_LBA = ESP_START_LBA + ESP_SECTORS - 1

# ---- FAT32 geometry --------------------------------------------------------
SPC = 1                 # sectors per cluster (512 B clusters)
RESERVED = 32
NUM_FATS = 2
ROOT_CLUSTER = 2
VOLUME_LABEL = b"MOPOS-ESP  "   # exactly 11 bytes
VOLUME_ID = 0x4D4F5031          # 'MOP1'

# ---- GPT constants ---------------------------------------------------------
NUM_PART_ENTRIES = 128
PART_ENTRY_SIZE = 128
PRIMARY_ENTRIES_LBA = 2
FIRST_USABLE_LBA = 34


def align_up(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def efi_guid(text):
    """Pack a textual GUID into EFI mixed-endian on-disk form."""
    parts = text.split("-")
    if len(parts) != 5:
        raise ValueError("bad GUID: %s" % text)
    return (struct.pack("<IHH", int(parts[0], 16), int(parts[1], 16),
                        int(parts[2], 16)) +
            bytes.fromhex(parts[3]) + bytes.fromhex(parts[4]))


ESP_TYPE_GUID = efi_guid("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
DISK_GUID = efi_guid("4D4F5021-4F53-4D4F-5053-554649444953")
PART_GUID = efi_guid("4D4F5021-4553-5050-4152-544954494F4E")


# =============================================================================
#  FAT32 volume construction
# =============================================================================
def compute_fat_size(total_sectors):
    data_est = total_sectors - RESERVED
    fat_size = (data_est * 4 + SECTOR - 1) // SECTOR
    while True:
        data_sectors = total_sectors - RESERVED - NUM_FATS * fat_size
        need = (data_sectors // SPC + 2) * 4
        want = (need + SECTOR - 1) // SECTOR
        if want <= fat_size:
            return fat_size
        fat_size = want


FAT_SIZE = compute_fat_size(ESP_SECTORS)
DATA_START_LBA = RESERVED + NUM_FATS * FAT_SIZE
CLUSTER_SIZE = SPC * SECTOR
TOTAL_CLUSTERS = (ESP_SECTORS - DATA_START_LBA) // SPC


def name83(name, ext=""):
    """Build an 11-byte 8.3 directory name."""
    base = name.upper().encode("ascii").ljust(8, b" ")[:8]
    suffix = ext.upper().encode("ascii").ljust(3, b" ")[:3]
    return base + suffix


class Node:
    def __init__(self, name11, is_dir, data=b""):
        self.name11 = name11
        self.is_dir = is_dir
        self.data = data
        self.children = []
        self.parent = None
        self.cluster = 0
        self.clusters = []

    def add_dir(self, name11):
        node = Node(name11, True)
        node.parent = self
        self.children.append(node)
        return node

    def add_file(self, name11, data):
        node = Node(name11, False, data)
        node.parent = self
        self.children.append(node)
        return node


def dir_entry(name11, attr, cluster, size):
    e = bytearray(32)
    e[0:11] = name11[:11].ljust(11, b" ")
    e[11] = attr
    e[12] = 0
    struct.pack_into("<H", e, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", e, 26, cluster & 0xFFFF)
    struct.pack_into("<I", e, 28, size)
    return bytes(e)


def assign_clusters(node, counter):
    """Depth-first cluster assignment.  Returns the next free cluster."""
    if node.is_dir:
        entry_count = len(node.children) + (1 if node.parent is None else 2)
        nclusters = max(1, (entry_count * 32 + CLUSTER_SIZE - 1) // CLUSTER_SIZE)
        node.clusters = list(range(counter, counter + nclusters))
        node.cluster = node.clusters[0]
        counter += nclusters
        for child in node.children:
            counter = assign_clusters(child, counter)
    else:
        if node.data:
            nclusters = (len(node.data) + CLUSTER_SIZE - 1) // CLUSTER_SIZE
            node.clusters = list(range(counter, counter + nclusters))
            node.cluster = node.clusters[0]
            counter += nclusters
        else:
            node.cluster = 0
            node.clusters = []
    return counter


def serialize_dir(node):
    entries = []
    if node.parent is None:
        entries.append(dir_entry(VOLUME_LABEL, 0x08, 0, 0))
    else:
        entries.append(dir_entry(name83(".", ""), 0x10, node.cluster, 0))
        entries.append(dir_entry(name83("..", ""), 0x10,
                                 node.parent.cluster, 0))
    for child in node.children:
        if child.is_dir:
            entries.append(dir_entry(child.name11, 0x10, child.cluster, 0))
        else:
            entries.append(dir_entry(child.name11, 0x20, child.cluster,
                                     len(child.data)))
    raw = b"".join(entries)
    return raw.ljust(len(node.clusters) * CLUSTER_SIZE, b"\x00")


def build_boot_sector():
    b = bytearray(SECTOR)
    b[0:3] = b"\xEB\x58\x90"
    b[3:11] = b"MSWIN4.1"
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
    struct.pack_into("<I", b, 28, ESP_START_LBA)      # hidden sectors
    struct.pack_into("<I", b, 32, ESP_SECTORS)        # total sectors
    struct.pack_into("<I", b, 36, FAT_SIZE)
    struct.pack_into("<H", b, 40, 0)
    struct.pack_into("<H", b, 42, 0)
    struct.pack_into("<I", b, 44, ROOT_CLUSTER)
    struct.pack_into("<H", b, 48, 1)                  # FSInfo sector
    struct.pack_into("<H", b, 50, 6)                  # backup boot sector
    b[64] = 0x80
    b[66] = 0x29
    struct.pack_into("<I", b, 67, VOLUME_ID)
    b[71:82] = VOLUME_LABEL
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
    struct.pack_into("<I", b, 508, 0xAA550000)
    return bytes(b)


def build_fat(nodes):
    fat = bytearray(FAT_SIZE * SECTOR)
    struct.pack_into("<I", fat, 0, 0x0FFFFFF8)
    struct.pack_into("<I", fat, 4, 0x0FFFFFFF)
    for node in nodes:
        chain = node.clusters
        for i, cluster in enumerate(chain):
            nxt = chain[i + 1] if i + 1 < len(chain) else 0x0FFFFFFF
            struct.pack_into("<I", fat, cluster * 4, nxt)
    return bytes(fat)


def build_volume(bootx64, kernel, initrd, kernel_elf=None):
    root = Node(VOLUME_LABEL, True)

    efi = root.add_dir(name83("EFI"))
    boot = efi.add_dir(name83("BOOT"))
    mopos = efi.add_dir(name83("MOPOS"))
    boot.add_file(name83("BOOTX64", "EFI"), bootx64)
    mopos.add_file(name83("KERNEL", "BIN"), kernel)
    if kernel_elf is not None:
        mopos.add_file(name83("KERNEL", "ELF"), kernel_elf)
    mopos.add_file(name83("INITRD", "IMG"), initrd)

    nodes = []

    def collect(node):
        nodes.append(node)
        for child in node.children:
            collect(child)

    collect(root)
    next_free = assign_clusters(root, ROOT_CLUSTER)

    used = next_free - ROOT_CLUSTER
    free = max(TOTAL_CLUSTERS - used, 0)

    vol = bytearray(ESP_SECTORS * SECTOR)
    boot_sector = build_boot_sector()
    fsinfo = build_fsinfo(free, next_free)
    vol[0:SECTOR] = boot_sector
    vol[SECTOR:2 * SECTOR] = fsinfo
    vol[6 * SECTOR:7 * SECTOR] = boot_sector
    vol[7 * SECTOR:8 * SECTOR] = fsinfo

    fat = build_fat(nodes)
    for f in range(NUM_FATS):
        off = (RESERVED + f * FAT_SIZE) * SECTOR
        vol[off:off + len(fat)] = fat

    for node in nodes:
        if node.is_dir:
            raw = serialize_dir(node)
        else:
            raw = node.data
        for i, cluster in enumerate(node.clusters):
            off = (DATA_START_LBA + (cluster - ROOT_CLUSTER) * SPC) * SECTOR
            chunk = raw[i * CLUSTER_SIZE:(i + 1) * CLUSTER_SIZE]
            vol[off:off + len(chunk)] = chunk

    return bytes(vol), used, free


# =============================================================================
#  GPT assembly
# =============================================================================
def make_mbr(total_sectors):
    m = bytearray(SECTOR)
    p = 446
    m[p + 0] = 0x00
    m[p + 1] = 0x00
    m[p + 2] = 0x02
    m[p + 3] = 0x00
    m[p + 4] = 0xEE
    m[p + 5] = 0xFF
    m[p + 6] = 0xFF
    m[p + 7] = 0xFF
    struct.pack_into("<I", m, p + 8, 1)
    struct.pack_into("<I", m, p + 12, min(total_sectors - 1, 0xFFFFFFFF))
    m[510] = 0x55
    m[511] = 0xAA
    return bytes(m)


def make_partition_array():
    entries = bytearray(NUM_PART_ENTRIES * PART_ENTRY_SIZE)
    e = bytearray(PART_ENTRY_SIZE)
    e[0:16] = ESP_TYPE_GUID
    e[16:32] = PART_GUID
    struct.pack_into("<Q", e, 32, ESP_START_LBA)
    struct.pack_into("<Q", e, 40, ESP_END_LBA)
    struct.pack_into("<Q", e, 48, 0)
    label = "MOP OS ESP".encode("utf-16-le")[:72]
    e[56:56 + len(label)] = label
    entries[0:PART_ENTRY_SIZE] = e
    return bytes(entries)


def make_gpt_header(current_lba, backup_lba, entries_lba, entries_crc,
                    first_usable, last_usable):
    h = bytearray(SECTOR)
    h[0:8] = b"EFI PART"
    struct.pack_into("<I", h, 8, 0x00010000)
    struct.pack_into("<I", h, 12, 92)
    struct.pack_into("<I", h, 16, 0)          # CRC placeholder
    struct.pack_into("<I", h, 20, 0)
    struct.pack_into("<Q", h, 24, current_lba)
    struct.pack_into("<Q", h, 32, backup_lba)
    struct.pack_into("<Q", h, 40, first_usable)
    struct.pack_into("<Q", h, 48, last_usable)
    h[56:72] = DISK_GUID
    struct.pack_into("<Q", h, 72, entries_lba)
    struct.pack_into("<I", h, 80, NUM_PART_ENTRIES)
    struct.pack_into("<I", h, 84, PART_ENTRY_SIZE)
    struct.pack_into("<I", h, 88, entries_crc)
    struct.pack_into("<I", h, 16, zlib.crc32(bytes(h[0:92])) & 0xFFFFFFFF)
    return bytes(h)


def build_image(bootx64, kernel, initrd, kernel_elf=None):
    volume, used, free = build_volume(bootx64, kernel, initrd, kernel_elf)

    total_sectors = align_up(ESP_END_LBA + 34, 2048)
    backup_entries_lba = total_sectors - 33
    backup_header_lba = total_sectors - 1
    first_usable = FIRST_USABLE_LBA
    last_usable = total_sectors - 34

    entries = make_partition_array()
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    primary_header = make_gpt_header(
        1, backup_header_lba, PRIMARY_ENTRIES_LBA, entries_crc,
        first_usable, last_usable)
    backup_header = make_gpt_header(
        backup_header_lba, 1, backup_entries_lba, entries_crc,
        first_usable, last_usable)

    img = bytearray(total_sectors * SECTOR)
    img[0:SECTOR] = make_mbr(total_sectors)
    img[1 * SECTOR:2 * SECTOR] = primary_header
    img[PRIMARY_ENTRIES_LBA * SECTOR:
        (PRIMARY_ENTRIES_LBA + 32) * SECTOR] = entries
    img[ESP_START_LBA * SECTOR:
        (ESP_START_LBA + ESP_SECTORS) * SECTOR] = volume
    img[backup_entries_lba * SECTOR:
        (backup_entries_lba + 32) * SECTOR] = entries
    img[backup_header_lba * SECTOR:
        (backup_header_lba + 1) * SECTOR] = backup_header

    stats = {
        "total_sectors": total_sectors,
        "esp_start": ESP_START_LBA,
        "esp_sectors": ESP_SECTORS,
        "fat_size": FAT_SIZE,
        "data_start": DATA_START_LBA,
        "used_clusters": used,
        "free_clusters": free,
    }
    return bytes(img), stats


# =============================================================================
#  CLI
# =============================================================================
def resolve(root, build, name):
    candidate = os.path.join(build, name)
    if os.path.exists(candidate):
        return candidate
    candidate = os.path.join(root, name)
    if os.path.exists(candidate):
        return candidate
    return None


def main():
    root = os.path.dirname(os.path.abspath(__file__))
    build = os.path.join(root, "build")

    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(build, "mopos.img")
    bootx64_path = (sys.argv[2] if len(sys.argv) > 2 else
                    resolve(root, build, "BOOTX64.EFI"))
    kernel_path = (sys.argv[3] if len(sys.argv) > 3 else
                   resolve(root, build, "kernel.bin"))
    initrd_path = (sys.argv[4] if len(sys.argv) > 4 else
                   resolve(root, build, "initrd.img"))

    missing = []
    for label, path in (("BOOTX64.EFI", bootx64_path),
                        ("kernel.bin", kernel_path),
                        ("initrd.img", initrd_path)):
        if not path or not os.path.exists(path):
            missing.append(label)
    if missing:
        raise SystemExit("mkuefi.py: missing input(s): %s" % ", ".join(missing))

    with open(bootx64_path, "rb") as f:
        bootx64 = f.read()
    with open(kernel_path, "rb") as f:
        kernel = f.read()
    with open(initrd_path, "rb") as f:
        initrd = f.read()

    kernel_elf_path = resolve(root, build, "kernel.elf")
    kernel_elf = None
    if kernel_elf_path:
        with open(kernel_elf_path, "rb") as f:
            kernel_elf = f.read()

    if len(kernel) > 0x100000:
        raise SystemExit("mkuefi.py: kernel.bin exceeds the 1 MiB load window "
                         "at 0x100000 (%d bytes)" % len(kernel))
    if len(initrd) > 0x60000:
        raise SystemExit("mkuefi.py: initrd.img exceeds the 384 KiB load "
                         "window at 0x20000 (%d bytes)" % len(initrd))

    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    image, stats = build_image(bootx64, kernel, initrd, kernel_elf)
    with open(out, "wb") as f:
        f.write(image)

    print("mopos.img    : %d bytes (%d sectors)" % (len(image),
                                                    stats["total_sectors"]))
    print("ESP          : LBA %d..%d (%d MiB FAT32)"
          % (stats["esp_start"],
             stats["esp_start"] + stats["esp_sectors"] - 1,
             ESP_SIZE_BYTES // (1024 * 1024)))
    print("FAT          : %d sectors x %d, data starts at LBA %d"
          % (stats["fat_size"], NUM_FATS, stats["data_start"]))
    print("clusters     : %d used, %d free (of %d)"
          % (stats["used_clusters"], stats["free_clusters"], TOTAL_CLUSTERS))
    if kernel_elf is not None:
        print("payloads     : BOOTX64.EFI=%d B, KERNEL.BIN=%d B, KERNEL.ELF=%d B, INITRD.IMG=%d B"
              % (len(bootx64), len(kernel), len(kernel_elf), len(initrd)))
    else:
        print("payloads     : BOOTX64.EFI=%d B, KERNEL.BIN=%d B, INITRD.IMG=%d B"
              % (len(bootx64), len(kernel), len(initrd)))


if __name__ == "__main__":
    main()
