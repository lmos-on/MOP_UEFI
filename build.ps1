# ============================================================================
# /* Migrated to UEFI on Friday, October 30, 2026 */
#  MOP OS - UEFI build script
#  Toolchain : Zig 0.17 (freestanding C kernel + x86_64-uefi loader) + NASM
#              for the 64-bit kernel entry/IRQ/syscall stubs.
#
#  Produces:
#    kernel.elf         - linked C kernel (linker.ld, base 0x100000)
#    kernel.bin         - flat kernel blob (flatbin.py)
#    initrd.img         - USTAR initrd (gen_initrd.py)
#    build/BOOTX64.EFI  - Zig UEFI loader (PE32+ EFI application)
#    build/mopos.img    - GPT disk with a FAT32 ESP containing
#                         EFI/BOOT/BOOTX64.EFI, EFI/MOPOS/KERNEL.BIN and
#                         EFI/MOPOS/INITRD.IMG
#
#  There is no 16-bit real-mode stage, no MBR boot code, no INT 13h and no
#  El Torito ISO: OVMF/EDK2 boots BOOTX64.EFI directly from the ESP.
#
#  Usage : powershell -ExecutionPolicy Bypass -File build.ps1
#
#  Run the production image (OVMF/q35):
#    powershell -ExecutionPolicy Bypass -File run.ps1
# ============================================================================
$ErrorActionPreference = "Stop"

$ZIG    = "C:\zig\zig\zig.exe"
$nasmCommand = Get-Command "nasm" -ErrorAction SilentlyContinue
if ($nasmCommand) {
    $NASM = $nasmCommand.Source
} elseif (Test-Path -LiteralPath "C:\Program Files\NASM\nasm.exe") {
    $NASM = "C:\Program Files\NASM\nasm.exe"
} else {
    throw "NASM not found. Install NASM or add it to PATH."
}
$PY     = "python"
$ROOT   = $PSScriptRoot

Set-Location -LiteralPath $ROOT

# Fresh private zig cache per build: the shared %LOCALAPPDATA%\zig cache
# accumulates stale tmp dirs across batch runs and eventually makes ld.lld
# miss its inputs ("cannot open ...o: No such file"). A disposable cache
# sidesteps the poisoned state entirely (each TU compiles once anyway).
$env:ZIG_GLOBAL_CACHE_DIR = Join-Path $ROOT ".zig-cache"
Remove-Item -Recurse -Force $env:ZIG_GLOBAL_CACHE_DIR -ErrorAction SilentlyContinue

# --- Freestanding rules: no libc, no red zone, no PIC, no GOT, no unwind ----
# Kernel discipline: NO FP/SSE unless we implement FPU context-switching. The
# bootstrap never enables OSFXSR/XMM (CR4 stays PAE-only), so any XMM opcode
# would trap #UD. Force scalar-only codegen (this is what Linux does).
# TOOLCHAIN NOTE (zig 0.17): dotted feature flags ("-mno-sse4.1"/"-mno-sse4.2")
# are rejected by zig's arg parser ("unrecognized file extension .1"), so the
# parent "-mno-sse4" (same coverage: SSE4 is not in the x86-64 baseline) is
# used instead; "-mno-mmx" is dropped because this zig miscompiles the
# baseline+-mno-mmx feature set (clang emits no object, ld.lld then fails).
# Residual MMX risk is nil: with SSE..AVX2+FMA all off, generic codegen has
# no vector ISA left to target (MMX needs explicit intrinsics).
$CFLAGS = @(
    "-target", "x86_64-freestanding",
    "-ffreestanding",
    "-mno-red-zone",
    "-m64",
    "-O2",
    "-fno-pic",
    "-fno-stack-protector",
    "-fno-asynchronous-unwind-tables",
    "-fno-builtin",
    "-mno-sse",
    "-mno-sse2",
    "-mno-sse3",
    "-mno-ssse3",
    "-mno-sse4",
    "-mno-avx",
    "-mno-avx2",
    "-mno-fma",
    "-mno-mmx",
    "-Wall",
    "-Wextra",
    "-I", ".",
    "-I", "sys_pc",
    "-I", "kernel/memory",
    "-I", "kernel/scheduling",
    "-I", "kernel/resource",
    "-I", "kernel/events"
)

