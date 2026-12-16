# ============================================================================
# /* Migrated to UEFI on Friday, October 30, 2026 */
#  MOP OS - UEFI QEMU run rule
#
#  Boots build/mopos.img under QEMU with OVMF firmware (UEFI), a q35 machine,
#  256 MiB RAM, virtio-gpu and an e1000 NIC backed by user-mode networking.
#  The AHCI disk image (build/disk.img) is attached for the storage self-tests.
#
#  NOTE (Step 13.1): -vga virtio is used instead of -vga std.  With the std
#  VGA the guest's raw framebuffer writes reach the LFB (proven by kernel-side
#  readback) but QEMU's scanned-out surface loses late writes to multi-written
#  cells (the GUI cursor leaves stale "ghost" cells on screen).  virtio-gpu
#  scans the very same LFB the guest writes, so the Ring-3 GUI renders
#  correctly.  Revert to "-vga std" here to get the old behaviour back.
#
#  Usage : powershell -ExecutionPolicy Bypass -File run.ps1
# ============================================================================
$ErrorActionPreference = "Stop"
$QEMU = "C:\Program Files\qemu\qemu-system-x86_64.exe"
$IMG  = Join-Path $PSScriptRoot "build\mopos.img"
$DISK = Join-Path $PSScriptRoot "build\disk.img"

if (-not (Test-Path -LiteralPath $IMG)) {
    throw "build\mopos.img not found - run build.ps1 first"
}

# Resolve OVMF firmware: prefer a combined OVMF.fd, otherwise use QEMU's
# split code/vars pflash files.  Both paths are checked in order.
$OVMF_CODE = $null
$OVMF_VARS = $null
$candidates = @(
    "C:\Program Files\qemu\share\OVMF.fd",
    "C:\Program Files\qemu\share\edk2-x86_64-code.fd",
    "C:\Program Files\qemu\share\edk2-i386-code.fd"
)
foreach ($c in $candidates) {
    if (Test-Path -LiteralPath $c) { $OVMF_CODE = $c; break }
}

if (Test-Path -LiteralPath "C:\Program Files\qemu\share\OVMF.fd") {
    # Combined image: use -bios
    & $QEMU `
        -machine q35 `
        -m 256M `
        -vga virtio `
        -bios "C:\Program Files\qemu\share\OVMF.fd" `
        -drive format=raw,file=$IMG,if=none,id=esp `
        -device ide-hd,drive=esp,bus=ide.0 `
        -drive id=disk,file=$DISK,if=none,format=raw `
        -device ahci,id=ahci `
        -device ide-hd,drive=disk,bus=ahci.0 `
        -net nic,model=e1000 -net user `
        -serial stdio -monitor null
} else {
    if (-not $OVMF_CODE) {
        throw "No OVMF firmware found in C:\Program Files\qemu\share"
    }
    $varsCandidates = @(
        "C:\Program Files\qemu\share\OVMF_VARS.fd",
        "C:\Program Files\qemu\share\edk2-i386-vars.fd"
    )
    $varsSource = $null
    foreach ($c in $varsCandidates) {
        if (Test-Path -LiteralPath $c) { $varsSource = $c; break }
    }
    # Always copy to a writable location: Program Files vars are read-only.
    $OVMF_VARS = Join-Path $PSScriptRoot "build\ovmf_vars.fd"
    New-Item -ItemType Directory -Force -Path (Join-Path $PSScriptRoot "build") | Out-Null
    if ($varsSource) {
        Copy-Item -LiteralPath $varsSource -Destination $OVMF_VARS -Force
    } elseif (-not (Test-Path -LiteralPath $OVMF_VARS)) {
        throw "No OVMF vars file found"
    }
    Write-Host "[*] Using OVMF code: $OVMF_CODE"
    Write-Host "[*] Using OVMF vars: $OVMF_VARS"
    & $QEMU `
        -machine q35 `
        -m 256M `
        -vga virtio `
        -boot order=c `
        -drive if=pflash,format=raw,readonly=on,file=$OVMF_CODE `
        -drive if=pflash,format=raw,file=$OVMF_VARS `
        -drive format=raw,file=$IMG,if=none,id=esp `
        -device ide-hd,drive=esp,bus=ide.0 `
        -drive id=disk,file=$DISK,if=none,format=raw `
        -device ahci,id=ahci `
        -device ide-hd,drive=disk,bus=ahci.0 `
        -net nic,model=e1000 -net user `
        -serial stdio -monitor null
}