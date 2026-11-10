# sys_pc - Native x86_64 Environment

MOP OS - x86_64 native driver and UI component directory.

This directory contains all drivers and UI components for the
native x86_64 platform execution environment.

## Contents

- `gop_vbe.c` / `gop_vbe.h` - VESA linear-framebuffer mapping and pixel drawing
- `x86_64_drivers.c` / `x86_64_drivers.h` - Native x86_64 driver set
- `mopos_os.elf` - Primary x86_64 kernel binary (RAM-executed)
- `mopos_os_test.elf` - Test/verify binary (DEMO_FAULT)
- `bootloader.asm` - 64-bit bootchain (16->32->64 transition)

## RAM-Only Execution

- All binaries loaded into RAM at boot via initrd
- Host USB drive remains strictly read-only
- No SATA/NVMe write-back operations during runtime
- Environment marker: `[SYS] ENVIRONMENT DETECTED: LIVE-USB (RAM-EXECUTION ONLY)`

## Architecture

The sys_pc environment operates entirely from volatile RAM.
The host USB storage device is opened in read-only mode and
no write-back operations are permitted. All drivers, UI
components, and binary payloads are pre-loaded into RAM
during the boot sequence via the initrd archive.

The current boot image is legacy-BIOS bootable. Its real-mode stage requests
VBE mode 0x118 (1024x768 direct color with a linear framebuffer), validates
the mode information, and passes the physical base, pitch, dimensions, and
channel layout to the kernel. If the BIOS cannot provide that mode, the boot
continues in VGA text mode. The kernel maps the reported framebuffer after
initializing the VMM and then mirrors the existing text console using the
BIOS 8x16 font copied during boot. UEFI GOP is not used by this BIOS image;
supporting GOP requires a separate EFI application/loader entry point.

## Live-USB Constraints

- Total OS image must remain under 1 GiB
- All execution from volatile RAM
- No persistent storage mutations
- Read-only host drive access
- Automatic environment detection on boot