# File-producing steps (zig cc is flaky in batch: its ld.lld cache write can
# lose a race and exit 1 without emitting the object). Success = the expected
# output exists and is non-empty; up to 4 attempts, then a LOUD failure (never
# a stale-image boot like the old "any *.o exists" heuristic allowed).
function Invoke-File([string]$label, [string]$expect, [scriptblock]$body) {
    if ([string]::IsNullOrWhiteSpace($expect)) {
        throw "Invoke-File called with null/empty expect path for label: $label"
    }
    $attempt = 0
    while ($true) {
        $attempt++
        Write-Host "[*] $label"
        Remove-Item -LiteralPath $expect -ErrorAction SilentlyContinue
        & $body
        if ((Test-Path -LiteralPath $expect) -and
            ((Get-Item -LiteralPath $expect).Length -gt 0)) {
            return
        }
        if ($attempt -ge 4) {
            throw "$label failed: $expect not produced after $attempt attempts"
        }
        Write-Host "[!] ${label}: output missing, retrying..."
        Start-Sleep -Seconds 1
    }
}

# --- 0a) Build userspace ELF binary (Step 4.3) --------------------------------
# This must exist BEFORE gen_initrd packs it into initrd.img.  Uses -nostdlib
# and a custom link script (user.ld) instead of the kernel link list.
$USERFLAGS = @(
    "-target", "x86_64-freestanding",
    "-ffreestanding", "-fno-pic", "-mno-red-zone", "-O2",
    "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-fno-builtin",
    "-mno-sse", "-mno-sse2", "-mno-sse3", "-mno-ssse3",
    "-mno-sse4",
    "-mno-avx", "-mno-avx2", "-mno-fma",
    "-Wall", "-Wextra"
)
Invoke-File "Compile user_app.c" (Join-Path $ROOT "user_app.o") { & $ZIG cc @USERFLAGS -c user_app.c -o (Join-Path $ROOT "user_app.o") }
Invoke-File "Link user_app.elf" "user_app.elf" {
    & $ZIG cc -target x86_64-freestanding -fno-pic -nostdlib `
        "-Wl,-T,user.ld" "-Wl,-e,main" "-Wl,--build-id=none" `
        -o user_app.elf user_app.o
}

# --- 0b) Step 5.2 userspace process test -------------------------------------
# Same freestanding user build; packed into initrd for the kernel to spawn as
# a real process (private cloned address space, scheduler-driven ring 3).
Invoke-File "Compile fork_test.c" "fork_test.o" { & $ZIG cc @USERFLAGS -c fork_test.c -o fork_test.o }
Invoke-File "Link fork_test.elf" "fork_test.elf" {
    & $ZIG cc -target x86_64-freestanding -fno-pic -nostdlib `
        "-Wl,-T,user.ld" "-Wl,-e,main" "-Wl,--build-id=none" `
        -o fork_test.elf fork_test.o
}

# --- 0c) Step 5.3 userspace libc + /bin/init + /bin/payload -------------------
# The freestanding libc objects are compiled once and statically linked (with
# -I libc on the compile line) into init.elf and payload.elf.  Both binaries
# must exist BEFORE gen_initrd packs them into initrd/bin/.
$LIBINC = @("-I", (Join-Path $ROOT "libc"))
Invoke-File "Compile libc syscall.c" "libc_syscall.o" { & $ZIG cc @USERFLAGS @LIBINC -c libc\syscall.c -o libc_syscall.o }
Invoke-File "Compile libc string.c" "libc_string.o"  { & $ZIG cc @USERFLAGS @LIBINC -c libc\string.c  -o libc_string.o }
Invoke-File "Compile libc stdio.c" "libc_stdio.o"   { & $ZIG cc @USERFLAGS @LIBINC -c libc\stdio.c   -o libc_stdio.o }
Invoke-File "Compile libc stdlib.c" "libc_stdlib.o"  { & $ZIG cc @USERFLAGS @LIBINC -c libc\stdlib.c  -o libc_stdlib.o }
Invoke-File "Compile libc socket.c" "libc_socket.o"  { & $ZIG cc @USERFLAGS @LIBINC -c libc\socket.c  -o libc_socket.o }
Invoke-File "Compile init.c" "init.o"  { & $ZIG cc @USERFLAGS @LIBINC -c bin\init.c  -o init.o }
Invoke-File "Link init.elf" "init.elf" {
    & $ZIG cc -target x86_64-freestanding -fno-pic -nostdlib `
        "-Wl,-T,user.ld" "-Wl,-e,main" "-Wl,--build-id=none" `
        -o init.elf init.o libc_syscall.o libc_string.o libc_stdio.o libc_stdlib.o
}
Invoke-File "Compile payload.c" "payload.o" { & $ZIG cc @USERFLAGS @LIBINC -c bin\payload.c -o payload.o }
Invoke-File "Link payload.elf" "payload.elf" {
    & $ZIG cc -target x86_64-freestanding -fno-pic -nostdlib `
        "-Wl,-T,user.ld" "-Wl,-e,main" "-Wl,--build-id=none" `
        -o payload.elf payload.o libc_syscall.o libc_string.o libc_stdio.o libc_stdlib.o
}

