/* ============================================================================
 *  MOP OS - User-space Driver Manager (Ring-3)
 *  ============================================================================
 *
 *  Discovers PCI hardware, reads the signed driver module image from the
 *  initrd (SYS_OPEN_FILE/SYS_READ_FILE), and invokes SYS_LOAD_MODULE to hand
 *  it to the kernel (Ring-0) for signature verification + load.
 *
 *  Built as a freestanding ELF64 ET_EXEC (linked with user.ld at 0x800000),
 *  packed into initrd, launched via switch_to_user().
 *
 *  All kernel interaction goes through the raw `syscall` instruction.
 * ========================================================================== */
#include "dm.h"

/* --------------------------------------------------------------------------
 *  Raw syscall (System V AMD64): num in RAX, args in RDI/RSI/RDX.
 * -------------------------------------------------------------------------- */
static long dm_syscall(long num, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}

static void dm_print(const char* s)
{
    unsigned len = 0;
    while (s[len]) len++;
    dm_syscall(DM_SYS_WRITE, 1, (long)(uintptr_t)s, (long)len);
}

static void dm_print_hex(uint32_t v)
{
    char buf[9];
    int i;
    for (i = 7; i >= 0; i--) {
        unsigned nib = (v >> (i * 4)) & 0xFu;
        buf[7 - i] = (nib < 10) ? (char)('0' + nib) : (char)('A' + nib - 10);
    }
    buf[8] = 0;
    dm_print(buf);
}

static void dm_print_u32(uint32_t v)
{
    char buf[12];
    int i = 10;
    buf[11] = 0;
    if (v == 0) { dm_print("0"); return; }
    while (v > 0 && i >= 0) {
        buf[i--] = (char)('0' + (v % 10));
        v /= 10;
    }
    dm_print(&buf[i + 1]);
}

/* --------------------------------------------------------------------------
 *  PCI discovery: scan bus 0, all slots, function 0.  Read Vendor/Device ID
 *  at config offset 0x00 via SYS_PCI_READ.
 * ----------------------------------------------------------------------- */
typedef struct {
    uint8_t  bus, slot, func;
    uint16_t vendor, device;
    uint8_t  found;
} pci_entry_t;

static void dm_scan_pci(pci_entry_t* out, uint32_t max_entries)
{
    uint32_t count = 0;
    uint8_t  bus, slot;

    dm_print("[DM] Scanning PCI bus...\r\n");

    for (bus = 0; bus < 1 && count < max_entries; bus++) {
        for (slot = 0; slot < 32 && count < max_entries; slot++) {
            uint32_t id = (uint32_t)dm_syscall(DM_SYS_PCI_READ, bus, slot, 0);
            if (id == 0xFFFFFFFFu) continue;   /* no device at this slot */

            uint16_t vendor = (uint16_t)(id & 0xFFFFu);
            uint16_t device = (uint16_t)(id >> 16);

            out[count].bus   = bus;
            out[count].slot  = slot;
            out[count].func  = 0;
            out[count].vendor = vendor;
            out[count].device = device;
            out[count].found  = 1;
            count++;

            dm_print("[DM]   bus=0x");
            dm_print_hex(bus);
            dm_print(" slot=0x");
            dm_print_hex(slot);
            dm_print(" vendor=0x");
            dm_print_hex(vendor);
            dm_print(" device=0x");
            dm_print_hex(device);
            dm_print("\r\n");
        }
    }
    dm_print("[DM] PCI scan done.\r\n");
}

/* --------------------------------------------------------------------------
 *  Find the Intel Wi-Fi AC 8260 (or any unknown network device) in the scan
 *  results.  Returns index or -1.
 * ----------------------------------------------------------------------- */
static int dm_find_wifi(pci_entry_t* entries, uint32_t count)
{
    uint32_t i;
    for (i = 0; i < count; i++) {
        if (entries[i].vendor == PCI_VENDOR_INTEL &&
            entries[i].device == PCI_DEVICE_IWL8260) {
            dm_print("[DM] Found Intel Wi-Fi AC 8260 (0x8086:0x08B0) at "
                      "bus=");
            dm_print_hex(entries[i].bus);
            dm_print(" slot=");
            dm_print_hex(entries[i].slot);
            dm_print("\r\n");
            return (int)i;
        }
    }
    return -1;
}

