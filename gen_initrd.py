# /* Migrated to UEFI on Friday, October 30, 2026 */
# =============================================================================
#  MOP OS - Step 4.1 initrd generator
#
#  Builds a tiny USTAR tar archive (initrd.img) that build.ps1 appends to the
#  boot floppy right after the kernel blob.  The boot sector loads it into RAM
#  and start64 copies it to 0x60000, recording address+size in the boot-info
#  block (0x500) that the C kernel reads in kernel_main to mount it.  No disk
#  driver is involved: the archive rides the boot image itself, which is the
#  classic "initrd baked into the OS image" design.
#
#  Contents:
#      docs/             directory
#      docs/README.txt   nested file, proves path->dir->file traversal
#      docs/todo.txt     second nested file
#      cfg/system.conf   config text file
#      empty/            directory with NO children
#      hello.txt         the file the step's kernel test reads back
#      user_app.elf      external ELF64 userspace binary (Step 4.3); built by
#                        build.ps1 BEFORE this script runs
#      fork_test.elf     process-managed userspace binary (Step 5.2); the
#                        kernel spawns it as a real process (private PML4)
#      bin/              userspace home directory (Step 5.3)
#      bin/init.elf      /bin/init - PID 1, libc printf/malloc demo, forks a
#                        child, waits for its exec'd payload and exits 0
#      bin/payload.elf   the binary init's child execs into; libc demo, exits 42
#      bin/gui.elf       the standalone Ring-3 GUI (Step 13.1); the shell's
#                        `gui` command loads it and jumps to CPL 3
# =============================================================================
import io
import os
import tarfile

ROOT = os.path.dirname(os.path.abspath(__file__))

elf_path = os.path.join(ROOT, "user_app.elf")
with open(elf_path, "rb") as f:
    elf_data = f.read()

fork_path = os.path.join(ROOT, "fork_test.elf")
with open(fork_path, "rb") as f:
    fork_data = f.read()

init_path = os.path.join(ROOT, "init.elf")
with open(init_path, "rb") as f:
    init_data = f.read()

payload_path = os.path.join(ROOT, "payload.elf")
with open(payload_path, "rb") as f:
    payload_data = f.read()

scan_path = os.path.join(ROOT, "scan.elf")
with open(scan_path, "rb") as f:
    scan_data = f.read()

sniffer_path = os.path.join(ROOT, "sniffer.elf")
with open(sniffer_path, "rb") as f:
    sniffer_data = f.read()

gui_path = os.path.join(ROOT, "gui.elf")
with open(gui_path, "rb") as f:
    gui_data = f.read()

dm_path = os.path.join(ROOT, "dm.elf")
with open(dm_path, "rb") as f:
    dm_data = f.read()

hello_path = os.path.join(ROOT, "hello.ko.signed")
with open(hello_path, "rb") as f:
    hello_data = f.read()

kpi_test_path = os.path.join(ROOT, "linuxkpi_test.ko.signed")
with open(kpi_test_path, "rb") as f:
    kpi_test_data = f.read()

logo_path = os.path.join(ROOT, "logo.txt")
with open(logo_path, "rb") as f:
    logo_data = f.read()

FILES = {
    "hello.txt": (
        b"Hello from the MOP OS initrd!\r\n"
        b"VFS + USTAR tar reader online.\r\n"
        b"Path lookup and file read verified.\r\n"
    ),
    "docs/README.txt": (
        b"MOP OS - documentation placeholder.\r\n"
        b"Nested-directory lookup proof (docs -> README.txt).\r\n"
    ),
    "docs/todo.txt": (
        b"Step 4.1 VFS+initrd: done.\r\n"
        b"Next: user mode.\r\n"
    ),
    "cfg/system.conf": (
        b"timeout=10\r\n"
        b"default=mopos\r\n"
    ),
    "user_app.elf": elf_data,
    "fork_test.elf": fork_data,
    "bin/init.elf": init_data,
    "bin/payload.elf": payload_data,
    "bin/scan.elf": scan_data,
    "bin/sniffer.elf": sniffer_data,
    "bin/gui.elf": gui_data,
    "dm.elf": dm_data,
    "hello.ko.signed": hello_data,
    "linuxkpi_test.ko.signed": kpi_test_data,
    "logo.txt": logo_data,
    "sys_pc/README.txt": open(os.path.join(ROOT, "sys_pc/README.txt"), "rb").read(),
    "sys_mobile/README.txt": open(os.path.join(ROOT, "sys_mobile/README.txt"), "rb").read(),
}
DIRS = ["docs/", "cfg/", "empty/", "bin/", "sys_pc/", "sys_mobile/"]

buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as t:
    for d in DIRS:
        ti = tarfile.TarInfo(d)
        ti.type = tarfile.DIRTYPE
        ti.mode = 0o755
        t.addfile(ti)
    for name, data in FILES.items():
        ti = tarfile.TarInfo(name)
        ti.size = len(data)
        ti.mode = 0o644
        t.addfile(ti, io.BytesIO(data))
blob = buf.getvalue()

img_path = os.path.join(ROOT, "initrd.img")
with open(img_path, "wb") as f:
    f.write(blob)

print("initrd.img   : %d bytes (ustar tar)" % len(blob))
print("entries      : %s" % ", ".join(DIRS + list(FILES)))
print("tar type     : %s" % tarfile.USTAR_FORMAT)