# --- 0d) Step 8.1 Ring-3 port scanner ----------------------------------------
# bin/scan.c links the full libc INCLUDING the socket wrappers; packed into
# initrd/bin/ for the shell `portscan` command to spawn with arguments.
Invoke-File "Compile scan.c" "scan.o"  { & $ZIG cc @USERFLAGS @LIBINC -c bin\scan.c  -o scan.o }
Invoke-File "Link scan.elf" "scan.elf" {
    & $ZIG cc -target x86_64-freestanding -fno-pic -nostdlib `
        "-Wl,-T,user.ld" "-Wl,-e,main" "-Wl,--build-id=none" `
        -o scan.elf scan.o libc_syscall.o libc_string.o libc_stdio.o libc_stdlib.o libc_socket.o
}

# --- 0e) Step 8.2 Ring-3 packet sniffer ---------------------------------------
# bin/sniffer.c links the full libc INCLUDING the socket wrappers; packed
# into initrd/bin/ for the shell `sniffer` command to spawn with arguments.
Invoke-File "Compile sniffer.c" "sniffer.o"  { & $ZIG cc @USERFLAGS @LIBINC -c bin\sniffer.c  -o sniffer.o }
Invoke-File "Link sniffer.elf" "sniffer.elf" {
    & $ZIG cc -target x86_64-freestanding -fno-pic -nostdlib `
        "-Wl,-T,user.ld" "-Wl,-e,main" "-Wl,--build-id=none" `
        -o sniffer.elf sniffer.o libc_syscall.o libc_string.o libc_stdio.o libc_stdlib.o libc_socket.o
}

# --- 0g) Step 9.2 FAT32 SATA disk image ---------------------------------------
# build/disk.img is (re)formatted as a FAT32 superfloppy with TEST.TXT
# ("MOP-FAT32-OK") by mkfat32.py, so the Step 9.1 LBA-0 MBR check and
# the Step 9.2 BPB/file self-tests both PASS deterministically. The boot
# sector carries 0x55AA, satisfying the 9.1 MBR signature path.
Invoke-File "Format FAT32 disk.img" (Join-Path $ROOT "build\disk.img") { & $PY (Join-Path $ROOT "mkfat32.py") (Join-Path $ROOT "build\disk.img") }

# --- 1) Generate the initrd (tar blob) -----------------------------------------
# Regenerated every build so kernel.c keeps in sync with the archive contents.
# gen_initrd.py packs all user programs into the initrd archive.
Invoke-File "Generate initrd" (Join-Path $ROOT "initrd.img") { & $PY (Join-Path $ROOT "gen_initrd.py") }

