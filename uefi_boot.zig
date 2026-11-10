// /* Migrated to UEFI on Friday, October 30, 2026 */
// ============================================================================
//  MOP OS - native 64-bit UEFI boot loader (BOOTX64.EFI)
//
//  This file permanently replaces the legacy 16-bit real-mode boot chain
//  (boot.asm + MBR + INT 13h + VBE/INT 10h).  It is a UEFI application built
//  for the x86_64-uefi target and is started directly by OVMF.
//
//  Responsibilities:
//    1. Open the EFI System Partition through EFI_SIMPLE_FILE_SYSTEM_PROTOCOL.
//    2. Load \EFI\MOPOS\KERNEL.BIN and \EFI\MOPOS\INITRD.IMG into memory.
//    3. Query the GOP framebuffer and publish it in the BOOT_INFO block that
//       the C kernel already consumes (magic 0x56424531 at 0x534).
//    4. Exit UEFI boot services.
//    5. Build the kernel's bootstrap page tables (PML4/PDPT/PD at
//       0x1000/0x2000/0x3000, low 1 GiB identity mapped with 2 MiB pages),
//       a 256-entry IDT at 0x5000, a halt stub at 0x8000 and a boot GDT at
//       0x9000 (same selector layout the kernel expects: 0x08/0x10/0x18).
//    6. Copy KERNEL.BIN to 0x100000 and INITRD.IMG to 0x20000, then far-jump
//       into kernel_main at 0x100000.
//
//  Build:
//    zig build-exe -target x86_64-uefi -O ReleaseSmall \
//        -femit-bin=build/BOOTX64 uefi_boot.zig
//    (the PE/COFF output is renamed to EFI/BOOT/BOOTX64.EFI by mkuefi.py)
// ============================================================================

const std = @import("std");
const uefi = std.os.uefi;

const BootServices = uefi.tables.BootServices;
const MemoryType = uefi.tables.MemoryType;
const SimpleFileSystem = uefi.protocol.SimpleFileSystem;
const GraphicsOutput = uefi.protocol.GraphicsOutput;
const LoadedImage = uefi.protocol.LoadedImage;

const KERNEL_DEST: u64 = 0x100000;
const INITRD_DEST: u64 = 0x20000;
const KERNEL_WINDOW: usize = 0x100000; // 1 MiB, matches PMM low reservation
const INITRD_WINDOW: usize = 0x60000; // 384 KiB, historical initrd window

// ---- UEFI memory map hand-off to the C kernel ----------------------------
// The map is copied to a fixed physical address before ExitBootServices so
// the kernel can find it after the firmware is gone.  The address, total
// size, descriptor size and descriptor count are also stamped into BOOT_INFO
// (see buildBootEnvironment / kernel.c BOOT_INFO_* defines).
//
// 0x80000 (512 KiB) was chosen because:
//   - it lies above the initrd window (0x20000..0x80000) and below the
//     kernel image (0x100000..0x200000), so it cannot corrupt either;
//   - it is inside the 2 MiB range the kernel PMM pins
//     (pmm.c: pmm_reserve_range(0, 0x200000)), so the kernel will never
//     hand out those frames.
//
// Metadata block right after the map copy (also stamped on EBS retry):
//   0x90000 = map size, 0x90008 = descriptor size, 0x90010 = descriptor count,
//   0x90018 = GOP framebuffer phys base, 0x90020 = framebuffer size in bytes.
const MEM_MAP_ADDR: u64 = 0x80000; // fixed physical address for the map copy
const MEM_MAP_PAGES: u64 = 16; // 64 KiB / 4 KiB = 16 pages

// BOOT_INFO extensions (offsets from BOOT_INFO = 0x500, u64 each unless noted)
const BOOT_INFO_MEM_MAP_ADDR:     u64 = 0x540; // phys. addr of map copy
const BOOT_INFO_MEM_MAP_SIZE:     u64 = 0x548; // total map bytes
const BOOT_INFO_MEM_MAP_DESC_SIZE:u64 = 0x550; // UEFI descriptor size
const BOOT_INFO_MEM_MAP_DESC_COUNT:u64 = 0x558; // number of descriptors

