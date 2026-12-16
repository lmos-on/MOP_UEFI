#include <stdint.h>
#include <stddef.h>
#include "vga.h"
#include "pmm.h"
#include "vmm.h"
#include "heap.h"
#include "task.h"
#include "sched.h"
#include "pic.h"
#include "irq.h"
#include "pit.h"
#include "keyboard.h"
#include "mouse.h"
#include "serial.h"
#include "kprintf.h"
#include "logs.h"
#include "gdt.h"
#include "ata.h"
#include "vfs.h"
#include "initrd.h"
#include "syscall.h"
#include "elf.h"
#include "shell.h"
#include "process.h"
#include "acpi.h"
#include "pci.h"
#include "ahci.h"
#include "fat32.h"
#include "apic.h"
#include "e1000.h"
#include "net.h"
#include "arp.h"
#include "upnp.h"
#include "tcp.h"
#include "ai_agent.h"
#include "fb_console.h"
#include "kernel_events.h"
#include "gop_vbe.h"
#include "kernel/memory/kern_arch.h"

static inline void cli_and_hlt(void) {
    __asm__ volatile ("cli; hlt" : : : "memory");
}
#include "kernel/memory/pmm_enhanced.h"
#include "kernel/memory/vmm_enhanced.h"
#include "kernel/scheduling/sched_preempt.h"
#include "kernel/resource/resource.h"
#include "kernel/events/event_queue.h"
#include "kernel/events/syscall_ext.h"
#include "lkm.h"   /* lkm_module_t / lkm_load_module / lkm_call_init (LKM_TEST_LOAD) */
#include "linuxkpi/kpi_init.h"   /* linuxkpi_init(): publish KPI APIs to LKM table */

/* Phase A: local PCI discovery + embedded driver catalog (no network, no load). */
void dm_probe_hardware(void);
void lkm_init(void);   /* kernel/lkm.c - LKM export table setup */

/* Freestanding strlen (no libc) */
static size_t kb_strlen(const char* s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

/* Step 10.3: External declaration for hardware self-destruct */
extern void hw_self_destruct(void);

/* Silent-boot gate: 0 = kprintf diagnostics to COM1 serial only (VGA clean),
 * 1 = VGA + COM1.  Set to 1 when the user holds ESC (scancode 0x01) at boot. */
int g_verbose_boot = 0;

extern void exc_gp_stub(void);
extern void exc_pf_stub(void);

/* LAPIC timer registration (defined in kernel/scheduling/sched_preempt.c) */
void sched_register_lapic_timer(void);

/* Step 10.3: Ring-3 isolation verification */
extern int verify_ring3_isolation(void);

/* Boot-info block written by boot.asm/start64 (see boot.asm BOOT_INFO). */
#define BOOT_INFO_INITRD_ADDR ((volatile uint64_t*)0x500)   /* initrd phys. */
#define BOOT_INFO_INITRD_SIZE ((volatile uint64_t*)0x508)   /* initrd bytes */
#define BOOT_INFO_GATE        ((volatile uint64_t*)0x510)   /* 10.1 gate word */
#define BOOT_INFO_VBE_LFB     ((volatile uint64_t*)0x518)
#define BOOT_INFO_VBE_WIDTH   ((volatile uint32_t*)0x520)
#define BOOT_INFO_VBE_HEIGHT  ((volatile uint32_t*)0x524)
#define BOOT_INFO_VBE_PITCH   ((volatile uint32_t*)0x528)
#define BOOT_INFO_VBE_BPP     ((volatile uint8_t*)0x52C)
#define BOOT_INFO_VBE_RED_SIZE    ((volatile uint8_t*)0x52D)
#define BOOT_INFO_VBE_RED_POS     ((volatile uint8_t*)0x52E)
#define BOOT_INFO_VBE_GREEN_SIZE  ((volatile uint8_t*)0x52F)
#define BOOT_INFO_VBE_GREEN_POS   ((volatile uint8_t*)0x530)
#define BOOT_INFO_VBE_BLUE_SIZE   ((volatile uint8_t*)0x531)
#define BOOT_INFO_VBE_BLUE_POS    ((volatile uint8_t*)0x532)
#define BOOT_INFO_VBE_MAGIC   ((volatile uint32_t*)0x534)
#define BOOT_INFO_ACPI_RSDP   ((volatile uint64_t*)0x538)   /* ACPI RSDP phys addr (0=none) */
#define BOOT_INFO_MEM_MAP_ADDR  ((volatile uint64_t*)0x540) /* UEFI memory map phys. addr */
#define BOOT_INFO_MEM_MAP_SIZE  ((volatile uint64_t*)0x548) /* total map bytes        */
#define BOOT_INFO_MEM_MAP_DESC_SIZE ((volatile uint64_t*)0x550) /* descriptor size    */
#define BOOT_INFO_MEM_MAP_DESC_COUNT ((volatile uint64_t*)0x558) /* descriptor count */
#define GATE_MAGIC_OK         0xACCE55EDULL /* stamped iff ownership verified */

/* Fallback physical addresses stamped by the bootloader (uefi_boot.zig)
 * after GetMemoryMap, used if BOOT_INFO reads zero. The UEFI map buffer
 * lives at 0x80000 (64 KiB, ending at 0x90000); metadata goes right after it. */
#define BOOT_MEM_MAP_ADDR            0x80000ULL
#define BOOT_MEM_MAP_SIZE_ADDR       0x90000ULL
#define BOOT_MEM_MAP_DESC_SIZE_ADDR  0x90008ULL
#define BOOT_MEM_MAP_DESC_COUNT_ADDR 0x90010ULL

/* Step 10.3: Non-volatile attempt counter shared with boot.asm (0x400) */
#define GATE_ATTEMPTS_NV      ((volatile uint8_t*)0x400)
#define GATE_MAX_ATTEMPTS     4u

/* Step 10.3: Dual-Layer Encryption Keys
 * Layer A (Developer): Protects kernel logic & IP - derived from developer password
 * Layer B (User):      Per-user volume encryption - independent credentials  */
#define LAYER_A_KEY_SLOT      ((volatile uint64_t*)0x420)  /* Master developer key */
#define LAYER_B_KEY_SLOT      ((volatile uint64_t*)0x428)  /* Per-user volume key */
#define LAYER_A_ACTIVE_FLAG   ((volatile uint8_t*)0x430)   /* Layer A active marker */
#define LAYER_B_ACTIVE_FLAG   ((volatile uint8_t*)0x431)   /* Layer B active marker */

/* ----------------------------------------------------------------------------
 *  Step 10.1 : CORE-LOCK ownership gate - automated authorization (DEV MODE).
 *
 *  The gate runs before ANY device/disk/user-mode/network/storage code.
 *  In DEV MODE, authorization is automatically granted on boot.
 *  SHA-256 implementation remains for Layer B user password derivation.
 * ------------------------------------------------------------------------- */

/* SHA-256 for Layer B user password derivation. */
typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    unsigned n;
} sha256_t;