# --- 2) Compile C units ------------------------------------------------------
Invoke-File "Compile kernel.c" "kernel.o"      { & $ZIG cc @CFLAGS -c kernel.c -o kernel.o }
Invoke-File "Compile vga.c" "vga.o"         { & $ZIG cc @CFLAGS -c vga.c    -o vga.o    }
Invoke-File "Compile kernel_events.c" "kernel_events.o" { & $ZIG cc @CFLAGS -c kernel_events.c -o kernel_events.o }
Invoke-File "Compile fb_console.c" "fb_console.o" { & $ZIG cc @CFLAGS -c fb_console.c -o fb_console.o }
Invoke-File "Compile pmm.c" "pmm.o"         { & $ZIG cc @CFLAGS -c pmm.c    -o pmm.o    }
Invoke-File "Compile vmm.c" "vmm.o"         { & $ZIG cc @CFLAGS -c vmm.c    -o vmm.o    }
Invoke-File "Compile heap.c" "heap.o"        { & $ZIG cc @CFLAGS -c heap.c   -o heap.o   }
Invoke-File "Compile task.c" "task.o"        { & $ZIG cc @CFLAGS -c task.c   -o task.o   }
Invoke-File "Compile sched.c" "sched.o"       { & $ZIG cc @CFLAGS -c sched.c  -o sched.o  }
Invoke-File "Compile pic.c" "pic.o"         { & $ZIG cc @CFLAGS -c pic.c    -o pic.o    }
Invoke-File "Compile irq.c" "irq.o"         { & $ZIG cc @CFLAGS -c irq.c    -o irq.o    }
Invoke-File "Compile pit.c" "pit.o"         { & $ZIG cc @CFLAGS -c pit.c    -o pit.o    }
Invoke-File "Compile keyboard.c" "keyboard.o"    { & $ZIG cc @CFLAGS -c keyboard.c -o keyboard.o }
Invoke-File "Compile mouse.c" "mouse.o"       { & $ZIG cc @CFLAGS -c mouse.c -o mouse.o }
Invoke-File "Compile serial.c" "serial.o"      { & $ZIG cc @CFLAGS -c serial.c -o serial.o }
Invoke-File "Compile kprintf.c" "kprintf.o"     { & $ZIG cc @CFLAGS -c kprintf.c -o kprintf.o }
Invoke-File "Compile logs.c" "logs.o"          { & $ZIG cc @CFLAGS -c logs.c    -o logs.o    }
Invoke-File "Compile vfs.c" "vfs.o"         { & $ZIG cc @CFLAGS -c vfs.c     -o vfs.o    }
Invoke-File "Compile initrd.c" "initrd.o"      { & $ZIG cc @CFLAGS -c initrd.c  -o initrd.o }
Invoke-File "Compile ata.c" "ata.o"         { & $ZIG cc @CFLAGS -c ata.c     -o ata.o    }
Invoke-File "Compile gdt.c" "gdt.o"         { & $ZIG cc @CFLAGS -c gdt.c     -o gdt.o    }
Invoke-File "Compile syscall.c" "syscall.o"     { & $ZIG cc @CFLAGS -c syscall.c -o syscall.o }
Invoke-File "Compile elf.c" "elf.o"         { & $ZIG cc @CFLAGS -c elf.c     -o elf.o    }
Invoke-File "Compile shell.c" "shell.o"       { & $ZIG cc @CFLAGS -c shell.c   -o shell.o  }
Invoke-File "Compile process.c" "process.o"     { & $ZIG cc @CFLAGS -c process.c -o process.o }
Invoke-File "Compile acpi.c" "acpi.o"        { & $ZIG cc @CFLAGS -c acpi.c    -o acpi.o   }
Invoke-File "Compile pci.c" "pci.o"         { & $ZIG cc @CFLAGS -c pci.c     -o pci.o    }
Invoke-File "Compile e1000.c" "e1000.o"       { & $ZIG cc @CFLAGS -c e1000.c   -o e1000.o  }
Invoke-File "Compile net.c" "net.o"         { & $ZIG cc @CFLAGS -c net.c     -o net.o    }
Invoke-File "Compile arp.c" "arp.o"         { & $ZIG cc @CFLAGS -c arp.c     -o arp.o    }
Invoke-File "Compile upnp.c" "upnp.o"        { & $ZIG cc @CFLAGS -c upnp.c    -o upnp.o   }
Invoke-File "Compile ai_agent.c" "ai_agent.o" { & $ZIG cc @CFLAGS -c ai_agent.c -o ai_agent.o }
Invoke-File "Compile icmp.c" "icmp.o"        { & $ZIG cc @CFLAGS -c icmp.c    -o icmp.o   }
Invoke-File "Compile udp.c" "udp.o"         { & $ZIG cc @CFLAGS -c udp.c     -o udp.o    }
Invoke-File "Compile tcp.c" "tcp.o"         { & $ZIG cc @CFLAGS -c tcp.c     -o tcp.o    }
Invoke-File "Compile ahci.c" "ahci.o"        { & $ZIG cc @CFLAGS -c ahci.c    -o ahci.o   }
Invoke-File "Compile fat32.c" "fat32.o"       { & $ZIG cc @CFLAGS -c fat32.c   -o fat32.o  }
Invoke-File "Compile apic.c" "apic.o"        { & $ZIG cc @CFLAGS -c apic.c    -o apic.o   }
Invoke-File "Compile spinlock.c" "spinlock.o"  { & $ZIG cc @CFLAGS -c spinlock.c  -o spinlock.o }