const PML4_ADDR: u64 = 0x1000;
const PDPT_ADDR: u64 = 0x2000;
const PD_ADDR: u64 = 0x3000;
const IDT_ADDR: u64 = 0x5000;
const HALT_STUB: u64 = 0x8000;
const GDT_ADDR: u64 = 0x9000;

const BOOT_INFO: u64 = 0x500;
const GOP_MAGIC: u32 = 0x56424531;

const KERNEL_PATH = "\\EFI\\MOPOS\\KERNEL.BIN";
const INITRD_PATH = "\\EFI\\MOPOS\\INITRD.IMG";

// ---------------------------------------------------------------------------
//  Serial debug channel (COM1: 0x3F8) - "black box" diagnostics
//  Used for the [BOOT] messages around ExitBootServices so we can tell
//  whether EBS succeeded even if the VGA console freezes.
// ---------------------------------------------------------------------------
const COM1_PORT: u16 = 0x3F8;
const COM1_LCR: u16 = 0x3FB;
const COM1_LSR: u16 = 0x3FD;
const COM1_IER: u16 = 0x3F9;
const COM1_MCR: u16 = 0x3FC;
const COM1_FCR: u16 = 0x3FA;

fn outb(port: u16, value: u8) void {
    // Force `value` into %al and `port` into %dx (IN/OUT require %dx for the
    // port), then issue the byte port instruction.  Uses flexible "r"
    // constraints because fixed "a"/"d" input-only operands fail register
    // allocation in this Zig/LLVM toolchain.
    asm volatile ("movb %[val], %%al\n\tmovw %[prt], %%dx\n\toutb %%al, %%dx" : : [val] "r"(value), [prt] "r"(port));
}

fn inb(port: u16) u8 {
    var value: u8 = undefined;
    asm volatile ("movw %[prt], %%dx\n\tinb %%dx, %%al\n\tmovb %%al, %[val]" : [val] "=r"(value) : [prt] "r"(port));
    return value;
}

fn serial_init() void {
    outb(COM1_LCR, 0x80);              // DLAB = 1
    outb(COM1_PORT, 0x03);             // baud divisor lo  = 3  -> 38400 baud
    outb(COM1_IER, 0x00);              // baud divisor hi  = 0
    outb(COM1_LCR, 0x03);              // DLAB = 0, 8N1
    outb(COM1_IER, 0x00);              // disable interrupts
    outb(COM1_MCR, 0x03);              // DTR + RTS
    outb(COM1_FCR, 0x07);              // enable FIFOs
}

fn serial_putc(c: u8) void {
    // Wait for Transmit Holding Register Empty (LSR bit 5).
    var tries: u16 = 0;
    while ((inb(COM1_LSR) & 0x20) == 0) : (tries += 1) {
        if (tries >= 50000) break;
    }
    outb(COM1_PORT, c);
}

fn serial_print(comptime msg: []const u8) void {
    for (msg) |c| serial_putc(c);
}

fn serial_print_hex(value: u64) void {
    serial_putc('0');
    serial_putc('x');
    // Fixed-width 16-digit hex (leading zeros), most-significant nibble first.
    var digits: [16]u8 = undefined;
    var v: u64 = value;
    var i: u8 = 0;
    while (i < 16) : (i += 1) {
        digits[15 - i] = @intCast(v % 16);
        v = v / 16;
    }
    for (digits) |d| serial_putc(d);
}

// ---------------------------------------------------------------------------
const GdtPointer = packed struct {
    limit: u16,
    base: u64,
};

var gdtr: GdtPointer = .{ .limit = 4 * 8 - 1, .base = GDT_ADDR };
var idtr: GdtPointer = .{ .limit = 256 * 16 - 1, .base = IDT_ADDR };

fn print(comptime msg: []const u8) void {
    const out = uefi.system_table.con_out orelse return;
    _ = out.outputString(std.unicode.utf8ToUtf16LeStringLiteral(msg)) catch {};
}

/// Runtime UTF-8 -> UTF-16 console output (used for error diagnostics).
fn printRuntime(msg: []const u8) void {
    const out = uefi.system_table.con_out orelse return;
    var buf: [512]u16 = undefined;
    var len: usize = 0;
    for (msg) |ch| {
        if (len + 1 >= buf.len) break;
        buf[len] = ch; // ASCII-only diagnostics
        len += 1;
    }
    buf[len] = 0;
    _ = out.outputString(buf[0..len :0]) catch {};
}

