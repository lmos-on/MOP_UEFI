import os
import struct
import pycdlib

ROOT = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(ROOT, "build")
GPT_IMAGE = os.path.join(BUILD, "mopos.img")
EFI_FILE = os.path.join(BUILD, "BOOTX64.EFI")
KERNEL_FILE = os.path.join(BUILD, "kernel.bin")
INITRD_FILE = os.path.join(BUILD, "initrd.img")
FAT_IMAGE = os.path.join(BUILD, "mopos-efi.img")
ISO_FILE = os.path.join(BUILD, "MOPOS.iso")

SECTOR = 512
ESP_START_LBA = 2048
ESP_SECTORS = 64 * 1024 * 1024 // SECTOR

for path in (GPT_IMAGE, EFI_FILE, KERNEL_FILE, INITRD_FILE):
    if not os.path.isfile(path) or os.path.getsize(path) == 0:
        raise SystemExit("Missing build output: " + path)

with open(GPT_IMAGE, "rb") as source:
    source.seek(ESP_START_LBA * SECTOR)
    esp = source.read(ESP_SECTORS * SECTOR)

if len(esp) != ESP_SECTORS * SECTOR:
    raise SystemExit("GPT image does not contain a complete 64 MiB ESP")

# The ESP was built as a GPT partition beginning at LBA 2048.  Make this
# standalone copy self-contained as a FAT32 image for El Torito EFI media.
boot = bytearray(esp[:SECTOR])
struct.pack_into("<I", boot, 28, 0)
esp = boot + esp[SECTOR:]

with open(FAT_IMAGE, "wb") as output:
    output.write(esp)

iso = pycdlib.PyCdlib()
iso.new(interchange_level=3, vol_ident="MOPOS", pub_ident_str="MOP OS", joliet=3, rock_ridge="1.09")
iso.add_directory("/EFI", rr_name="EFI", joliet_path="/EFI")
iso.add_directory("/EFI/BOOT", rr_name="BOOT", joliet_path="/EFI/BOOT")
iso.add_directory("/EFI/MOPOS", rr_name="MOPOS", joliet_path="/EFI/MOPOS")
iso.add_directory("/BOOT", rr_name="BOOT", joliet_path="/BOOT")

iso.add_file(EFI_FILE, "/EFI/BOOT/BOOTX64.EFI", rr_name="BOOTX64.EFI", joliet_path="/EFI/BOOT/BOOTX64.EFI")
iso.add_file(KERNEL_FILE, "/EFI/MOPOS/KERNEL.BIN", rr_name="KERNEL.BIN", joliet_path="/EFI/MOPOS/KERNEL.BIN")
iso.add_file(INITRD_FILE, "/EFI/MOPOS/INITRD.IMG", rr_name="INITRD.IMG", joliet_path="/EFI/MOPOS/INITRD.IMG")
iso.add_file(FAT_IMAGE, "/BOOT/EFI.IMG", rr_name="EFI.IMG", joliet_path="/BOOT/EFI.IMG")

iso.add_eltorito("/BOOT/EFI.IMG", bootcatfile="/BOOT.CAT", platform_id=0xef,
                 boot_load_size=32768, media_name="noemul", bootable=True)
iso.write(ISO_FILE)
iso.close()

print("Created " + ISO_FILE)
print("ISO size: " + str(os.path.getsize(ISO_FILE)) + " bytes")
print("EFI image: " + FAT_IMAGE)
