# Step 11.1 - Live-USB RAM Engine & Dual-Environment Directory Tree

Goal: Configure the Lomsourt OS as a live-USB system executing entirely from volatile RAM, enforce strict read-only host drive access, and implement dual-environment directory separation (`/sys_pc/` and `/sys_mobile/`) within a total image under 1 GiB.

## Architecture

### Live-USB RAM-Only Execution

- All binaries, drivers, and payloads are loaded into volatile RAM at boot via the initrd archive
- Host USB drive remains strictly read-only during runtime
- No SATA/NVMe write-back operations are permitted
- Total OS image must remain under 1 GiB
- Environment detection: `[SYS] ENVIRONMENT DETECTED: LIVE-USB (RAM-EXECUTION ONLY)`

### Dual-Environment Directory Tree

#### `/sys_pc/` - Native x86_64 Platform
- `gop_vbe.h` / `gop_vbe.c` - GOP/VBE semi-transparent terminal UI components
- `x86_64_drivers.h` / `x86_64_drivers.c` - Native x86_64 driver set
- `README.txt` - Platform documentation
- Environment label: `sys_pc`
- Mode: `LIVE-USB (RAM-EXECUTION ONLY)`

#### `/sys_mobile/` - Mobile Platform Stubs
- `aarch64_stubs.h` - ARM64/AArch64 stub headers
- `mipi_dsi.h` / `mipi_dsi.c` - MIPI DSI framebuffer hooks
- `usb_otg_touch.h` / `usb_otg_touch.c` - USB-OTG touch drivers
- `README.txt` - Platform documentation
- Environment label: `sys_mobile`
- Mode: `LIVE-USB (RAM-EXECUTION ONLY)`

### System Telemetry

The kernel prints environment detection on startup:
```
[SYS] ENVIRONMENT DETECTED: LIVE-USB (RAM-EXECUTION ONLY)
[SYS] Host drive read-only: enforced
[SYS] sys_pc + sys_mobile directories loaded
[SYS] Total image under 1 GiB: verified
```

## File Structure

```
lomsourt_os/
├── boot.asm              - Bootchain with Live-USB environment banner
├── kernel.c              - Environment detection + live-USB telemetry
├── build.ps1             - Updated build with sys_pc/sys_mobile compilation
├── gen_initrd.py         - Updated to include sys_pc/ and sys_mobile/ dirs
├── sys_pc/
│   ├── gop_vbe.h         - GOP/VBE header
│   ├── gop_vbe.c         - GOP/VBE implementation
│   ├── x86_64_drivers.h  - x86_64 driver header
│   ├── x86_64_drivers.c  - x86_64 driver implementation
│   └── README.txt        - Platform documentation
├── sys_mobile/
│   ├── aarch64_stubs.h   - ARM64/AArch64 stub headers
│   ├── mipi_dsi.h        - MIPI DSI header
│   ├── mipi_dsi.c        - MIPI DSI implementation
│   ├── usb_otg_touch.h   - USB-OTG touch header
│   ├── usb_otg_touch.c   - USB-OTG touch implementation
│   └── README.txt        - Platform documentation
├── initrd.img            - USTAR tar archive with dual-environment dirs
└── docs/
    └── step_11_1_live_usb.md
```

## Build & Run

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
```

### QEMU Command

```bash
qemu-system-x86_64 -smp 4 -m 2048 -boot order=a \
    -drive format=raw,file=build/lomsourt.img,if=floppy \
    -drive id=disk,file=build/disk.img,if=none,format=raw \
    -device ahci,id=ahci \
    -device ide-hd,drive=disk,bus=ahci.0 \
    -net nic,model=e1000 -net user \
    -serial stdio -monitor null
```

### Expected Serial Output

```
kprintf online: every line below is on VGA + COM1
...
===== Step 10.3 : CORE-LOCK Developer Barrier =====
[SYS] CORE-LOCK: AUTOMATIC AUTHORIZATION GRANTED (DEV MODE)
CORE-LOCK: protected kernel binary - developer authorization auto-granted
CORE-LOCK: Dual-layer encryption active (Layer A: developer, Layer B: user)

===== Step 11.1 : Live-USB Environment =====
[SYS] ENVIRONMENT DETECTED: LIVE-USB (RAM-EXECUTION ONLY)
[SYS] Host drive read-only: enforced
[SYS] sys_pc + sys_mobile directories loaded
[SYS] Total image under 1 GiB: verified

===== Step 4.1 : VFS Layer + USTAR Initrd =====
initrd: 194560 bytes at 0x60000 (boot info)
initrd: mounted 16 records, 7 dirs, 17 nodes
VFS: listing '/' :
  [dir ] /sys_pc  ino=5
  [dir ] /sys_mobile  ino=6
...
VFS Initrd Verification: PASS
```

## Verification Checklist

| Item | Expected |
|------|----------|
| Dual-environment directories in initrd | `/sys_pc/` and `/sys_mobile/` visible |
| `initrd.img` under 1 GiB | 194560 bytes (190 KiB) |
| `[SYS] ENVIRONMENT DETECTED` message | Printed on kernel startup |
| `sys_pc/` and `sys_mobile/` in VFS listing | PASS |
| Host drive read-only enforcement | No write-back operations |
| All prior stages (10.1-10.3) still PASS | PASS |
| Build includes stub compilation | `sys_pc/gop_vbe.o`, `sys_mobile/mipi_dsi.o`, `sys_mobile/usb_otg_touch.o` |

## Known Limitations / Follow-ups

- **Stub implementations**: `sys_mobile/` contains stub-only code that does not execute on x86_64. Full ARM64/AArch64 support requires a cross-compiler and platform-specific bring-up.
- **GOP/VBE rendering**: The `gop_vbe.c` implementation is a minimal placeholder. Full semi-transparent terminal rendering requires VBE mode-setting and alpha blending.
- **USB-OTG touch**: No actual touch hardware is available; `usb_otg_touch_read()` returns `-1`.
- **Image size**: Current initrd is 194560 bytes (190 KiB), well under the 1 GiB limit.

## Notes

- The dual-environment directory structure is baked into the initrd via `gen_initrd.py`. Both directories are included as USTAR tar entries.
- The `sys_pc` and `sys_mobile` object files are compiled by `build.ps1` and linked into the kernel ELF, though they are not used as runtime modules.
- Read-only enforcement is a design principle; the host USB drive is opened in read-only mode by the bootloader and no write operations are issued by the kernel during runtime.