fn halt() noreturn {
    while (true) {
        asm volatile ("cli; hlt");
    }
}

pub fn main() void {
    run() catch |err| {
        print("\r\nMOP OS: UEFI loader failed: ");
        printRuntime(@errorName(err));
        print("\r\n");
        halt();
    };
}

fn run() !void {
    print("\r\nMOP OS - 64-bit UEFI loader\r\n");
    print("Migrated to UEFI on Friday, October 30, 2026\r\n");

    const bs = uefi.system_table.boot_services orelse return error.NoBootServices;

    // ---- 1. Reserve the fixed physical destinations before any pool use ----
    // KERNEL.BIN must live at 0x100000 (linker base) and INITRD.IMG at
    // 0x20000 (BOOT_INFO contract).  Reserving them up-front stops UEFI pool
    // allocations from landing on top of the future kernel image.
    _ = try bs.allocatePages(
        .{ .address = @as([*]align(4096) uefi.Page, @ptrFromInt(KERNEL_DEST)) },
        .loader_data,
        KERNEL_WINDOW / 4096,
    );
    _ = try bs.allocatePages(
        .{ .address = @as([*]align(4096) uefi.Page, @ptrFromInt(INITRD_DEST)) },
        .loader_data,
        INITRD_WINDOW / 4096,
    );

    // Reserve a fixed page frame for the UEFI memory map copy.  The kernel
    // reads it at this exact physical address after ExitBootServices.
    _ = try bs.allocatePages(
        .{ .address = @as([*]align(4096) uefi.Page, @ptrFromInt(MEM_MAP_ADDR)) },
        .loader_data,
        MEM_MAP_PAGES,
    );

    // ---- 2. Locate the ESP that contains this image -----------------------
    const li = (try bs.handleProtocol(LoadedImage, uefi.handle)) orelse
        return error.NoLoadedImage;
    const device_handle = li.device_handle orelse return error.NoDeviceHandle;
    const sfs = (try bs.handleProtocol(SimpleFileSystem, device_handle)) orelse
        return error.NoFileSystem;
    const root = try sfs.openVolume();

    const kernel_size = try fileSize(root, KERNEL_PATH);
    const initrd_size = try fileSize(root, INITRD_PATH);
    if (kernel_size == 0 or kernel_size > KERNEL_WINDOW) return error.KernelTooLarge;
    if (initrd_size > INITRD_WINDOW) return error.InitrdTooLarge;

    print("MOP OS: loading KERNEL.BIN and INITRD.IMG from ESP\r\n");

    const kernel_buf = try bs.allocatePool(.loader_data, kernel_size);
    const initrd_buf = try bs.allocatePool(.loader_data, if (initrd_size == 0) 1 else initrd_size);
    try readFile(root, KERNEL_PATH, kernel_buf);
    if (initrd_size != 0) try readFile(root, INITRD_PATH, initrd_buf);

    // ---- 3. Query GOP and publish the BOOT_INFO block ---------------------
    var fb = Framebuffer{};
    if ((try bs.locateProtocol(GraphicsOutput, null)) orelse
        (try bs.handleProtocol(GraphicsOutput, uefi.handle))) |gop|
    {
        fb = selectGopMode(gop) catch Framebuffer{};
    }

    // ---- 4. Copy the payloads to their fixed physical addresses ----------
    copyToPhys(KERNEL_DEST, kernel_buf);
    if (initrd_size != 0) copyToPhys(INITRD_DEST, initrd_buf);

    // ---- 5. Serial debug channel (COM1) ----------------------------------
    serial_init();

    // ---- 6. Ordered initialization before ExitBootServices ----------------
    //   1. cli                            (below)
    //   2. temporary GDT                  (buildBootEnvironment @ 0x9000)
    //   3. temporary IDT                  (buildBootEnvironment @ 0x5000)
    //   4. kernel stack                   (jumpToKernel sets rsp = 0x90000)
    //   5. ExitBootServices               (below, with serial diagnostics)
    //   6. far jump to kernel 0x100000    (jumpToKernel)
    asm volatile ("cli");

    // ---- 7. Snapshot the UEFI memory map into the reserved frame ---------
    // getMemoryMap is the only boot service allowed to surround
    // ExitBootServices (it may be re-called after a failed EBS).
    const map_buf = @as([*]align(8) u8, @ptrFromInt(MEM_MAP_ADDR))[0..MEM_MAP_PAGES * 4096];
    var map = try bs.getMemoryMap(map_buf);
    const map_desc_count: usize = map.info.len;
    const map_desc_size: usize = map.info.descriptor_size;
    const map_total_size: usize = map_desc_count * map_desc_size;

    // ---- 8. Build the bootstrap environment (before ExitBootServices) ----
    // Page tables (PML4/PDPT/PD), halt stub, IDT, GDT and the BOOT_INFO
    // hand-off block (including the memory-map address/size/count).
    buildBootEnvironment(fb, initrd_size, findRsdp(),
                         MEM_MAP_ADDR, map_total_size, map_desc_size, map_desc_count);

    // ---- 9. Exit Boot Services ------------------------------------------
    serial_print("[BOOT] Attempting ExitBootServices...\r\n");

    var retries: u32 = 0;
    var exited: bool = false;
    while (retries < 5) : (retries += 1) {
        serial_print("[BOOT] Map Key: 0x");
        serial_print_hex(@as(u64, @bitCast(map.info.key)));
        serial_print("\r\n");

        // Use the raw Status-returning entry point so we can print the
        // hex status value (the wrapped bs.exitBootServices hides it).
        const status: uefi.Status = bs._exitBootServices(uefi.handle, map.info.key);
        serial_print("[BOOT] Status: 0x");
        serial_print_hex(@as(u64, @bitCast(status)));
        serial_print("\r\n");

        if (status == .success) {
            serial_print("[BOOT] ExitBootServices SUCCESS. Jumping to kernel...\r\n");
            exited = true;
            break;
        }

        if (status == .invalid_parameter) {
            // The firmware changed the memory map: re-query it and retry EBS.
            // Re-calling getMemoryMap after a failed ExitBootServices is
            // explicitly permitted by the UEFI specification.
            map = try bs.getMemoryMap(map_buf);
            const new_desc_count: usize = map.info.len;
            const new_desc_size: usize = map.info.descriptor_size;
            const new_total_size: usize = new_desc_count * new_desc_size;
            // Restamp the BOOT_INFO memory-map fields in case they changed.
            putU64(0x540, MEM_MAP_ADDR);
            putU64(0x548, new_total_size);
            putU64(0x550, new_desc_size);
            putU64(0x558, new_total_size / new_desc_size);
            putU64(0x90000, new_total_size);
            putU64(0x90008, new_desc_size);
            putU64(0x90010, new_total_size / new_desc_size);
            putU64(0x90018, fb.base);
            putU64(0x90020, @as(u64, fb.pitch) * @as(u64, fb.height));
            continue;
        }

        // Non-retryable ExitBootServices failure.
        return error.ExitBootServicesFailed;
    }

    if (!exited) {
        print("\r\nMOP OS: ExitBootServices failed after 5 retries\r\n");
        serial_print("\r\n[BOOT] ExitBootServices FAILED after 5 retries. Halting.\r\n");
        halt();
    }

    // ---- 10. Jump to the kernel -------------------------------------------
    // From this point on no firmware call is made. jumpToKernel reloads the
    // GDT/IDT, loads the bootstrap page tables into CR3, sets up the kernel
    // stack (rsp = 0x90000) and far-returns into kernel_main at 0x100000.
    jumpToKernel();
}