/* --------------------------------------------------------------------------
 *  Module acquisition: read a SIGNED module image out of the initrd.
 *  Ring-3 has no direct VFS access, so this goes through the SYS_OPEN_FILE /
 *  SYS_READ_FILE / SYS_CLOSE_FILE syscalls.  The file is sign_tool.py's
 *  fixed layout [16-byte size header|ELF|64-byte LKMS block] and is consumed
 *  VERBATIM - the kernel parses the header itself.
 * ----------------------------------------------------------------------- */
static uint32_t dm_read_module(const char* path, uint8_t* buf, uint32_t cap)
{
    long      fd;
    uint32_t  len = 0;

    fd = dm_syscall(DM_SYS_OPEN_FILE, (long)(uintptr_t)path, 0, 0);
    if (fd < 0) {
        dm_print("[DM] cannot open ");
        dm_print(path);
        dm_print("\r\n");
        return 0;
    }
    for (;;) {
        long r = dm_syscall(DM_SYS_READ_FILE, fd,
                            (long)(uintptr_t)(buf + len),
                            (long)(cap - len));
        if (r <= 0) break;                 /* EOF (0) or error (-1) */
        len += (uint32_t)r;
        if (len >= cap) break;             /* buffer full */
    }
    dm_syscall(DM_SYS_CLOSE_FILE, fd, 0, 0);
    return len;
}

/* --------------------------------------------------------------------------
 *  main : driver manager entry point.
 * -------------------------------------------------------------------------- */
void main(void)
{
    pci_entry_t entries[16];
    int         wifi_idx;
    static uint8_t module_buf[64 * 1024]; /* SIGNED image; static because the
                                            * user stack is ONE 4 KiB page */
    uint32_t    module_len = 0;

    dm_print("===== MOP OS Driver Manager (Ring-3) =====\r\n");

    /* 1) Discover PCI hardware. */
    dm_scan_pci(entries, 16);

    /* 2) Look for the Intel AC 8260 (QEMU has none) - the acquisition source
     *    is now the initrd, so the scan result is informational only. */
    wifi_idx = dm_find_wifi(entries, 16);
    if (wifi_idx < 0)
        dm_print("[DM] No iwl8260 - requesting bundled '/hello.ko.signed'.\r\n");

    /* 3) Read the SIGNED module image from the initrd:
     *    [16-byte size header | ELF | 64-byte LKMS signature block]. */
    module_len = dm_read_module("/hello.ko.signed", module_buf,
                                (uint32_t)sizeof(module_buf));
    dm_print("[DM] read /hello.ko.signed: ");
    dm_print_u32(module_len);
    dm_print(" bytes\r\n");
    if (module_len < DM_HDR_SIZE) {
        dm_print("[DM] module image too small - aborting\r\n");
        dm_syscall(DM_SYS_EXIT, 2, 0, 0);
        for (;;) __asm__ volatile ("hlt");
    }

    /* 4) Hand the module to the kernel via SYS_LOAD_MODULE - the file is sent
     *    VERBATIM (it already carries sign_tool.py's [16-byte size header |
     *    ELF | 64-byte LKMS block]); the kernel parses elf_size from bytes
     *    [0..7] and sig_size=64 from bytes [8..15] itself, exactly like the
     *    old LKM_TEST_LOAD harness did. */
    {
        uint64_t sig_size = 0;
        uint32_t i;
        for (i = 0; i < 8; i++)
            sig_size |= (uint64_t)module_buf[8 + i] << (8u * i);

        dm_print("[DM] requesting load of '/hello.ko.signed' (");
        dm_print_u32(module_len);
        dm_print(" bytes, sig_size=");
        dm_print_u32((uint32_t)sig_size);
        dm_print(")\r\n");

        long rc = dm_syscall(DM_SYS_LOAD_MODULE,
                             (long)(uintptr_t)module_buf,
                             (long)module_len,
                             0); /* flags = 0 (signature required) */

        if (rc == 0) {
            dm_print("[DM] Module loaded into kernel successfully!\r\n");
        } else {
            dm_print("[DM] SYS_LOAD_MODULE failed: ");
            dm_print_u32((uint32_t)(-rc));
            dm_print("\r\n");
        }
    }

    dm_print("[DM] Driver Manager finished.\r\n");
    dm_syscall(DM_SYS_EXIT, 0, 0, 0);
    for (;;) __asm__ volatile ("hlt");
}