# --- 2.5) Compile Live-USB stub objects (Step 11.1) ----------------------
Invoke-File "Compile sys_pc/gop_vbe.c" "sys_pc/gop_vbe.o" { & $ZIG cc @CFLAGS -c sys_pc/gop_vbe.c -o sys_pc/gop_vbe.o }
Invoke-File "Compile sys_mobile/mipi_dsi.c" "sys_mobile/mipi_dsi.o" { & $ZIG cc @CFLAGS -c sys_mobile/mipi_dsi.c -o sys_mobile/mipi_dsi.o }
Invoke-File "Compile sys_mobile/usb_otg_touch.c" "sys_mobile/usb_otg_touch.o" { & $ZIG cc @CFLAGS -c sys_mobile/usb_otg_touch.c -o sys_mobile/usb_otg_touch.o }

# --- 2.7) Compile kernel/memory (PMM + VMM enhanced) --------------------
Invoke-File "Compile kernel/memory/pmm_enhanced.c" "kernel/memory/pmm_enhanced.o" { & $ZIG cc @CFLAGS -c kernel/memory/pmm_enhanced.c -o kernel/memory/pmm_enhanced.o }
Invoke-File "Compile kernel/memory/vmm_enhanced.c" "kernel/memory/vmm_enhanced.o" { & $ZIG cc @CFLAGS -c kernel/memory/vmm_enhanced.c -o kernel/memory/vmm_enhanced.o }

# --- 2.8) Compile kernel/scheduling (preemptive MLFQ + context switch) ---
Invoke-File "Compile kernel/scheduling/sched_preempt.c" "kernel/scheduling/sched_preempt.o" { & $ZIG cc @CFLAGS -c kernel/scheduling/sched_preempt.c -o kernel/scheduling/sched_preempt.o }

# --- 2.9) Compile kernel/resource (quota controller) --------------------
Invoke-File "Compile kernel/resource/resource.c" "kernel/resource/resource.o" { & $ZIG cc @CFLAGS -c kernel/resource/resource.c -o kernel/resource/resource.o }

# --- 2.10) Compile kernel/events (event queue + syscall dispatch) -------
Invoke-File "Compile kernel/events/event_queue.c" "kernel/events/event_queue.o" { & $ZIG cc @CFLAGS -c kernel/events/event_queue.c -o kernel/events/event_queue.o }
Invoke-File "Compile kernel/events/syscall_dispatch_ext.c" "kernel/events/syscall_dispatch_ext.o" { & $ZIG cc @CFLAGS -c kernel/events/syscall_dispatch_ext.c -o kernel/events/syscall_dispatch_ext.o }

Invoke-File "Assemble switch.asm (elf64)" "switch.o" { & $NASM -f elf64 switch.asm -o switch.o }
Invoke-File "Assemble switch_task.asm (elf64)" "kernel/scheduling/switch_task.o" { & $NASM -f elf64 kernel/scheduling/switch_task.asm -o kernel/scheduling/switch_task.o }
Invoke-File "Assemble ap_tramp.asm (elf64)" "ap_tramp.o" { & $NASM -f elf64 ap_tramp.asm -o ap_tramp.o }
Invoke-File "Assemble irq_stubs.asm (elf64)" "irq_stubs.o" { & $NASM -f elf64 irq_stubs.asm -o irq_stubs.o }
Invoke-File "Compile panic.c" "panic.o" { & $ZIG cc @CFLAGS -c panic.c -o panic.o }
Invoke-File "Assemble exc_stubs.asm (elf64)" "exc_stubs.o" { & $NASM -f elf64 exc_stubs.asm -o exc_stubs.o }
Invoke-File "Assemble syscall_entry.asm (elf64)" "syscall_entry.o" { & $NASM -f elf64 syscall_entry.asm -o syscall_entry.o }