// ---------------------------------------------------------------------------
//  Framebuffer description
// ---------------------------------------------------------------------------
const Framebuffer = struct {
    base: u64 = 0,
    width: u32 = 0,
    height: u32 = 0,
    pitch: u32 = 0,
    bpp: u8 = 0,
    red_size: u8 = 0,
    red_pos: u8 = 0,
    green_size: u8 = 0,
    green_pos: u8 = 0,
    blue_size: u8 = 0,
    blue_pos: u8 = 0,
};

fn maskPos(mask: u32) u8 {
    if (mask == 0) return 0;
    return @intCast(@ctz(mask));
}

fn maskSize(mask: u32) u8 {
    if (mask == 0) return 0;
    return @intCast(@popCount(mask));
}

fn selectGopMode(gop: *GraphicsOutput) !Framebuffer {
    const info = gop.mode.info;

    // Prefer 1280x720, falling back to the largest linear mode that fits.
    var best_mode: u32 = gop.mode.mode;
    var best_area: u64 = 0;
    var fallback_mode: u32 = gop.mode.mode;
    var fallback_area: u64 = @as(u64, info.horizontal_resolution) *
        @as(u64, info.vertical_resolution);
    if (info.horizontal_resolution <= 1280 and
        info.vertical_resolution <= 720)
    {
        best_area = @as(u64, info.horizontal_resolution) *
            @as(u64, info.vertical_resolution);
    }

    var id: u32 = 0;
    while (id < gop.mode.max_mode) : (id += 1) {
        const candidate = gop.queryMode(id) catch continue;
        if (candidate.pixel_format == .blt_only) continue;
        const area = @as(u64, candidate.horizontal_resolution) *
            @as(u64, candidate.vertical_resolution);
        if (area < fallback_area) {
            fallback_area = area;
            fallback_mode = id;
        }
        if (candidate.horizontal_resolution == 1280 and
            candidate.vertical_resolution == 720)
        {
            best_mode = id;
            break;
        }
        if (candidate.horizontal_resolution > 1280 or
            candidate.vertical_resolution > 720)
        {
            continue;
        }
        if (area > best_area) {
            best_area = area;
            best_mode = id;
        }
    }

    if (best_area == 0) best_mode = fallback_mode;
    if (best_mode != gop.mode.mode) {
        gop.setMode(best_mode) catch {};
    }

    const active = gop.mode.info;
    var fb = Framebuffer{
        .base = gop.mode.frame_buffer_base,
        .width = active.horizontal_resolution,
        .height = active.vertical_resolution,
        .pitch = active.pixels_per_scan_line * 4,
        .bpp = 32,
    };

    switch (active.pixel_format) {
        .red_green_blue_reserved_8_bit_per_color => {
            fb.red_pos = 0;
            fb.green_pos = 8;
            fb.blue_pos = 16;
            fb.red_size = 8;
            fb.green_size = 8;
            fb.blue_size = 8;
        },
        .blue_green_red_reserved_8_bit_per_color => {
            fb.blue_pos = 0;
            fb.green_pos = 8;
            fb.red_pos = 16;
            fb.blue_size = 8;
            fb.green_size = 8;
            fb.red_size = 8;
        },
        .bit_mask => {
            fb.red_pos = maskPos(active.pixel_information.red_mask);
            fb.green_pos = maskPos(active.pixel_information.green_mask);
            fb.blue_pos = maskPos(active.pixel_information.blue_mask);
            fb.red_size = maskSize(active.pixel_information.red_mask);
            fb.green_size = maskSize(active.pixel_information.green_mask);
            fb.blue_size = maskSize(active.pixel_information.blue_mask);
        },
        .blt_only => return error.NoLinearFramebuffer,
    }

    if (fb.base == 0 or fb.width == 0 or fb.height == 0 or
        fb.red_size == 0 or fb.green_size == 0 or fb.blue_size == 0)
        return error.InvalidFramebuffer;

    return fb;
}

