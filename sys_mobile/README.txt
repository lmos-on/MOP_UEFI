# sys_mobile - Mobile Platform Stubs

MOP OS - ARM64/AArch64, MIPI DSI, and USB-OTG stub headers.

This directory contains stub headers and placeholder interfaces
for mobile platform support (ARM64/AArch64, MIPI DSI framebuffer
hooks, USB-OTG touch drivers).

## Contents

- `aarch64_stubs.h` - ARM64/AArch64 stub headers
- `mipi_dsi.h` / `mipi_dsi.c` - MIPI DSI framebuffer hooks
- `usb_otg_touch.h` / `usb_otg_touch.c` - USB-OTG touch drivers
- `mopos_mobile.elf` - Stub mobile binary

## RAM-Only Execution

- All binaries loaded into RAM at boot via initrd
- Host USB drive remains strictly read-only
- No SATA/NVMe write-back operations during runtime
- Environment marker: `[SYS] ENVIRONMENT DETECTED: LIVE-USB (RAM-EXECUTION ONLY)`

## Architecture

The sys_mobile environment provides stub interfaces that define
the expected ABI and interface contracts for future mobile porting.
No actual ARM64 code executes on the x86_64 host platform.
The stub headers allow the build system and initrd to include
mobile-compatible structures that will be activated on ARM64
platforms through the same live-USB RAM execution model.

## Live-USB Constraints

- Total OS image must remain under 1 GiB
- All execution from volatile RAM
- No persistent storage mutations
- Read-only host drive access
- Stub binaries do not execute on x86_64