# --- 3) Link to a freestanding ELF at 0x100000 -------------------------------
# Build the link argument list as an array (PowerShell passes arrays as separate args)
$link_args = @(
    "kernel.o", "vga.o", "fb_console.o", "pmm.o", "vmm.o", "heap.o", "task.o", "sched.o",
    "kernel_events.o",
    "switch.o", "pic.o", "irq.o", "pit.o", "keyboard.o", "mouse.o",
    "serial.o", "kprintf.o", "logs.o", "vfs.o", "initrd.o", "ata.o",
    "irq_stubs.o", "exc_stubs.o", "panic.o", "gdt.o", "syscall.o", "syscall_entry.o", "elf.o",
    "shell.o", "process.o", "acpi.o", "pci.o", "e1000.o", "net.o",
    "arp.o", "upnp.o", "ai_agent.o", "icmp.o", "udp.o", "tcp.o",
    "ahci.o", "fat32.o", "apic.o", "ap_tramp.o", "spinlock.o",
    "sys_pc/gop_vbe.o", "sys_mobile/mipi_dsi.o",
    "sys_mobile/usb_otg_touch.o",
    "kernel/memory/pmm_enhanced.o", "kernel/memory/vmm_enhanced.o",
    "kernel/scheduling/sched_preempt.o",
    "kernel/scheduling/switch_task.o",
    "kernel/resource/resource.o",
    "kernel/events/event_queue.o",
    "kernel/events/syscall_dispatch_ext.o"
)


Invoke-File "Link kernel.elf" "kernel.elf" {
    & $ZIG cc -target x86_64-freestanding -fno-pic -nostdlib `
        "-Wl,-T,linker.ld" "-Wl,-e,kernel_main" "-Wl,--build-id=none" `
        -o kernel.elf @link_args
}

# --- 4) Flatten to a raw blob -------------------------------------------------
# flatbin.py replicates `objcopy -O binary` (LOAD segments at p_paddr-base,
# gaps + NOBITS .bss zero-filled); `zig objcopy` cannot spawn its backend in
# this environment and no system objcopy exists.
Invoke-File "Flatten kernel.bin" "kernel.bin" { & $PY (Join-Path $ROOT "flatbin.py") (Join-Path $ROOT "kernel.elf") (Join-Path $ROOT "kernel.bin") }

$kernelSize = (Get-Item kernel.bin).Length
Write-Host "[*] kernel.bin = $kernelSize bytes"

$initrdSize = (Get-Item (Join-Path $ROOT "initrd.img")).Length
Write-Host "[*] initrd.img = $initrdSize bytes"
if ($initrdSize -gt 0x60000) {
    throw "initrd exceeds reserved low-memory window (0x60000 bytes)"
}

# --- 5) Build the UEFI loader (Zig, x86_64-uefi) ----------------------------
# Zig rejects -femit-bin paths ending in .efi/.exe, so build to an extensionless
# path (build/BOOTX64) and rename to build/BOOTX64.EFI afterwards.
New-Item -ItemType Directory -Force -Path (Join-Path $ROOT "build") | Out-Null
$uefiOut = Join-Path $ROOT "build\BOOTX64"
Invoke-File "Compile UEFI loader (Zig, x86_64-uefi)" $uefiOut {
    & $ZIG build-exe -target x86_64-uefi -O ReleaseSmall "-femit-bin=$uefiOut" (Join-Path $ROOT "uefi_boot.zig")
}
if (Test-Path -LiteralPath (Join-Path $ROOT "build\BOOTX64.EFI")) {
    Remove-Item -LiteralPath (Join-Path $ROOT "build\BOOTX64.EFI") -Force
}
Rename-Item -LiteralPath (Join-Path $ROOT "build\BOOTX64") -NewName "BOOTX64.EFI"
Write-Host "[*] build\BOOTX64.EFI = $((Get-Item (Join-Path $ROOT 'build\BOOTX64.EFI')).Length) bytes"