// ---------------------------------------------------------------------------
//  ACPI RSDP detection from UEFI Configuration Table
// ---------------------------------------------------------------------------
/// The ACPI 2.0+ Root System Description Pointer GUID.
const Acpi20Guid = uefi.Guid{
    .time_low = 0x8868e871,
    .time_mid = 0xe4f1,
    .time_high_and_version = 0x11d3,
    .clock_seq_high_and_reserved = 0xbc,
    .clock_seq_low = 0x22,
    .node = .{ 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 },
};

/// Scan the UEFI Configuration Table for the ACPI 2.0 RSDP pointer.
/// Returns 0 if not found (kernel will stay uniprocessor).
fn findRsdp() u64 {
    const st = uefi.system_table;
    const entries = st.configuration_table;
    var i: usize = 0;
    while (i < st.number_of_table_entries) : (i += 1) {
        const entry = entries[i];
        const g = entry.vendor_guid;
        var node_match: bool = true;
        var ni: usize = 0;
        while (ni < 6) : (ni += 1) {
            if (g.node[ni] != Acpi20Guid.node[ni]) node_match = false;
        }
        if (g.time_low == Acpi20Guid.time_low and
            g.time_mid == Acpi20Guid.time_mid and
            g.time_high_and_version == Acpi20Guid.time_high_and_version and
            g.clock_seq_high_and_reserved == Acpi20Guid.clock_seq_high_and_reserved and
            g.clock_seq_low == Acpi20Guid.clock_seq_low and
            node_match)
        {
            return @intFromPtr(entry.vendor_table);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
//  FAT / file helpers
// ---------------------------------------------------------------------------
fn fileSize(root: *uefi.protocol.File, comptime path: []const u8) !usize {
    const file = try root.open(std.unicode.utf8ToUtf16LeStringLiteral(path), .read, .{});
    defer file.close() catch {};
    var info_buf: [512]u8 align(8) = undefined;
    const info = try file.getInfo(.file, &info_buf);
    return @intCast(info.file_size);
}

fn readFile(root: *uefi.protocol.File, comptime path: []const u8, buffer: []u8) !void {
    const file = try root.open(std.unicode.utf8ToUtf16LeStringLiteral(path), .read, .{});
    defer file.close() catch {};

    var total: usize = 0;
    while (total < buffer.len) {
        const got = try file.read(buffer[total..]);
        if (got == 0) break;
        total += got;
    }
    if (total != buffer.len) return error.ShortRead;
}

fn copyToPhys(dest: u64, src: []const u8) void {
    const dst: [*]u8 = @ptrFromInt(dest);
    @memcpy(dst[0..src.len], src);
}

// ---------------------------------------------------------------------------
//  Post-ExitBootServices bootstrap environment
// ---------------------------------------------------------------------------
fn putU64(addr: u64, value: u64) void {
    const p: *volatile u64 = @ptrFromInt(addr);
    p.* = value;
}

fn putU32(addr: u64, value: u32) void {
    const p: *volatile u32 = @ptrFromInt(addr);
    p.* = value;
}

fn putU8(addr: u64, value: u8) void {
    const p: *volatile u8 = @ptrFromInt(addr);
    p.* = value;
}

fn buildBootEnvironment(fb: Framebuffer, initrd_size: usize, rsdp_addr: u64,
                        mem_map_addr: u64, mem_map_size: usize,
                        mem_map_desc_size: usize, mem_map_desc_count: usize) void {
    // ---- BOOT_INFO contract consumed by kernel.c / gop_vbe.c -------------
    putU64(BOOT_INFO + 0, INITRD_DEST);
    putU64(BOOT_INFO + 8, @intCast(initrd_size));
    putU64(BOOT_INFO + 16, 0); // CORE-LOCK gate word (kernel stamps it)
    putU32(BOOT_INFO + 24, @truncate(fb.base));
    putU32(BOOT_INFO + 28, @truncate(fb.base >> 32));
    putU32(BOOT_INFO + 32, fb.width);
    putU32(BOOT_INFO + 36, fb.height);
    putU32(BOOT_INFO + 40, fb.pitch);
    putU8(BOOT_INFO + 44, fb.bpp);
    putU8(BOOT_INFO + 45, fb.red_size);
    putU8(BOOT_INFO + 46, fb.red_pos);
    putU8(BOOT_INFO + 47, fb.green_size);
    putU8(BOOT_INFO + 48, fb.green_pos);
    putU8(BOOT_INFO + 49, fb.blue_size);
    putU8(BOOT_INFO + 50, fb.blue_pos);
    putU32(BOOT_INFO + 52, GOP_MAGIC);
    putU64(BOOT_INFO + 56, rsdp_addr); // ACPI RSDP physical address (0 = none)

    // UEFI memory map hand-off (consumed by kernel.c -> pmm_init_from_map).
    // BOOT_INFO base = 0x500; the kernel reads ABSOLUTE addresses 0x540/0x548/
    // 0x550/0x558, so we stamp those exact addresses (not BOOT_INFO + offset).
    putU64(0x540, mem_map_addr);                 // physical address of map copy
    putU64(0x548, @intCast(mem_map_size));       // total map bytes
    putU64(0x550, @intCast(mem_map_desc_size));  // descriptor size
    putU64(0x558, @intCast(mem_map_desc_count)); // descriptor count

    // Also stamp known physical addresses as a fallback so the kernel can
    // locate the map metadata even if BOOT_INFO reads zero. The map itself
    // occupies 0x80000..0x90000 (64 KiB); metadata goes right after it.
    putU64(0x90000, @intCast(mem_map_size));       // map size
    putU64(0x90008, @intCast(mem_map_desc_size));  // descriptor size
    putU64(0x90010, @intCast(mem_map_desc_count)); // descriptor count
    // GOP framebuffer hand-off for the kernel PMM (pmm.c): if the framebuffer
    // lies inside managed RAM its pages must be pinned RESERVED so the kernel
    // never hands out the frames the display controller is scanning out.
    putU64(0x90018, fb.base);                      // framebuffer phys base
    putU64(0x90020, @as(u64, fb.pitch) * @as(u64, fb.height)); // bytes

    // ---- Page tables: PML4[0] -> PDPT[0] -> PD (512 x 2 MiB = 1 GiB) -----
    const pml4: [*]u64 = @ptrFromInt(PML4_ADDR);
    const pdpt: [*]u64 = @ptrFromInt(PDPT_ADDR);
    const pd: [*]u64 = @ptrFromInt(PD_ADDR);

    @memset(@as([*]u8, @ptrFromInt(PML4_ADDR))[0..0x3000], 0);

    pml4[0] = PDPT_ADDR | 0x3;
    pdpt[0] = PD_ADDR | 0x3;
    var i: u64 = 0;
    while (i < 512) : (i += 1) {
        pd[i] = (i * 0x200000) | 0x83;
    }

    // ---- 256-entry IDT, every gate pointing at the halt stub -------------
    const idt: [*]u8 = @ptrFromInt(IDT_ADDR);
    @memset(idt[0..4096], 0);
    i = 0;
    while (i < 256) : (i += 1) {
        const gate = idt + i * 16;
        gate[0] = @truncate(HALT_STUB);
        gate[1] = @truncate(HALT_STUB >> 8);
        gate[2] = 0x18; // boot GDT code64 selector (same as legacy layout)
        gate[3] = 0x00;
        gate[4] = 0;
        gate[5] = 0x8E;
        gate[6] = @truncate(HALT_STUB >> 16);
        gate[7] = @truncate(HALT_STUB >> 24);
        gate[8] = @truncate(HALT_STUB >> 32);
        gate[9] = @truncate(HALT_STUB >> 40);
        gate[10] = @truncate(HALT_STUB >> 48);
        gate[11] = @truncate(HALT_STUB >> 56);
        gate[12] = 0;
        gate[13] = 0;
        gate[14] = 0;
        gate[15] = 0;
    }

    // ---- Halt stub: cli; hlt; jmp $ --------------------------------------
    const stub: [*]u8 = @ptrFromInt(HALT_STUB);
    stub[0] = 0xFA; // cli
    stub[1] = 0xF4; // hlt
    stub[2] = 0xEB; // jmp rel8
    stub[3] = 0xFD; // -> hlt

    // ---- Boot GDT: null, code64, data, code64 ----------------------------
    // Selector layout preserved from the legacy bootstrap:
    //   0x08 = code64 (also what gdt_install() installs later)
    //   0x10 = data
    //   0x18 = code64 (irq_init() stamps this before gdt_install runs)
    const gdt: [*]u64 = @ptrFromInt(GDT_ADDR);
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFF; // kernel code64, DPL0
    gdt[2] = 0x00CF92000000FFFF; // kernel data
    gdt[3] = 0x00AF9A000000FFFF; // kernel code64, DPL0 (boot-era selector 0x18)

    // The font buffer at 0x6000 is deliberately left alone: the kernel's
    // GOP text renderer reads its 8x16 glyph table from there.
}

fn jumpToKernel() noreturn {
    asm volatile (
        \\cli
        \\cld
        \\lgdt (%[gdt])
        \\lidt (%[idt])
        \\mov %[cr3], %%cr3
        \\movw $0x10, %%ax
        \\movw %%ax, %%ds
        \\movw %%ax, %%es
        \\movw %%ax, %%fs
        \\movw %%ax, %%gs
        \\movw %%ax, %%ss
        \\movq $0x90000, %%rsp
        \\movq %%rsp, %%rbp
        \\pushq $0x8000
        \\pushq $0x18
        \\pushq $0x100000
        \\lretq
        :
        : [gdt] "r" (&gdtr),
          [idt] "r" (&idtr),
          [cr3] "r" (@as(u64, PML4_ADDR)),
        : .{ .rax = true, .memory = true }
    );
    unreachable;
}