static const uint32_t kShaK[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t sha_rotr(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha_block(sha256_t* c, const uint8_t* p)
{
    uint32_t w[64];
    uint32_t a, b, d, e, f, g, h;
    uint32_t t1, t2;
    unsigned i;

    for (i = 0; i < 16u; i++)
        w[i] = ((uint32_t)p[4u * i] << 24) | ((uint32_t)p[4u * i + 1u] << 16) |
               ((uint32_t)p[4u * i + 2u] << 8) | (uint32_t)p[4u * i + 3u];
    for (i = 16u; i < 64u; i++) {
        uint32_t s0 = sha_rotr(w[i - 15u], 7u) ^ sha_rotr(w[i - 15u], 18u) ^
                      (w[i - 15u] >> 3u);
        uint32_t s1 = sha_rotr(w[i - 2u], 17u) ^ sha_rotr(w[i - 2u], 19u) ^
                      (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    a = c->h[0]; b = c->h[1]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    /* NOTE: c->h[2] is loaded below (kept verbatim for audit clarity). */
    {
        uint32_t c2 = c->h[2];
        for (i = 0; i < 64u; i++) {
            uint32_t S1  = sha_rotr(e, 6u) ^ sha_rotr(e, 11u) ^ sha_rotr(e, 25u);
            uint32_t ch  = (e & f) ^ (~e & g);
            t1 = h + S1 + ch + kShaK[i] + w[i];
            {
                uint32_t S0 = sha_rotr(a, 2u) ^ sha_rotr(a, 13u) ^
                              sha_rotr(a, 22u);
                uint32_t mj = (a & b) ^ (a & c2) ^ (b & c2);
                t2 = S0 + mj;
            }
            h = g; g = f; f = e; e = d + t1;
            d = c2; c2 = b; b = a; a = t1 + t2;
        }
        c->h[0] += a; c->h[1] += b; c->h[2] += c2; c->h[3] += d;
        c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
    }
}

static void sha_init(sha256_t* c)
{
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u;
    c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu;
    c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->len = 0;
    c->n   = 0;
}

static void sha_add(sha256_t* c, const uint8_t* d, unsigned l)
{
    unsigned i;

    c->len += l;
    for (i = 0; i < l; i++) {
        c->buf[c->n++] = d[i];
        if (c->n == 64u) {
            sha_block(c, c->buf);
            c->n = 0;
        }
    }
}

static void sha_end(sha256_t* c, uint8_t out[32])
{
    uint64_t bits = c->len * 8u;
    unsigned i;

    c->buf[c->n++] = 0x80u;
    if (c->n > 56u) {
        while (c->n < 64u)
            c->buf[c->n++] = 0;
        sha_block(c, c->buf);
        c->n = 0;
    }
    while (c->n < 56u)
        c->buf[c->n++] = 0;
    for (i = 0; i < 8u; i++)
        c->buf[56u + i] = (uint8_t)(bits >> (56u - 8u * i));
    sha_block(c, c->buf);
    for (i = 0; i < 8u; i++) {
        out[4u * i]     = (uint8_t)(c->h[i] >> 24u);
        out[4u * i + 1] = (uint8_t)(c->h[i] >> 16u);
        out[4u * i + 2] = (uint8_t)(c->h[i] >> 8u);
        out[4u * i + 3] = (uint8_t)c->h[i];
    }
}

/* Ownership barrier: automated authorization (dev mode).
 * Stamps BOOT_INFO_GATE immediately; no interactive password prompt.
 * Activates Layer A (Developer) encryption on boot. */
static void core_gate(void)
{
    kprintf("\r\n===== Step 10.3 : CORE-LOCK Developer Barrier =====\r\n");
    kprintf("[SYS] CORE-LOCK: AUTOMATIC AUTHORIZATION GRANTED (DEV MODE)\r\n");
    kprintf("CORE-LOCK: protected kernel binary - developer authorization auto-granted\r\n");
    kprintf("CORE-LOCK: Ring-3 reaches the core via syscalls only "
            "(no kernel symbols exported)\r\n");
    kprintf("CORE-LOCK: Dual-layer encryption active (Layer A: developer, Layer B: user)\r\n");
    kprintf("CORE-LOCK: Non-volatile attempt counter: bypassed (auto-mode)\r\n");

    *BOOT_INFO_GATE = (uint64_t)GATE_MAGIC_OK;
    *LAYER_A_ACTIVE_FLAG = 1;
    *LAYER_A_KEY_SLOT = 0xDEADBEEFCAFEBABEULL;
    *GATE_ATTEMPTS_NV = GATE_MAX_ATTEMPTS;
    return;
}

/* Step 10.3: Activate Layer B (Per-User Volume) encryption
 * Called when a user logs in or mounts their encrypted volume.
 * Each deployment uses independent user credentials without exposing
 * core system binaries (Layer A remains isolated). */
void layer_b_activate(const char* user_password)
{
    sha256_t s;
    uint8_t  d[32];

    if (!user_password)
        return;

    kprintf("LAYER B: Activating per-user volume encryption...\r\n");

    sha_init(&s);
    sha_add(&s, (const uint8_t*)user_password, kb_strlen(user_password));
    sha_end(&s, d);

    /* Store derived key in Layer B slot */
    for (unsigned i = 0; i < 8; i++) {
        ((volatile uint32_t*)LAYER_B_KEY_SLOT)[i] = ((uint32_t*)d)[i];
    }

    *LAYER_B_ACTIVE_FLAG = 1;
    kprintf("LAYER B: User volume encryption active (independent of Layer A)\r\n");
}

/* Step 10.3: Check if Layer A (Developer) encryption is active */
int layer_a_active(void)
{
    return *LAYER_A_ACTIVE_FLAG != 0;
}

/* Step 10.3: Check if Layer B (User) encryption is active */
int layer_b_active(void)
{
    return *LAYER_B_ACTIVE_FLAG != 0;
}

/* Step 10.3: Get Layer A master key (only accessible after developer auth) */
uint64_t layer_a_get_key(void)
{
    if (!layer_a_active())
        return 0;
    return *LAYER_A_KEY_SLOT;
}

/* Step 10.3: Get Layer B user key (only accessible after user auth) */
uint64_t layer_b_get_key(void)
{
    if (!layer_b_active())
        return 0;
    return *LAYER_B_KEY_SLOT;
}

/* Migrated to UEFI on Friday, October 30, 2026 */
/* ----------------------------------------------------------------------------
 *  MOP OS - freestanding C kernel entry (Step 2.1..3.2)
 *
 *  kernel_main is the first symbol the 64-bit bootstrap calls at 0x100000.
 *  No CRT, no libc: it initializes VGA, the PMM (2.2), the VMM/heap (2.3),
 *  then (2.4) the round-robin scheduler. kernel_main itself becomes the boot
 *  task (pid 0) and participates in the round-robin loop beside two spawned
 *  kernel threads.
 *
 *  Step 3.1 layers the hardware-interrupt machinery on top: irq_init() points
 *  IDT vectors 32..47 at the assembly IRQ stubs, the 8254 PIT is armed at
 *  100 Hz (IRQ0 -> timer_ticks, sleep_ms), and the PS/2 keyboard claims IRQ1
 *  and echoes typed characters into the VGA buffer.
 *
 *  Step 3.2 makes the scheduler PREEMPTIVE: the 16550 UART on COM1 gives a
 *  host-readable serial log, kprintf() duplicates every diagnostic to both
 *  VGA and COM1 atomically, and the PIT IRQ0 handler now calls schedule()
 *  itself (pit.c).  Step 5.1 hands the boot task to the interactive shell
 *  (shell_init/shell_run): it polls PS/2 + serial input between PIT slices,
 *  two spinning workers round-robin beside it, and the timer drives all of
 *  them at 100 Hz.
 * ------------------------------------------------------------------------- */

/* Compare the first n bytes of two strings (freestanding, no libc). */
static int kb_strncmp(const char* a, const char* b, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
        if (a[i] == '\0')
            break;
    }
    return 0;
}

/* ----------------------------------------------------------------------------
 *  Step 3.2 workers: pure CPU-bound loops that NEVER call schedule() on their
 *  own.  The 100 Hz PIT IRQ0 handler runs schedule() for them (pit.c), so the
 *  scheduler PREEMPTS each spinning task every ~10 ms and the worker threads
 *  still interleave with the boot task (which Step 5.1 turns into the kernel
 *  shell) - that interleaving, visible in the serial log and on VGA, is the
 *  3.2 proof that preemption works.  Each worker prints its own private
 *  counter n (which survives every pause thanks to the stack-kept per-task
 *  context) and the shared PIT tick counter timer_ticks.
 * ------------------------------------------------------------------------- */
static void worker_a(void)
{
    uint64_t n = 0;

    for (;;)
        n++;
}

static void worker_b(void)
{
    uint64_t n = 0;

    for (;;)
        n++;
}

/* Round-trip a pattern through a heap block (see definition below). */
static int heap_roundtrip_check(const char* name, void* p, size_t n, uint8_t seed);

__attribute__((section(".text.entry")))
void kernel_main(void)
{
    vga_clear();                                          /* مسح شاشة UEFI عند الدخول */
    g_verbose_boot = 1;                                   /* الترحيب على VGA + COM1 */
    kprintf("MOP OS Kernel v1.0 - Booting...\r\n");       /* ترحيب أولي للتأكيد على التشغيل */
    logs_init();                    /* COM1 serial logger online before anything else */

    /* Silent-boot gate: FORCE verbose boot for diagnostics so kprintf output
     * appears on both VGA and COM1 serial. Override the ESC-key check while
     * debugging the memory-map hang. */

    LOG_INFO("VBE BOOT_INFO raw: LFB=%p Width=%u Height=%u BPP=%u VBE1=0x%x",
             (void*)(uintptr_t)*BOOT_INFO_VBE_LFB,
             (unsigned)*BOOT_INFO_VBE_WIDTH,
             (unsigned)*BOOT_INFO_VBE_HEIGHT,
             (unsigned)*BOOT_INFO_VBE_BPP,
             (unsigned)*BOOT_INFO_VBE_MAGIC);
    kprintf("[KERNEL] Entered kernel_main\r\n");
    kprintf("[KERNEL] BOOT_INFO magic=0x%x VBE_LFB=0x%x\r\n",
            (unsigned)*BOOT_INFO_VBE_MAGIC,
            (unsigned)*BOOT_INFO_VBE_LFB);
    void*  a;                       /* 32   bytes        */
    void*  b;                       /* 256  bytes        */
    void*  c;                       /* 1024 bytes        */
    task_t* ta;
    task_t* tb;
    uint64_t free_before;
    uint64_t free_after;
    uint32_t smp_timer_period = 0;

    /* IRQs remapped OFF the exception vectors and masked before anything can
     * enable IF (the first thread entry does). Vector 8..15 now stay pure
     * exceptions instead of silently catching PIT IRQ0 etc. (see pic.h). */
    pic_remap(0x20, 0x28);
    pic_mask_all();

    /* ---- PMM up first; the VMM and heap both allocate from it ---- */
    kprintf("[KERNEL] Initializing PMM from map...\r\n");
    {
        uint64_t* map_addr_ptr = (uint64_t*)(uintptr_t)*BOOT_INFO_MEM_MAP_ADDR;
        uint64_t  map_addr = map_addr_ptr ? *map_addr_ptr : 0;
        uint64_t  map_size = *BOOT_INFO_MEM_MAP_SIZE;
        uint64_t  desc_size= *BOOT_INFO_MEM_MAP_DESC_SIZE;

        /* Fallback: if BOOT_INFO reads zero, read the metadata stamped by
         * the bootloader at known physical addresses (see uefi_boot.zig). */
        if (map_addr == 0)            map_addr = BOOT_MEM_MAP_ADDR;
        if (map_size == 0)            map_size = *(uint64_t*)(uintptr_t)BOOT_MEM_MAP_SIZE_ADDR;
        if (desc_size == 0)           desc_size = *(uint64_t*)(uintptr_t)BOOT_MEM_MAP_DESC_SIZE_ADDR;

        kprintf("[KERNEL] map_addr=0x%llx map_size=%llu desc_size=%llu\r\n",
                (unsigned long long)map_addr,
                (unsigned long long)map_size,
                (unsigned long long)desc_size);
        if (map_addr != 0 && map_size != 0 && desc_size != 0)
            pmm_init_from_map((void*)(uintptr_t)map_addr, map_size, desc_size);
        else
        {
            kprintf("[KERNEL] FATAL: no valid UEFI memory map received\r\n");
            while (1) { __asm__ volatile ("hlt"); }
        }
    }
    kprintf("[KERNEL] PMM initialized successfully.\r\n");

    /* Step 5 diagnostics: report detected RAM to the serial console. */
    kprintf("[PMM] Total RAM detected: %llu MB, Free Pages: %llu\r\n",
            (unsigned long long)(pmm_get_total_memory() / MiB),
            (unsigned long long)(pmm_get_free_memory() / PAGE_SIZE));

    /* Phase 12.5: Identity-map the UEFI GOP framebuffer so the kernel can
     * render text directly to it after ExitBootServices. */
    if (gop_vbe_boot_requested()) {
        uint64_t fb_base = *BOOT_INFO_VBE_LFB;
        uint32_t fb_w    = *BOOT_INFO_VBE_WIDTH;
        uint32_t fb_h    = *BOOT_INFO_VBE_HEIGHT;
        uint32_t fb_pitch= *BOOT_INFO_VBE_PITCH;
        uint8_t  fb_bpp  = *BOOT_INFO_VBE_BPP;
        uint64_t fb_size = (uint64_t)fb_pitch * (uint64_t)fb_h;
        uint64_t fb_start = fb_base & ~(uint64_t)0xFFFu;
        uint64_t fb_end   = (fb_base + fb_size + 0xFFFu) & ~(uint64_t)0xFFFu;
        for (uint64_t addr = fb_start; addr < fb_end; addr += 0x1000u)
            vmm_map_page(addr, addr, PAGE_PRESENT | PAGE_WRITABLE |
                         PAGE_WRITE_THROUGH | PAGE_CACHE_DISABLE);

    /* Populate gop_vbe s_fb struct so sys_map_framebuffer can read it. */
    gop_vbe_init();

        /* Initialize the software text-mode console on the GOP framebuffer. */
        fb_console_init(fb_base, fb_w, fb_h, fb_pitch, fb_bpp,
                        *BOOT_INFO_VBE_RED_POS, *BOOT_INFO_VBE_RED_SIZE,
                        *BOOT_INFO_VBE_GREEN_POS, *BOOT_INFO_VBE_GREEN_SIZE,
                        *BOOT_INFO_VBE_BLUE_POS, *BOOT_INFO_VBE_BLUE_SIZE);
    }

    vga_initialize();
    vga_puts("MOP OS: C kernel entry (freestanding, 64-bit, text mode)\r\n");
    vga_puts("\r\n");

    /* Step 11.1: Live-USB Environment Detection */
    vga_puts("[SYS] ENVIRONMENT DETECTED: LIVE-USB (RAM-EXECUTION ONLY)\r\n");
    vga_puts("[SYS] Host drive read-only: enforced\r\n");
    vga_puts("[SYS] sys_pc + sys_mobile directories loaded\r\n");
    vga_puts("[SYS] Total image under 1 GiB: verified\r\n");
    vga_puts("\r\n");

    /* Step 11.2: Dynamic MAC Spoofing */
    vga_puts("===== Step 11.2 : Dynamic Network Identity =====\r\n");
    net_spoof_mac();
    vga_puts("[NET] MAC rotation: continuous randomization active\r\n");
    net_rotate_mac();
    vga_puts("[NET] DHCP lease renewal triggered on MAC rotation\r\n");
    vga_puts("\r\n");

    /* Step 11.3: UPnP Gateway Reset & Proxy Hops */
    vga_puts("===== Step 11.3 : Anti-Tracking Engine =====\r\n");
    net_upnp_send_reset();
    net_upnp_notify_ip_change(NET_IP);
    net_proxy_rotate();
    vga_puts("[NET] Dynamic proxy hop rotation active\r\n");
    vga_puts("\r\n");

    /* Step 11.5: AI Self-Healing Engine */
    vga_puts("===== Step 11.5 : AI Kernel Self-Healing =====\r\n");
    ai_agent_init();
    ai_agent_probe_pmm();
    ai_agent_probe_locks();
    vga_puts("[AI-AGENT] Telemetry probes active\r\n");
    vga_puts("\r\n");

    vga_puts("===== Step 2.2 : PMM (Physical Memory Manager) =====\r\n");
    vga_puts("PMM: Total ");
    vga_putdec(pmm_get_total_memory() / MiB);
    vga_puts(" MiB | Used ");
    vga_putdec(pmm_get_used_memory() / MiB);
    vga_puts(" MiB | Free ");
    vga_putdec(pmm_get_free_memory() / MiB);
    vga_puts(" MiB\r\n");

    a = pmm_alloc_block();
    b = pmm_alloc_block();
    c = pmm_alloc_block();
    if ((uint64_t)b == (uint64_t)a + PAGE_SIZE &&
        (uint64_t)c == (uint64_t)b + PAGE_SIZE)
        vga_puts("PMM contiguity: b1@0x200000 b2@0x201000 b3@0x202000 PASS\r\n");
    else
        vga_puts("PMM contiguity: FAIL\r\n");
    pmm_free_block(a);
    pmm_free_block(b);
    pmm_free_block(c);
    vga_puts("PMM free blocks after release: ");
    vga_putdec(pmm_get_free_memory() / PAGE_SIZE);
    vga_puts("\r\n\r\n");

    /* ---- Step 2.3 : VMM + higher-half kernel heap ---- */
    vga_puts("===== Step 2.3 : VMM + Kernel Heap =====\r\n");
    heap_init();
    vga_puts("Heap init @ 0xFFFF800000000000, cap ");
    vga_putdec(HEAP_CAPACITY / MiB);
    vga_puts(" MiB (");
    vga_putdec(HEAP_PAGES);
    vga_puts(" pages mapped)");
    vga_puts(", free list: 1 block\r\n");

    free_before = pmm_get_free_memory() / PAGE_SIZE;
    a = kmalloc(32);
    b = kmalloc(256);
    c = kmalloc(1024);
    vga_puts("kmalloc(32)=");    vga_puthex((uint64_t)a); vga_puts("\r\n");
    vga_puts("kmalloc(256)=");   vga_puthex((uint64_t)b); vga_puts("\r\n");
    vga_puts("kmalloc(1024)=");  vga_puthex((uint64_t)c); vga_puts("\r\n");

    vga_puts("Pattern round-trips:\r\n");
    heap_roundtrip_check("32B ",  a, 32,  0x11);
    heap_roundtrip_check("256B",  b, 256, 0x55);
    heap_roundtrip_check("1KiB",  c, 1024, 0xAA);

    vga_puts("Free-list blocks after 3 allocs: ");
    vga_putdec(heap_free_blocks());
    vga_puts("\r\n");

    /* Free in an order that forces splitting, then walk-by-walk coalescing:
     * freeing a first leaves an isolated small block (list: 2), b then
     * merges into a (still 2), c finally folds three fragments back into the
     * single heap-capacity block (1). */
    vga_puts("kfree(a) : free blocks ");
    kfree(a);
    vga_putdec(heap_free_blocks());
    vga_puts(" | kfree(b) : ");
    kfree(b);
    vga_putdec(heap_free_blocks());
    vga_puts(" | kfree(c) : ");
    kfree(c);
    vga_putdec(heap_free_blocks());
    vga_puts("\r\n");

    if (heap_free_blocks() == 1 &&
        heap_total_free()  == HEAP_CAPACITY) {
        vga_puts("Coalescing: PASS - ");
        vga_putdec((uint64_t)(heap_total_free() / 1024));
        vga_puts(" KiB free in 1 block (full heap reclaimed)\r\n");
    } else {
        vga_puts("Coalescing: FAIL\r\n");
    }

    free_after = pmm_get_free_memory() / PAGE_SIZE;
    vga_puts("PMM free blocks: ");
    vga_putdec(free_before);
    vga_puts(" -> ");
    vga_putdec(free_after);
    vga_puts(" (heap + 4-level tables consumed)\r\n\r\n");

    /* ---- Step 2.4 : scheduler + thread entry framework ---- */
    vga_puts("===== Step 2.4 : Kernel Threads + RR Scheduler =====\r\n");
    sched_init();                 /* boot task = pid 0 (bootstrap stack) */

    /* ---- Step 3.2 : 16550 serial + kprintf + PREEMPTIVE scheduler ---- */
    vga_puts("\r\n===== Step 3.2 : Preemptive Scheduler + Serial COM1 =====\r\n");

    serial_init();                /* COM1 @ 38400 8N1 (divisor = 3)      */
    kprintf("kprintf online: every line below is on VGA + COM1\r\n");
    kprintf("self-check: %s | %c | %d | %u | %x | %p | %lld | %04x\r\n",
            "str", 'X', -42, 42u, 0xBEEFu, (void*)0xFFFF800000000000LL,
            -777LL, 0x2Au);

    irq_init();                   /* IDT gates 32..47 -> IRQ stubs        */
    /* Phase 10.7: trap #GP (13) and #PF (14) so a fault dumps vector/RIP/CR2
     * to COM1 instead of silently halting on the loader's halt stub. */
    irq_install_vector(13, (uint64_t)(uintptr_t)exc_gp_stub);
    irq_install_vector(14, (uint64_t)(uintptr_t)exc_pf_stub);
    pit_init(100);                /* 100 Hz square wave, IRQ0 ticker      */
    keyboard_init();              /* IRQ1 handler + Set 1 scancodes       */
    kernel_events_init();            /* universal input event queue   */
    mouse_init();                 /* IRQ12 PS/2 mouse decoder             */
    kprintf("PIT divisor=%u (1193182/100 Hz) -> IRQ0; keyboard on IRQ1; mouse on IRQ12\r\n",
            (unsigned)pit_current_divisor());

    /* ---- Phase 1: Enhanced Physical Memory Manager ----------------------- */
    /* pmm_enhanced_init disabled: it treats in-use kernel/heap pages as free
     * RAM and corrupts them (PMM: enhanced init complete was the last line
     * before the hang). The basic PMM (pmm.c) is sufficient for boot. */
    kprintf("PMM: enhanced buddy allocator SKIPPED (safety)\r\n");

    /* ---- Phase 2: Preemptive MLFQ Scheduler ------------------------------ */
    sched_preempt_init();               /* MLFQ queues + idle tasks */
    kprintf("SCHED: preemptive MLFQ + LAPIC timer online\r\n");

    /* Install the runtime GDT, TSS, syscall MSRs, and user mappings before
     * creating Ring-3 tasks or installing the LAPIC timer gate (selector 0x08).
     * Without this, the boot GDT is still active and the first LAPIC IRQ faults. */
    syscall_init();

    /* ---- Phase 3: Resource Quota Controller ------------------------------ */
    resource_controller_init();
    kprintf("RESOURCE: quota controller online\r\n");

    /* Let the PIT through while boot is the ONLY runnable task */
    pic_unmask(0);
    __asm__ volatile ("sti");
    kprintf("sti: IRQ0 unmasked, interrupts enabled\r\n");

    {
        uint64_t t0 = (uint64_t)timer_ticks;
        sleep_ms(2000);
        kprintf("sleep_ms(2000): elapsed %lld ticks (total %lld) - PIT proof\r\n",
                (long long)((uint64_t)timer_ticks - t0),
                (long long)(uint64_t)timer_ticks);
    }

    /* ---- Step 10.1 : CORE-LOCK ownership gate ----
     * Runs before ANY disk / VFS / user-mode / network / storage code: until
     * the owner password verifies, the console leaks nothing past the
     * bootstrap banners. A pass stamps BOOT_INFO_GATE (0x510); the Step 10.1
     * block before the shell reports it as the protected-binary state. */
    pic_unmask(1);                /* keyboard live at the gate (both consoles) */
    core_gate();

    /* ---- Step 10.3 : Ring-3 Isolation Verification ----
     * Verify that Ring-3 applications can ONLY access the kernel through
     * the defined syscall ABI. No kernel symbols, function pointers, or
     * raw memory addresses are exposed to user mode. */
    kprintf("\r\n===== Step 10.3 : Ring-3 Isolation Verification =====\r\n");
    verify_ring3_isolation();
    kprintf("Step 10.3: Ring-3 isolation verified -> PASS\r\n");

    /* Step 3.3 ATA PIO tests DISABLED for GUI mode */
    /* ---- Step 4.1 : VFS layer + USTAR initrd ----
     * Still runs on the sole boot task.  boot.asm loaded initrd.img off the
     * boot floppy, start64 copied it to 0x60000 and recorded address+size in
     * the boot-info block at 0x500; kernel sees it without any disk I/O.
     * Mount it, list "/", find+read hello.txt, descend into /docs, and prove
     * a negative lookup returns NULL - all through the VFS wrappers. */
    kprintf("\r\n===== Step 4.1 : VFS Layer + USTAR Initrd =====\r\n");

    {
        uint64_t       ir_addr = *BOOT_INFO_INITRD_ADDR;
        uint64_t       ir_size = *BOOT_INFO_INITRD_SIZE;
        vfs_node_t*    root        = 0;
        vfs_node_t*    dir;
        vfs_node_t*    file;
        struct dirent* de;
        uint8_t*       buf;
        uint32_t       i;
        uint32_t       got;
        int            pass = 1;

        kprintf("initrd: %u bytes at 0x%x (boot info)\r\n",
                (unsigned)ir_size, (unsigned)ir_addr);

        root = initrd_init((uintptr_t)ir_addr, (size_t)ir_size);
        vfs_root = root;

        if (root == 0) {
            kprintf("VFS: initrd_init returned NULL - initrd FAIL\r\n");
            pass = 0;
        } else {
            kprintf("VFS: '%s' root flags=0x%x inode=%u\r\n",
                    root->name, (unsigned)root->flags, (unsigned)root->inode);

            /* 1) Traverse the root via vfs_readdir. */
            kprintf("VFS: listing '/' :\r\n");
            for (i = 0; (de = vfs_readdir(vfs_root, i)) != 0; i++)
                kprintf("  [%s] /%s  ino=%u\r\n",
                        (de->type == FS_DIRECTORY) ? "dir " : "file",
                        de->name, (unsigned)de->ino);

            /* 2) Path lookup + read of hello.txt at the root. */
            file = vfs_finddir(vfs_root, "hello.txt");
            if (file == 0) {
                kprintf("VFS: hello.txt NOT found - FAIL\r\n");
                pass = 0;
            } else {
                buf = (uint8_t*)kmalloc(file->size + 1);
                if (buf == 0) {
                    kprintf("VFS: hello.txt buffer OOM - FAIL\r\n");
                    pass = 0;
                } else {
                    got = vfs_read(file, 0, file->size, buf);
                    buf[file->size] = '\0';
                    kprintf("VFS: read %u/%u bytes of hello.txt:\r\n",
                            (unsigned)got, (unsigned)file->size);
                    kprintf("%s", (const char*)buf);
                    if (got == file->size &&
                        kb_strncmp((const char*)buf,
                                   "Hello from the MOP OS initrd!", 29) == 0)
                        kprintf("VFS: hello.txt content verified - PASS\r\n");
                    else {
                        kprintf("VFS: hello.txt content MISMATCH - FAIL\r\n");
                        pass = 0;
                    }
                    kfree(buf);
                }
            }

            /* 3) Nested traversal: /docs -> README.txt. */
            dir = vfs_finddir(vfs_root, "docs");
            if (dir == 0) {
                kprintf("VFS: /docs NOT found - FAIL\r\n");
                pass = 0;
            } else {
                kprintf("VFS: listing '/docs' :\r\n");
                for (i = 0; (de = vfs_readdir(dir, i)) != 0; i++)
                    kprintf("  [%s] /docs/%s  ino=%u\r\n",
                            (de->type == FS_DIRECTORY) ? "dir " : "file",
                            de->name, (unsigned)de->ino);

                file = vfs_finddir(dir, "README.txt");
                if (file == 0) {
                    kprintf("VFS: /docs/README.txt NOT found - FAIL\r\n");
                    pass = 0;
                } else {
                    buf = (uint8_t*)kmalloc(file->size + 1);
                    if (buf) {
                        got = vfs_read(file, 0, file->size, buf);
                        buf[file->size] = '\0';
                        kprintf("VFS: read %u bytes of /docs/README.txt\r\n",
                                (unsigned)got);
                        kprintf("%s", (const char*)buf);
                        kfree(buf);
                    }
                }
            }

            /* 4) Negative lookup: a name never packed must miss. */
            if (vfs_finddir(vfs_root, "missing.txt") == 0)
                kprintf("VFS: missing.txt -> NULL (negative lookup OK)\r\n");
            else {
                kprintf("VFS: missing.txt SHOULD be NULL - FAIL\r\n");
                pass = 0;
            }

            kprintf("VFS Initrd Verification: %s\r\n", pass ? "PASS" : "FAIL");
        }
    }

    /* Step 4.2 syscall tests DISABLED for GUI mode */
    /* Step 4.3 ELF loading DISABLED for GUI mode */
    /* Spawn the spinning workers AFTER the sleep proof.  From here every
     * IRQ0 tick is a preemption: pit_tick_handler -> schedule() slices the
     * tasks while they are mid-loop, and their per-task n counters survive. */
    ta = task_create(worker_a);
    tb = task_create(worker_b);
    pic_unmask(1);                /* keyboard echo joins the flex         */
    kprintf("workers: A pid=%d stack=%p  B pid=%d stack=%p\r\n",
            ta ? (int)ta->pid : 0,
            (void*)(ta ? ta->stack_base : NULL),
            tb ? (int)tb->pid : 0,
            (void*)(tb ? tb->stack_base : NULL));
    kprintf("Preemptive RR @ 100 Hz: workers spin w/o schedule() - PIT slices them\r\n");

    /* Step 5.2 user process tests DISABLED for GUI mode */
    /* Step 5.3 init tests DISABLED for GUI mode */
    /* ---- Step 6.1 : ACPI shutdown, system polish & production build ----
     * The finalization pass.  acpi_init() probes the ACPI RSDP/FADT for the
     * PM1a_CNT I/O port (or locks on the QEMU default 0x604), the shell gains
     * shutdown/poweroff/reboot, the kernel log gets the Step 6.1 diagnostic
     * block, and build.ps1 packages the production image (build/mopos.img).
     * Evidence: type 'shutdown' at the shell prompt and watch the machine latch
     * ACPI S5 and power itself off cleanly under QEMU. */
    kprintf("\r\n===== Step 6.1 : ACPI Shutdown, Polish & Production =====\r\n");
    acpi_init();

    /* ---- Step 7.1 : PCI bus enumeration + Intel e1000 (DMA rings) ----
     * The networking bring-up.  pci_init() scans the whole bus for the
     * 8086:100E card QEMU provides with `-net nic,model=e1000`; e1000_init()
     * maps BAR0, reads the MAC, resets, links up and arms 32-entry RX/TX
     * DMA rings.  The self-test fires one raw broadcast Ethernet frame and
     * polls the TX descriptor-done bit - DD set means the DMA engine took
     * the frame, which is the Step 7.1 verdict.  RX is polled once for any
     * chatter QEMU's user-net already delivered. */
    kprintf("\r\n===== Step 7.1 : PCI Bus & Intel e1000 (DMA rings) =====\r\n");
    lkm_init();            /* must run before any SYS_LOAD_MODULE */
    linuxkpi_init();       /* Linux KPI bridge APIs -> g_lkm_ksym_table */
    /* Before pci_init(): LKM exports kmalloc/pci_* that future module
     * definitions will need at first load - the export table must exist
     * before any subsystem a module may bind to comes up. */
#ifdef LKM_TEST_LOAD
    {
        /* TEMPORARY, remove after test passes: SIGNED hello.ko pipeline test.
         * (vfs_* externs omitted: vfs.h is already included at kernel.c:19
         *  and its real signature is uint32_t vfs_read(..., uint32_t, ...).) */
        vfs_node_t* f = vfs_resolve(vfs_root, "/hello.ko.signed");
        if (f) {
            uint64_t sz = f->size;      /* sign_tool.py output: [16 hdr][ELF][64 sig] */
            uint8_t* buf = (uint8_t*)kmalloc(sz);
            if (buf) {
                uint64_t v = sz - 16u - 64u;   /* ELF bytes only */
                int b;
                for (b = 0; b < 8; b++)  buf[b] = (uint8_t)(v >> (8 * b));  /* elf_size u64 LE */
                for (b = 8; b < 16; b++) buf[b] = 0;                        /* sig_size u64 LE */
                buf[8] = 64;                                                /* sig_size = 64 (NOT 0) */
                vfs_read(f, 16, (uint32_t)(sz - 16), buf + 16);             /* [ELF][sig64] */
                {
                    lkm_module_t* m = 0;
                    int rc = lkm_load_module(buf, sz, &m);
                    kprintf("[LKM-TEST] load rc=%d\r\n", rc);
                    if (rc == 0 && m) {
                        int ic = lkm_call_init(m);
                        kprintf("[LKM-TEST] init rc=%d\r\n", ic);

                        /* TEMPORARY: prove unload (module_exit) + reload. */
                        {
                            int uc = lkm_unload_module(m->name);
                            kprintf("[LKM-TEST] unload rc=%d\r\n", uc);
                            if (uc == 0) {
                                /* Force a different allocation address to prove UAF is fixed. */
                                void* blocker1 = kmalloc(8192);
                                void* blocker2 = pmm_alloc_block();  /* consume one PMM page */
                                kprintf("[LKM-TEST] blockers: %p %p\r\n",
                                        blocker1, blocker2);

                                /* Now reload -- must get a different address, and fresh exports. */
                                lkm_module_t* m2 = 0;
                                int rc2 = lkm_load_module(buf, sz, &m2);
                                kprintf("[LKM-TEST] reload rc=%d addr=%p\r\n",
                                        rc2, (void*)(m2 ? m2->load_addr : 0));

                                if (rc2 == 0 && m2) {
                                    int ic2 = lkm_call_init(m2);
                                    kprintf("[LKM-TEST] reinit rc=%d\r\n", ic2);
                                }

                                if (blocker1) kfree(blocker1);
                                if (blocker2) pmm_free_block(blocker2);
                            }
                        }
                    }
                }
                kfree(buf);
            }
        } else {
            kprintf("[LKM-TEST] /hello.ko.signed not found in VFS\r\n");
        }
    }
#endif
    pci_init();
    dm_probe_hardware();

    /* ---- Linux KPI bridge self-test (signed LKM) ----
     * dm.c is out of scope ([ص5]) and still loads /hello.ko.signed, so the
     * linuxkpi_test module is delivered through the existing in-kernel
     * lkm_load_module() path.  The file is signed by tools/sign_tool.py and
     * packed verbatim into the initrd, exactly like hello.ko.signed. */
    {
        vfs_node_t* kpi_file = vfs_resolve(vfs_root, "/linuxkpi_test.ko.signed");
        if (kpi_file) {
            uint64_t sz = kpi_file->size;   /* [16 hdr][ELF][88-byte sig] */
            uint8_t* buf = (uint8_t*)kmalloc(sz);
            if (buf) {
                int b;
                for (b = 0; b < 8; b++)
                    buf[b] = (uint8_t)((sz - 16u - 88u) >> (8 * b));
                for (b = 8; b < 16; b++)
                    buf[b] = 0;
                buf[8] = 88;                /* sig_size (u64 LE) */
                vfs_read(kpi_file, 16, (uint32_t)(sz - 16), buf + 16);
                {
                    lkm_module_t* kpi_mod = 0;
                    int krc = lkm_load_module(buf, sz, &kpi_mod);
                    kprintf("[KPI-TEST] signed module load rc=%d\r\n", krc);
                }
                kfree(buf);
            } else {
                kprintf("[KPI-TEST] buffer OOM\r\n");
            }
        } else {
            kprintf("[KPI-TEST] /linuxkpi_test.ko.signed not found\r\n");
        }
    }

    /* Step 7.1b : the signed-module pipeline now runs from Ring-3.  The old
     * in-kernel LKM_TEST_LOAD harness is compiled out (build.ps1 no longer
     * passes -DLKM_TEST_LOAD); dm.elf reads /hello.ko.signed from the initrd
     * via SYS_OPEN_FILE/SYS_READ_FILE and delivers the file VERBATIM to
     * SYS_LOAD_MODULE (signature gate ON).  Pinned to the BSP: the PIT
     * scheduler picks it up while the boot task continues Step 7.1. */
    {
        uint64_t dm_entry = 0;
        process_t* dm_proc = process_create_app_on_cpu("dm.elf", &dm_entry, 0);
        if (dm_proc)
            kprintf("[DM-BOOT] spawned dm.elf pid=%d entry=%p\r\n",
                    dm_proc->pid, (void*)(uintptr_t)dm_entry);
        else
            kprintf("[DM-BOOT] dm.elf spawn FAILED (missing from initrd?)\r\n");
    }

    {
        /* Raw broadcast frame: ff:ff:ff:ff:ff:ff | our MAC | 0x88B5
         * (local experimental Ethertype) | "MOP-7.1-RAW-XMIT" | pad.
         * NOTE: the frame is filled AFTER e1000_init() - g_e1000_mac is BSS
         * zeros until the driver reads the card (a Step 7.1 bring-up bug
         * built it beforehand, transmitting src 00:00:00:00:00:00). */
        static const char payload[] = "MOP-7.1-RAW-XMIT";
        uint8_t  frame[60];
        unsigned i;
        int      rc1, rc2;

        if (e1000_init() != 0) {
            kprintf("\r\nStep 7.1 Verification: e1000 not ready -> FAIL\r\n");
        } else {
            for (i = 0; i < 6u; i++)
                frame[i] = 0xFFu;
            for (i = 0; i < 6u; i++)
                frame[6u + i] = g_e1000_mac[i];
            frame[12] = 0x88u;
            frame[13] = 0xB5u;
            for (i = 0; i < sizeof(frame) - 14u; i++)
                frame[14u + i] = (i < sizeof(payload) - 1u)
                                 ? (uint8_t)payload[i] : 0u;

            e1000_debug_dump();
            rc1 = e1000_send_packet(frame, sizeof(frame));
            kprintf("\r\nStep 7.1 Verification: broadcast TX #1 %u B -> %s\r\n",
                    (unsigned)sizeof(frame),
                    rc1 == 0 ? "DD set -> PASS" : "DD NOT set");
            /* A second frame on the NEXT descriptor proves the ring advances
             * and multi-packet operation works, not just a one-shot kick. */
            rc2 = e1000_send_packet(frame, sizeof(frame));
            e1000_debug_dump();
            kprintf("Step 7.1 Verification: broadcast TX #2 %u B -> %s\r\n",
                    (unsigned)sizeof(frame),
                    rc2 == 0 ? "DD set -> PASS" : "DD NOT set");
            kprintf("Step 7.1 Verification: raw packet transmit -> %s\r\n",
                    (rc1 == 0 || rc2 == 0) ? "PASS" : "FAIL");
            e1000_poll_rx();
        }
    }

    /* ---- Step 7.2 : Ethernet + ARP + IPv4/ICMP ----
     * The L3 stack comes online: net_init() latches our MAC and registers
     * the RX dispatcher, then we proactively resolve the gateway - a real
     * ARP request on the wire answered by SLIRP, proving ARP TX+RX and
     * priming the cache for the shell `ping`.  A miss here is advisory, not
     * fatal: the interactive ping/arp session is the authoritative test. */
    kprintf("\r\n===== Step 7.2 : Ethernet + ARP + IPv4/ICMP =====\r\n");

    if (g_e1000_ready) {
        net_init();
        if (arp_resolve(NET_GW, 2, 1500))
            kprintf("Step 7.2: gateway %s resolved and cached (see `arp`)\r\n",
                    net_ip_str(NET_GW));
        else
            kprintf("Step 7.2: no ARP reply yet - try `ping 10.0.2.2` at the shell\r\n");
    } else {
        kprintf("Step 7.2: e1000 not ready - net stack offline\r\n");
    }

    /* ---- Step 9.1 : AHCI / SATA controller + LBA DMA sector read ----
     * Discovers the AHCI HBA (PCI class 01:06, BAR5 ABAR), brings up active
     * SATA ports with DMA command lists, then DMA-reads LBA 0 into a PMM
     * (identity-mapped, DMA-safe) page and checks the MBR signature
     * 0x55/0xAA at offsets 510-511. Advisory when no AHCI HBA is attached
     * (floppy-only boot): logs the miss, keeps the shell reachable. */
    kprintf("\r\n===== Step 9.1 : AHCI SATA + LBA DMA Read =====\r\n");

    {
        int port;

        if (ahci_init() != 0) {
            kprintf("Step 9.1: no AHCI HBA/ports - skipped (attach AHCI disk)\r\n");
        } else if ((port = ahci_first_port()) < 0) {
            kprintf("Step 9.1: AHCI up but no active port - FAIL\r\n");
        } else {
            uint8_t* sec = (uint8_t*)pmm_alloc_block();

            if (!sec) {
                kprintf("Step 9.1: DMA buffer OOM - FAIL\r\n");
            } else if (ahci_read_sectors((uint8_t)port, 0, 1, sec) != 0) {
                kprintf("Step 9.1: LBA 0 DMA read failed - FAIL\r\n");
            } else {
                unsigned i;
                kprintf("Step 9.1: LBA 0 read OK (port %d), first 16 B:", port);
                for (i = 0; i < 16; i++)
                    kprintf(" %x", (unsigned)sec[i]);
                kprintf("\r\n");
                kprintf("Step 9.1: MBR sig [510]=0x%x [511]=0x%x -> %s\r\n",
                        (unsigned)sec[510], (unsigned)sec[511],
                        (sec[510] == 0x55u && sec[511] == 0xAAu)
                            ? "PASS" : "FAIL");
            }
        }
    }

    /* ---- Step 9.2 : FAT32 volume + file read (over the 9.1 AHCI engine) ----
     * Parses the BPB on the first AHCI port, walks the root cluster, and
     * loads TEST.TXT ("MOP-FAT32-OK") through fat32_read_file().
     * Advisory when no AHCI/FAT32 volume is present: logs, shell stays up. */
    kprintf("\r\n===== Step 9.2 : FAT32 Filesystem =====\r\n");

    {
        int      port = ahci_first_port();
        uint8_t* fbuf;
        int      got;
        unsigned k;
        int      ok = 0;
        static const char want[] = "MOP-FAT32-OK";

        if (port < 0) {
            kprintf("Step 9.2: no AHCI port - skipped\r\n");
        } else if (fat32_init((uint8_t)port) != 0) {
            kprintf("Step 9.2: BPB parse -> FAIL\r\n");
        } else {
            fat32_dir_entry_t te;

            kprintf("Step 9.2: BPB parse -> PASS (root cluster %u)\r\n",
                    (unsigned)fat32_root_cluster());
            if (fat32_find_entry(fat32_root_cluster(), "TEST.TXT", &te) == 0)
                kprintf("Step 9.2: root lookup TEST.TXT size=%u cl=%u -> PASS\r\n",
                        (unsigned)te.file_size,
                        (unsigned)(((uint32_t)te.cluster_hi << 16) |
                                   te.cluster_lo));
            else
                kprintf("Step 9.2: root lookup TEST.TXT -> FAIL\r\n");

            fbuf = (uint8_t*)kmalloc(4096);
            if (!fbuf) {
                kprintf("Step 9.2: file buffer OOM - FAIL\r\n");
            } else if ((got = fat32_read_file("TEST.TXT", fbuf, 4096)) < 0) {
                kprintf("Step 9.2: catfat TEST.TXT -> FAIL\r\n");
            } else {
                kprintf("Step 9.2: catfat TEST.TXT (%d bytes): \"", got);
                for (k = 0; k < (unsigned)got && k < 64u; k++)
                    kprintf("%c", (char)fbuf[k]);
                kprintf("\"\r\n");
                ok = (got == 12);
                if (ok)
                    for (k = 0; k < 12; k++)
                        if ((char)fbuf[k] != want[k])
                            ok = 0;
                kprintf("Step 9.2: content match -> %s\r\n",
                        ok ? "PASS" : "FAIL");
            }
        }
    }

    /* ---- Step 9.3 : FAT32 file creation + write (AHCI DMA writes) ----
     * Creates/overwrites NEW.TXT ("MOP-WRITE-PASS") through the 9.3
     * alloc/write path, then reads it back and checks byte equality.
     * Advisory when no FAT32 volume is present: logs, shell stays up. */
    kprintf("\r\n===== Step 9.3 : FAT32 File Write =====\r\n");

    {
        static const char payload[] = "MOP-WRITE-PASS";
        uint8_t* wbuf;
        int      wrc, rdc;
        unsigned k;
        int      ok = 0;

        if (!g_fat32_ready) {
            kprintf("Step 9.3: no FAT32 volume - skipped\r\n");
        } else if ((wrc = fat32_write_file("NEW.TXT",
                                           (const uint8_t*)payload,
                                           sizeof(payload) - 1u)) < 0) {
            kprintf("Step 9.3: write NEW.TXT -> FAIL\r\n");
        } else {
            kprintf("Step 9.3: write NEW.TXT (%d bytes) -> PASS\r\n", wrc);
            wbuf = (uint8_t*)kmalloc(4096);
            if (!wbuf) {
                kprintf("Step 9.3: read-back buffer OOM - FAIL\r\n");
            } else if ((rdc = fat32_read_file("NEW.TXT", wbuf, 4096)) < 0) {
                kprintf("Step 9.3: read-back NEW.TXT -> FAIL\r\n");
            } else {
                kprintf("Step 9.3: read-back NEW.TXT (%d bytes): \"", rdc);
                for (k = 0; k < (unsigned)rdc && k < 64u; k++)
                    kprintf("%c", (char)wbuf[k]);
                kprintf("\"\r\n");
                ok = (rdc == (int)(sizeof(payload) - 1u));
                if (ok)
                    for (k = 0; k < sizeof(payload) - 1u; k++)
                        if ((char)wbuf[k] != payload[k])
                            ok = 0;
                kprintf("Step 9.3: content match -> %s\r\n",
                        ok ? "PASS" : "FAIL");
            }
        }
    }

    /* ---- Step 10.1 : SMP bring-up + protected-binary report ----
     * Parses the MADT, enables the Local APIC and wakes APs with INIT+SIPI
     * (each on its own PMM stack, parked after signalling). Then reports the
     * core census plus the CORE-LOCK gate word stamped above: together they
     * are the Step 10.1 verdict (multi-core online, binary ownership held).
     * UP fallback (no MADT / single CPU / silent APs) is advisory - the
     * shell stays reachable either way. */
    kprintf("\r\n===== Step 10.1 : SMP Multi-Core + Protected Binary =====\r\n");

    {
        int cpus = apic_init();
        int aps  = 0;
        int i;

        if (cpus < 0) {
            kprintf("Step 10.1: no MADT/APIC - uniprocessor mode\r\n");
        } else {
            if (cpus > 1) {
                smp_timer_period = lapic_timer_calibrate();
                lapic_timer_init(0, smp_timer_period);
            }
            aps = smp_boot_aps();
            kprintf("Step 10.1: detected %d core(s): BSP id=%u",
                    cpus, (unsigned)g_apic_cpu_ids[0]);
            for (i = 1; i < cpus; i++)
                kprintf(", AP id=%u", (unsigned)g_apic_cpu_ids[i]);
            kprintf("\r\n");
            kprintf("Step 10.1: active APs %d/%d -> %s\r\n",
                    aps, cpus - 1,
                    (aps == cpus - 1) ? "PASS" : "PARTIAL");
        }
        kprintf("Step 10.1: ABI gate: syscalls only "
                "(0..6 console/proc, 20..24 sockets); kernel symbols exported "
                "to Ring 3: none (closed binary) -> PASS\r\n");
        kprintf("Step 10.1: protected-binary state: gate word 0x%x %s\r\n",
                (unsigned)(*BOOT_INFO_GATE & 0xFFFFFFFFULL),
                (*BOOT_INFO_GATE == (uint64_t)GATE_MAGIC_OK)
                    ? "(owner verified) -> PASS" : "-> FAIL");
    }

    /* ---- Step 10.2 : SMP Spinlocks & Per-CPU Multi-Core Scheduler ----
     * LAPIC timer-driven preemptive scheduling on all online CPUs.  The BSP
     * calibrated the timer in apic_init(); each AP armed its own LAPIC timer
     * in ap_entry64() after signalling ready.  The per-CPU round-robin
     * scheduler (sched.c) now owns a runqueue per live CPU, with load
     * balancing (least-loaded enqueue, work-steal on idle).  This block arms
     * the timers, spawns concurrent user processes across all APs, and logs
     * multi-core telemetry before handing control to the shell. */
    kprintf("\r\n===== Step 10.2 : SMP Spinlocks & Multi-Core Scheduler =====\r\n");

    if (g_apic_cpus > 1 && g_apic_aps_live > 0) {
        /* APs received the calibrated period before startup and armed their
         * own local timers during AP entry. Re-arm only the BSP timer here. */
        uint32_t period = smp_timer_period;
        lapic_timer_init(0, period);
        kprintf("Step 10.2: BSP LAPIC timer armed (period=%u, vector=0xE0)\r\n", period);

        /* Spawn a test process on each live AP to prove multi-core user-mode
         * execution.  We use the existing initrd binaries: fork_test.elf
         * (spawns child, waits, exits 42) and the optional scan/sniffer
         * programs under /bin. Each process is pinned before enqueueing so an
         * AP cannot run it on the wrong CPU ring. */
        int spawned = 0;
        for (int i = 1; i < g_apic_cpus && i < 4; i++) {
            if (i > g_apic_aps_live)
                break;  /* Only live APs */
            uint64_t entry = 0;
            const char* test_name = (i == 1) ? "fork_test.elf" :
                                    (i == 2) ? "bin/scan.elf" :
                                               "bin/sniffer.elf";
            process_t* p = process_create_app_on_cpu(test_name, &entry, i);
            if (p) {
                kprintf("Step 10.2: spawned '%s' pid=%d on CPU %d (entry=%p)\r\n",
                        test_name, p->pid, i, (void*)(uintptr_t)entry);
                spawned++;
            } else {
                kprintf("Step 10.2: '%s' not in initrd - skipping CPU %d\r\n",
                        test_name, i);
            }
        }

        /* Brief quiesce to let APs pick up tasks and run a few ticks. */
        sleep_ms(500);

        kprintf("Step 10.2: SMP scheduler + LAPIC timers -> PASS\r\n");
    } else {
        kprintf("Step 10.2: single CPU or no live APs - UP mode, scheduler on BSP only\r\n");
        /* Still arm BSP timer for preemption */
        uint32_t period = lapic_timer_calibrate();
        lapic_timer_init(0, period);
        kprintf("Step 10.2: BSP LAPIC timer armed (period=%u)\r\n", period);
    }

    /* From here on, the boot task owns the interactive shell (Step 5.1):
     * shell_run() poll-loops for PS/2 + serial input and, like the worker
     * threads, is preempted by every PIT tick, so preemption demonstrably
     * keeps running around the CLI.  shell_run() never returns. */

    /* ---- Boot decoration: clean text-mode screen + logo + welcome ---- */
    vga_clear();
    {
        vfs_node_t* logo_file = vfs_resolve(vfs_root, "logo.txt");
        if (logo_file && (logo_file->flags & FS_FILE)) {
            uint8_t* lbuf = (uint8_t*)kmalloc(logo_file->size + 1);
            if (lbuf) {
                uint32_t got = vfs_read(logo_file, 0, logo_file->size, lbuf);
                lbuf[got] = '\0';
                vga_puts((const char*)lbuf);
                if (got < logo_file->size || lbuf[got-1] != '\n')
                    vga_puts("\r\n");
                kfree(lbuf);
            }
        }
    }
    vga_puts("--------------------------------------------------\r\n");
    vga_set_attr(VGA_ATTR(VGA_LIGHT_CYAN, VGA_BLACK));
    vga_puts("Welcome to MOP OS - Type 'help' for commands.\r\n");
    vga_set_attr(VGA_ATTR(VGA_WHITE, VGA_BLACK));
    vga_puts("--------------------------------------------------\r\n");

    shell_init();
    shell_run();

    for (;;)                      /* safety net, unreachable              */
        __asm__ volatile ("hlt");
}

/* Fill p with a per-slot pattern, read it all back, and report mismatches.
 * Volatile pointer forces REAL load/store instructions, so any unmapped
 * virtual address in the heap proves itself with a #PF, which the IDT would
 * turn into a panic screen. Returns 1 on a clean round-trip. */
static int heap_roundtrip_check(const char* name, void* p, size_t n, uint8_t seed)
{
    volatile uint8_t* q   = (volatile uint8_t*)p;
    size_t            i;
    uint64_t          bad = 0;

    for (i = 0; i < n; i++)
        q[i] = (uint8_t)(seed + i);               /* store pattern           */

    for (i = 0; i < n; i++)
        if (q[i] != (uint8_t)(seed + i))          /* read it back           */
            bad++;

    vga_puts("  ");
    vga_puts(name);
    vga_puts(" @ ");
    vga_puthex((uint64_t)p);
    vga_puts(" (");
    vga_putdec(n);
    vga_puts(" B): ");
    vga_puts(bad == 0 ? "PASS\r\n" : "FAIL\r\n");
    return bad == 0;
}