# Copy kernel.elf into build/ so mkuefi.py can also drop it in the ESP.
if (Test-Path -LiteralPath (Join-Path $ROOT "kernel.elf")) {
    Copy-Item -LiteralPath (Join-Path $ROOT "kernel.elf") `
              -Destination (Join-Path $ROOT "build\kernel.elf") -Force
}
Copy-Item -LiteralPath (Join-Path $ROOT "kernel.bin") `
          -Destination (Join-Path $ROOT "build\kernel.bin") -Force
Copy-Item -LiteralPath (Join-Path $ROOT "initrd.img") `
          -Destination (Join-Path $ROOT "build\initrd.img") -Force

# --- 6) Build the GPT/FAT32 ESP image (mopos.img) ---------------------------
Invoke-File "Build UEFI GPT image (mopos.img)" (Join-Path $ROOT "build\mopos.img") {
    & $PY (Join-Path $ROOT "mkuefi.py") (Join-Path $ROOT "build\mopos.img")
    if ($LASTEXITCODE -ne 0) {
        throw "mkuefi.py failed with exit code $LASTEXITCODE"
    }
}
Write-Host "[+] Build complete.  Boot it with:"
Write-Host "    powershell -ExecutionPolicy Bypass -File run.ps1"

# --- Clean intermediate artifacts -------------------------------------------
    Remove-Item -LiteralPath `
        (Join-Path $ROOT "kernel.o"), `
        (Join-Path $ROOT "vga.o"), `
        (Join-Path $ROOT "fb_console.o"), `
        (Join-Path $ROOT "pmm.o"), `
        (Join-Path $ROOT "vmm.o"), `
        (Join-Path $ROOT "heap.o"), `
        (Join-Path $ROOT "task.o"), `
        (Join-Path $ROOT "sched.o"), `
        (Join-Path $ROOT "switch.o"), `
        (Join-Path $ROOT "pic.o"), `
        (Join-Path $ROOT "irq.o"), `
        (Join-Path $ROOT "pit.o"), `
        (Join-Path $ROOT "keyboard.o"), `
        (Join-Path $ROOT "mouse.o"), `
        (Join-Path $ROOT "serial.o"), `
        (Join-Path $ROOT "kprintf.o"), `
        (Join-Path $ROOT "logs.o"), `
        (Join-Path $ROOT "vfs.o"), `
        (Join-Path $ROOT "initrd.o"), `
        (Join-Path $ROOT "ata.o"), `
        (Join-Path $ROOT "gdt.o"), `
        (Join-Path $ROOT "syscall.o"), `
        (Join-Path $ROOT "syscall_entry.o"), `
        (Join-Path $ROOT "irq_stubs.o"), `
        (Join-Path $ROOT "exc_stubs.o"), `
        (Join-Path $ROOT "panic.o"), `
        (Join-Path $ROOT "elf.o"), `
        (Join-Path $ROOT "shell.o"), `
        (Join-Path $ROOT "process.o"), `
        (Join-Path $ROOT "user_app.o"), `
        (Join-Path $ROOT "fork_test.o"), `
        (Join-Path $ROOT "libc_syscall.o"), `
        (Join-Path $ROOT "libc_string.o"), `
        (Join-Path $ROOT "libc_stdio.o"), `
        (Join-Path $ROOT "libc_stdlib.o"), `
        (Join-Path $ROOT "libc_socket.o"), `
        (Join-Path $ROOT "init.o"), `
        (Join-Path $ROOT "payload.o"), `
        (Join-Path $ROOT "scan.o"), `
        (Join-Path $ROOT "sniffer.o"), `
        (Join-Path $ROOT "acpi.o"), `
        (Join-Path $ROOT "pci.o"), `
        (Join-Path $ROOT "e1000.o"), `
        (Join-Path $ROOT "net.o"), `
        (Join-Path $ROOT "arp.o"), `
        (Join-Path $ROOT "upnp.o"), `
        (Join-Path $ROOT "icmp.o"), `
        (Join-Path $ROOT "udp.o"), `
        (Join-Path $ROOT "tcp.o"), `
        (Join-Path $ROOT "ahci.o"), `
        (Join-Path $ROOT "fat32.o"), `
        (Join-Path $ROOT "apic.o"), `
        (Join-Path $ROOT "spinlock.o"), `
        (Join-Path $ROOT "ap_tramp.o"), `
        (Join-Path $ROOT "ai_agent.o"), `
        (Join-Path $ROOT "kernel/memory/pmm_enhanced.o"), `
        (Join-Path $ROOT "kernel/memory/vmm_enhanced.o"), `
        (Join-Path $ROOT "kernel/scheduling/sched_preempt.o"), `
        (Join-Path $ROOT "kernel/scheduling/switch_task.o"), `
        (Join-Path $ROOT "kernel/resource/resource.o"), `
        (Join-Path $ROOT "kernel/events/event_queue.o"), `
        (Join-Path $ROOT "kernel/events/syscall_dispatch_ext.o") -ErrorAction SilentlyContinue

Write-Host "[+] Build complete."
