#include <stdint.h>
#include "apic.h"
#include "pmm.h"
#include "vmm.h"
#include "pit.h"
#include "kprintf.h"
#include "task.h"
#include "sched.h"
#include "gdt.h"
#include "heap.h"
#include "irq.h"
#include "syscall.h"
#include "kernel/scheduling/sched_preempt.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Local APIC + SMP bring-up : implementation (Step 10.1)
 *
 *  MADT WALK: RSDP is scanned exactly like acpi.c (EBDA + 0xE0000..0xFFFFF,
 *  20-byte checksum), then RSDT (u32 entries) or XSDT (u64, rev >= 2) leads
 *  to the MADT ("APIC"). High tables are read through a 2-slot scratch
 *  window (vmm_map_page, same mechanism as acpi.c). Entries consumed:
 *  type 0 = Local APIC (flags bit 0 = enabled), type 1 = IOAPIC (logged),
 *  type 5 = LAPIC address override.
 *
 *  LAPIC: mapped 1:1 (VA == PA, one 4 KiB page; precedent: e1000 BAR0) and
 *  enabled via SVR bit 8. IPIs go through ICR1/ICR0 (0x310/0x300).
 *
 *  AP STARTUP (Intel MP 3.4): per AP, INIT assert (0x4500) -> 10 ms ->
 *  INIT deassert (0x8500, level bit clear) -> 10 ms -> SIPI x2 with
 *  200 us gaps. The trampoline blob (ap_tramp.asm, copied to 0x7000 by the
 *  BSP) carries the target stack/entry in its mailbox; APs are woken
 *  strictly sequentially and ack through ap_ack before the next SIPI, so
 *  the mailbox never races. Every wait is bounded: a dead AP degrades to
 *  "UP + logged", never a wedge.
 * ------------------------------------------------------------------------- */

/* LAPIC register offsets. */
#define LAPIC_ID      0x020u
#define LAPIC_SVR     0x0F0u
#define LAPIC_ICR1    0x310u
#define LAPIC_ICR0    0x300u
#define LAPIC_LVT_TIMER  0x320u
#define LAPIC_EOI        0x0B0u
#define LAPIC_DIVIDE     0x3E0u
#define LAPIC_INIT_COUNT 0x380u
#define LAPIC_CUR_COUNT  0x390u
#define LAPIC_TIMER_VECTOR 0xE0u
/* ICR0 payloads. */
#define ICR_INIT      0x00004500u   /* INIT, level assert (bit 14 = 1)     */
#define ICR_INIT_DE   0x00008500u   /* INIT, level deassert (bit 14 = 0)   */
#define ICR_SIPI      0x00004600u   /* STARTUP (vector OR'd in)            */
/* SVR bits. */
#define SVR_ENABLE    0x00000100u

#define RSDP_SCAN_LO  0x000E0000ULL
#define RSDP_SCAN_HI  0x000FFFFFULL
#define EBDA_PTR_ADDR 0x40EULL
#define SCRATCH_VA_A  0xC0100000ULL
#define SCRATCH_VA_B  0xC0101000ULL

int      g_apic_cpus;
int      g_apic_aps_live;
uint8_t  g_apic_cpu_ids[APIC_MAX_CPUS];
uint64_t g_apic_base;
uint64_t g_ioapic_base;

/* ---- Step 10.2 per-CPU tables (all BSS: zero-init doubles as cpu-0
 * defaults, so pre-APIC BSP paths are correct without any init) -------- */
task_t*   smp_cur[APIC_MAX_CPUS];       /* this CPU's running task         */
uint8_t   smp_id_to_cpu[256];           /* LAPIC ID -> 0..15 (else 0)       */
uint64_t  smp_lapic_base = 0xFEE00000ULL;
volatile uint8_t smp_ready;             /* MMIO readable once mapped       */
void*     smp_tss_ptr[APIC_MAX_CPUS];   /* [0] aliases sys_tss (BSP)       */
volatile uint64_t lapic_ticks[APIC_MAX_CPUS];
volatile uint32_t smp_live_mask = 1u;   /* bit 0: BSP schedules            */
smp_cpu_block_t smp_cpu_block[APIC_MAX_CPUS];

/* Per-CPU TSS + GDT copies for APs (static: VA == phys for LGDT/TR). */
static tss64_t  smp_tss[APIC_MAX_CPUS];
static uint64_t smp_gdt[APIC_MAX_CPUS][7];

/* Idle tasks (one per CPU, affinity-pinned) + first-switch dummies. */
static task_t* smp_idle[APIC_MAX_CPUS];
static task_t  smp_boot_dummy[APIC_MAX_CPUS];

/* LAPIC timer programming (measured once on the BSP). */
static uint32_t s_timer_period;
static int      s_timer_gate_done;

/* Trampoline-declared AP loader + context switch (asm). */
extern void smp_ap_load(uint64_t gdt_phys);
extern void cpu_switch_context(task_t* old_task, task_t* new_task,
                               uint64_t resume_flags);
extern char syscall_entry[];
extern char lapic_timer_stub[];

/* Forward: defined in the Step 10.2 tail below. */
void smp_cpu_build(int idx);
void lapic_timer_init(int idx, uint32_t period);

/* Parked AP loop: hlt until the LAPIC timer (or an IPI) wakes us into the
 * scheduler. Runs as the pinned idle task of its CPU. */
static void smp_idle_fn(void)
{
    for (;;)
        __asm__ volatile ("hlt");
}

/* AP rendezvous (sequential wakeup: single shared ack is race-free). */
volatile uint64_t ap_ack;
/* Per-AP stacks (PMM pages, tops handed to the trampoline mailbox). */
static uint64_t s_ap_stacks[APIC_MAX_CPUS];

/* Trampoline blob (ap_tramp.asm, linked into the kernel image). _start/_end
 * are real labels (address-of = location); _off symbols are absolute equ
 * values, so their ADDRESSES are the offsets (reading them would dereference
 * low RAM!). */
extern uint8_t ap_tramp_start[];
extern uint8_t ap_tramp_end[];
extern uint8_t ap_tramp_stack_off;
extern uint8_t ap_tramp_entry_off;

static volatile uint32_t* s_lapic;

static uint32_t lapic_r32(uint32_t reg)
{
    return s_lapic[reg / 4u];
}

static void lapic_w32(uint32_t reg, uint32_t value)
{
    s_lapic[reg / 4u] = value;
}

static void lapic_enable(void)
{
    lapic_w32(LAPIC_SVR, (lapic_r32(LAPIC_SVR) & 0xFFFFFF00u) | 0xFFu |
              SVR_ENABLE);
}

/* ---- ACPI table plumbing (local copy of the acpi.c walk) ----------------- */

/* Map one physical page into the rotating 2-slot scratch window. */
static volatile uint8_t* t_map(uint64_t phys, unsigned slot)
{
    uint64_t va = (slot & 1u) ? SCRATCH_VA_B : SCRATCH_VA_A;

    vmm_map_page(va, phys & ~0xFFFULL, (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE));
    return (volatile uint8_t*)(uintptr_t)(va + (phys & 0xFFFULL));
}

static uint64_t scan_range(uint64_t lo, uint64_t hi)
{
    uint64_t addr;

    for (addr = lo; addr + 20u <= hi + 1u; addr += 16u) {
        const volatile uint8_t* p = (const volatile uint8_t*)(uintptr_t)addr;
        uint8_t  sum = 0;
        unsigned i;

        if (p[0] != 'R' || p[1] != 'S' || p[2] != 'D' || p[3] != ' ' ||
            p[4] != 'P' || p[5] != 'T' || p[6] != 'R' || p[7] != ' ')
            continue;
        for (i = 0; i < 20u; i++)
            sum = (uint8_t)(sum + p[i]);
        if (sum == 0)
            return addr;
    }
    return 0;
}

static uint64_t find_rsdp(void)
{
    const volatile uint8_t* bda = (const volatile uint8_t*)(uintptr_t)EBDA_PTR_ADDR;
    uint16_t seg = (uint16_t)(bda[0] | ((uint16_t)bda[1] << 8));
    uint64_t hit;

    if (seg >= 0x400u && seg < 0xA000u) {
        hit = scan_range((uint64_t)seg << 4, ((uint64_t)seg << 4) + 1024u);
        if (hit)
            return hit;
    }
    return scan_range(RSDP_SCAN_LO, RSDP_SCAN_HI);
}

/* Byte-wise phys read (straddle-safe for high tables). */
static uint8_t p_rd8(uint64_t phys, unsigned slot)
{
    return *t_map(phys, slot);
}

static uint32_t p_rd32(uint64_t phys)
{
    uint32_t v = 0;
    unsigned k;

    for (k = 0; k < 4u; k++)
        v |= (uint32_t)p_rd8(phys + k, k) << (8u * k);
    return v;
}

static uint64_t p_rd64(uint64_t phys)
{
    uint64_t v = 0;
    unsigned k;

    for (k = 0; k < 8u; k++)
        v |= (uint64_t)p_rd8(phys + k, k & 1u) << (8u * k);
    return v;
}

/* Locate the MADT ("APIC") via RSDT or XSDT. Returns its phys, or 0. */
static uint64_t find_madt(uint64_t rsdp)
{
    uint8_t  rev = ((const volatile uint8_t*)(uintptr_t)rsdp)[15];
    uint64_t sdt;
    uint32_t len, count, i;

    if (rev >= 2) {
        uint64_t xsdt = p_rd64(rsdp + 24);

        len = p_rd32(xsdt + 4);
        if (len < 36u)
            return 0;
        count = (len - 36u) / 8u;
        if (count > 256u)
            count = 256u;
        for (i = 0; i < count; i++) {
            uint64_t addr = p_rd64(xsdt + 36u + 8u * i);

            if (p_rd8(addr, 0) == 'A' && p_rd8(addr + 1, 1) == 'P' &&
                p_rd8(addr + 2, 0) == 'I' && p_rd8(addr + 3, 1) == 'C')
                return addr;
        }
        return 0;
    }

    sdt = p_rd32(rsdp + 16);
    len = p_rd32(sdt + 4);
    if (len < 36u)
        return 0;
    count = (len - 36u) / 4u;
    if (count > 256u)
        count = 256u;
    for (i = 0; i < count; i++) {
        uint32_t addr = p_rd32(sdt + 36u + 4u * i);

        if (p_rd8(addr, 0) == 'A' && p_rd8(addr + 1, 1) == 'P' &&
            p_rd8(addr + 2, 0) == 'I' && p_rd8(addr + 3, 1) == 'C')
            return (uint64_t)addr;
    }
    return 0;
}

/* ---- public API ---------------------------------------------------------- */

int apic_init(void)
{
    uint64_t madt;
    uint32_t madt_len, off;
    uint64_t rsdp = find_rsdp();

    g_apic_cpus   = 0;
    g_apic_aps_live = 0;
    g_apic_base   = 0xFEE00000ULL;    /* architected default, MADT may move */
    g_ioapic_base = 0;

    if (!rsdp) {
        kprintf("APIC: no RSDP - staying uniprocessor\r\n");
        return -1;
    }
    madt = find_madt(rsdp);
    if (!madt) {
        kprintf("APIC: RSDP @ 0x%x but no MADT - staying uniprocessor\r\n",
                (unsigned)rsdp);
        return -1;
    }

    {
        uint32_t lapic_phys;

        madt_len   = p_rd32(madt + 4);
        lapic_phys = p_rd32(madt + 36);
        if (lapic_phys)
            g_apic_base = lapic_phys;
        kprintf("APIC: MADT @ 0x%x len=%u lapic_base=0x%x\r\n",
                (unsigned)madt, (unsigned)madt_len, (unsigned)g_apic_base);
    }

    /* Entries start at +44: type 0 LAPIC, type 1 IOAPIC, type 5 override.
     * Records are copied byte-wise through the scratch window, so a record
     * straddling a page boundary still parses (no straddle hazard). */
    for (off = 44u; off + 2u <= madt_len;) {
        uint8_t rec[16];
        uint8_t type, len;
        unsigned k;

        for (k = 0; k < 2u; k++)
            rec[k] = *t_map(madt + off + k, k);
        type = rec[0];
        len  = rec[1];
        if (len < 2u || len > 16u || off + len > madt_len)
            break;
        for (k = 2u; k < len; k++)
            rec[k] = *t_map(madt + off + k, k & 1u);

        if (type == 0 && len >= 8u) {
            uint8_t  id = rec[3];
            uint32_t fl = (uint32_t)rec[4] | ((uint32_t)rec[5] << 8) |
                          ((uint32_t)rec[6] << 16) | ((uint32_t)rec[7] << 24);

            if ((fl & 1u) && g_apic_cpus < (int)APIC_MAX_CPUS) {
                /* BSP (ours) first: stable [0] = BSP invariant for smp. */
                g_apic_cpu_ids[g_apic_cpus++] = id;
                kprintf("APIC: CPU LAPIC id=%u %s\r\n", (unsigned)id,
                        g_apic_cpus == 1 ? "(BSP)" : "(AP)");
            }
        } else if (type == 1 && len >= 12u) {
            uint32_t base = (uint32_t)rec[4] | ((uint32_t)rec[5] << 8) |
                            ((uint32_t)rec[6] << 16) | ((uint32_t)rec[7] << 24);
            uint32_t gsi  = (uint32_t)rec[8] | ((uint32_t)rec[9] << 8) |
                            ((uint32_t)rec[10] << 16) | ((uint32_t)rec[11] << 24);

            if (!g_ioapic_base)
                g_ioapic_base = base;
            kprintf("APIC: IOAPIC id=%u base=0x%x gsi=%u\r\n",
                    (unsigned)rec[3], (unsigned)base, (unsigned)gsi);
        } else if (type == 5 && len >= 12u) {
            uint64_t base = 0;
            unsigned b;

            for (b = 0; b < 8u; b++)
                base |= (uint64_t)rec[4 + b] << (8u * b);
            g_apic_base = base;
            kprintf("APIC: LAPIC override base=0x%x\r\n",
                    (unsigned)g_apic_base);
        }
        /* Advance on the validated length. */
        off += len;
    }

    if (g_apic_cpus == 0) {
        kprintf("APIC: MADT lists no enabled CPUs - uniprocessor\r\n");
        return -1;
    }

    /* Map + enable the Local APIC (SVR bit 8, keep spurious vector). */
    vmm_map_page(g_apic_base, g_apic_base,
                 (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE));
    s_lapic = (volatile uint32_t*)(uintptr_t)g_apic_base;
    lapic_enable();
    smp_lapic_base = g_apic_base;     /* asm fast paths read MMIO here   */
    {
        uint32_t bsp = lapic_r32(LAPIC_ID) >> 24;
        int i;

        /* Rotate our own ID to slot 0 so [0] == BSP always holds. */
        if (g_apic_cpu_ids[0] != (uint8_t)bsp) {
            for (i = 1; i < g_apic_cpus; i++)
                if (g_apic_cpu_ids[i] == (uint8_t)bsp) {
                    uint8_t t = g_apic_cpu_ids[0];
                    g_apic_cpu_ids[0] = g_apic_cpu_ids[i];
                    g_apic_cpu_ids[i] = t;
                    break;
                }
        }
        /* Per-CPU tables: TSS pointers (cpu 0 aliases the BSP sys_tss from
         * gdt.c) + LAPIC-ID map for the asm/C fast paths. */
        smp_tss_ptr[0] = (void*)&sys_tss;
        for (i = 1; i < APIC_MAX_CPUS; i++)
            smp_tss_ptr[i] = (void*)&smp_tss[i];
        for (i = 0; i < 256; i++)
            smp_id_to_cpu[i] = 0;
        for (i = 0; i < g_apic_cpus; i++)
            smp_id_to_cpu[g_apic_cpu_ids[i]] = (uint8_t)i;
        smp_ready = 1;
        kprintf("APIC: LAPIC live @ 0x%x, BSP id=%u, %d CPU(s) total\r\n",
                (unsigned)g_apic_base, (unsigned)bsp, g_apic_cpus);
    }
    return g_apic_cpus;
}

/* 64-bit C entry for woken APs: per-CPU init, ack, timer, first switch.
 * Entered from the trampoline on a PMM stack with IF=0. */
void ap_entry64(void)
{
    uint32_t id  = s_lapic ? (lapic_r32(LAPIC_ID) >> 24) : 0u;
    int      idx = (id < 256u) ? (int)smp_id_to_cpu[id] : 0;
    task_t*  idle;

    if (idx <= 0 || idx >= APIC_MAX_CPUS)
        idx = 0;
    smp_ap_load((uint64_t)(uintptr_t)smp_gdt[idx]);  /* GDT + TR + segs */
    irq_load_idt();                                  /* per-CPU IDTR */
    lapic_enable();                                  /* AP-local SVR */
    syscall_msrs_ap();                               /* EFER/STAR/LSTAR */

    idle = smp_idle[idx];
    if (!idle) {
        ap_ack = (uint64_t)id + 1u;   /* ack anyway: CPU alive, no idle */
        for (;;)
            __asm__ volatile ("hlt");
    }
    smp_cur[idx]   = idle;
    idle->state    = TASK_RUNNING;
    sched_add_cpu((unsigned)idx, idle);
    smp_enter_task(idle);
    ap_ack = (uint64_t)id + 1u;

    smp_live_mask |= (uint32_t)(1u << idx);
    lapic_timer_init(idx, s_timer_period);

    cpu_switch_context(&smp_boot_dummy[idx], idle, 0); /* lands in idle_fn */
    for (;;)
        __asm__ volatile ("hlt");     /* unreachable                     */
}

static void icr_wait(void)
{
    unsigned spin;

    for (spin = 0; spin < 100000u; spin++)
        if (((lapic_r32(LAPIC_ICR0) & 0x1000u) == 0))
            return;
}

static void send_ipi(uint8_t dst, uint32_t low)
{
    icr_wait();                             /* previous IPI fully delivered */
    lapic_w32(LAPIC_ICR1, (uint32_t)dst << 24);
    lapic_w32(LAPIC_ICR0, low);
    icr_wait();
}

int smp_boot_aps(void)
{
    uint64_t blob_len;
    int      i, live = 0;

    g_apic_aps_live = 0;
    if (g_apic_cpus <= 1 || !s_lapic) {
        kprintf("SMP: single CPU - no APs to start\r\n");
        return 0;
    }

    /* Copy the trampoline to 0x7000 (below the staged payload at 0x7E00,
     * above the IDT page at 0x5000: 2 KiB of genuinely free low RAM). */
    blob_len = (uint64_t)(ap_tramp_end - ap_tramp_start);
    if (blob_len == 0 || blob_len > 2048u) {
        kprintf("SMP: bad trampoline size %u - APs skipped\r\n",
                (unsigned)blob_len);
        return 0;
    }
    {
        volatile uint8_t* dst = (volatile uint8_t*)(uintptr_t)APIC_TRAMP_BASE;
        uint64_t k;

        for (k = 0; k < blob_len; k++)
            dst[k] = ap_tramp_start[k];
    }
    /* Mailbox: stack + entry (identity addresses: low RAM + kernel image
     * are both identity-mapped, so VA == phys for the AP). Sanity-check the
     * offsets first: a bad mailbox address means scribbling live RAM. */
    if ((uint64_t)&ap_tramp_stack_off >= blob_len ||
        (uint64_t)&ap_tramp_entry_off >= blob_len) {
        kprintf("SMP: bad mailbox offsets (%u/%u vs blob %u) - APs skipped\r\n",
                (unsigned)(uintptr_t)&ap_tramp_stack_off,
                (unsigned)(uintptr_t)&ap_tramp_entry_off,
                (unsigned)blob_len);
        return 0;
    }
    *(volatile uint64_t*)(uintptr_t)(APIC_TRAMP_BASE +
                                     (uint64_t)&ap_tramp_entry_off) =
        (uint64_t)(uintptr_t)ap_entry64;
    kprintf("SMP: trampoline %u B -> 0x%x, entry=%p\r\n",
            (unsigned)blob_len, (unsigned)APIC_TRAMP_BASE,
            (void*)(uintptr_t)ap_entry64);

    /* Step 10.2: per-CPU state up front (GDT+TSS copies, pinned idle tasks)
     * so every woken AP finds a complete CPU to join. */
    for (i = 1; i < g_apic_cpus; i++) {
        smp_cpu_build(i);
        smp_idle[i] = task_create_on(smp_idle_fn, i);
        if (!smp_idle[i])
            kprintf("SMP: AP id=%u idle task OOM - may fail to join\r\n",
                    (unsigned)g_apic_cpu_ids[i]);
    }

    for (i = 1; i < g_apic_cpus; i++) {
        uint8_t  id = g_apic_cpu_ids[i];
        void*    stk = pmm_alloc_block();
        uint64_t t0;
        int      sipi;

        if (!stk) {
            kprintf("SMP: AP id=%u no stack page - skipped\r\n", (unsigned)id);
            continue;
        }
        s_ap_stacks[i] = (uint64_t)(uintptr_t)stk;
        *(volatile uint64_t*)(uintptr_t)(APIC_TRAMP_BASE +
                                         (uint64_t)&ap_tramp_stack_off) =
            (uint64_t)(uintptr_t)stk + 4096u;   /* top, 16-aligned */
        ap_ack = 0;

        /* Intel MP sequence: INIT assert -> 10 ms -> INIT deassert ->
         * 10 ms -> SIPI -> 200 us -> SIPI. ESR sampled around the SIPIs
         * (accept-error register: nonzero = the LAPIC rejected something). */
        send_ipi(id, ICR_INIT);
        sleep_ms(10);
        send_ipi(id, ICR_INIT_DE);
        sleep_ms(10);
        kprintf("SMP: AP id=%u esr_before=0x%x\r\n",
                (unsigned)id, (unsigned)lapic_r32(0x280u));
        for (sipi = 0; sipi < 2 && ap_ack == 0; sipi++) {
            send_ipi(id, ICR_SIPI | APIC_TRAMP_VECTOR);
            /* Bounded ~200 ms ack window per SIPI (PIT-driven). */
            t0 = timer_ticks;
            while (ap_ack == 0 && timer_ticks - t0 < 20u)
                __asm__ volatile ("hlt");
            kprintf("SMP: AP id=%u sipi=%d ack=%u esr=0x%x\r\n",
                    (unsigned)id, sipi, (unsigned)ap_ack,
                    (unsigned)lapic_r32(0x280u));
        }
        if (ap_ack != 0) {
            live++;
            kprintf("SMP: AP id=%u online (stack=%p)\r\n",
                    (unsigned)id, stk);
        } else {
            kprintf("SMP: AP id=%u no ack - skipped\r\n", (unsigned)id);
            /* Retire the orphaned idle task: it is pinned to a dead CPU
             * (never pickable) - unlink + free so it cannot leak or run. */
            if (smp_idle[i]) {
                task_t* dead = smp_idle[i];

                smp_idle[i] = 0;
                sched_retire_cpu((unsigned)i);
                if (dead->stack_base)
                    pmm_free_block(dead->stack_base);
                kfree(dead);
            }
        }
    }

    g_apic_aps_live = live;
    kprintf("SMP: %d/%d AP(s) live\r\n", live, g_apic_cpus - 1);
    return live;
}

/* ---- Step 10.2 : per-CPU runtime + LAPIC timers --------------------------- */

int apic_current_cpu(void)
{
    uint32_t id;

    if (!smp_ready || !s_lapic)
        return 0;                       /* pre-APIC: BSP by definition   */
    id = lapic_r32(LAPIC_ID) >> 24;
    return (id < 256u) ? (int)smp_id_to_cpu[id] : 0;
}

void smp_enter_task(task_t* t)
{
    unsigned cpu;

    if (!t)
        return;
    cpu = (unsigned)apic_current_cpu();
    if (cpu >= APIC_MAX_CPUS)
        return;
    smp_cpu_block[cpu].sc_rsp0 = t->kstack_top;   /* syscall-entry mirror */
    smp_cpu_block[cpu].sc_cur = t;
    if (smp_tss_ptr[cpu])
        ((tss64_t*)smp_tss_ptr[cpu])->rsp0 = t->kstack_top;
}

void smp_enter_current(void)
{
    unsigned cpu;

    if (!sched_ready)
        return;
    cpu = (unsigned)apic_current_cpu();
    if (cpu < APIC_MAX_CPUS && smp_cur[cpu])
        smp_enter_task(smp_cur[cpu]);
}

/* Parked AP loop: hlt until the LAPIC timer (or an IPI) wakes us into the
 * scheduler. Runs as the pinned idle task of its CPU. */
/* Build cpu idx's GDT copy: BSP segment images + TSS descriptor at 5/6 for
 * that CPU's TSS. Selectors stay identical (0x08/0x10/0x1B/0x23/0x28) so the
 * shared IDT and all far pointers remain valid on every CPU. */
void smp_cpu_build(int idx)
{
    uint64_t base;
    uint32_t lim;

    if (idx <= 0 || idx >= APIC_MAX_CPUS)
        return;
    smp_gdt[idx][0] = 0;
    smp_gdt[idx][1] = 0x00AF9A000000FFFFULL;  /* KCODE64, must match gdt.c */
    smp_gdt[idx][2] = 0x00CF92000000FFFFULL;  /* KDATA                     */
    smp_gdt[idx][3] = 0x00A0FA000000FFFFULL;  /* UCODE64                   */
    smp_gdt[idx][4] = 0x00CFF2000000FFFFULL;  /* UDATA                     */

    base = (uint64_t)(uintptr_t)&smp_tss[idx];
    lim  = (uint32_t)sizeof(tss64_t) - 1u;
    smp_gdt[idx][5] = ((uint64_t)(lim & 0xFFFFu)) |
                      ((base & 0xFFFFu) << 16) |
                      (((base >> 16) & 0xFFu) << 32) |
                      ((uint64_t)0x89u << 40) |       /* available TSS     */
                      ((((uint64_t)(lim >> 16) & 0x0Fu)) << 48) |
                      (((base >> 24) & 0xFFu) << 56);
    smp_gdt[idx][6] = base >> 32;
}

/* Program this CPU's syscall MSRs identically to syscall_init() (BSP).
 * Runs on the AP itself during bring-up. */
void syscall_msrs_ap(void)
{
    uint64_t efer, star;
    unsigned cpu = (unsigned)apic_current_cpu();

    __asm__ volatile ("rdmsr" : "=a"(*(uint32_t*)&efer),
                      "=d"(*(((uint32_t*)&efer) + 1)) : "c"(MSR_EFER));
    efer |= EFER_SCE;
    __asm__ volatile ("wrmsr" :: "a"((uint32_t)efer),
                      "d"((uint32_t)(efer >> 32)), "c"(MSR_EFER) : "memory");
    star = ((uint64_t)USER_CS_BASE << 48) | ((uint64_t)KERN_CS_BASE << 32);
    __asm__ volatile ("wrmsr" :: "a"((uint32_t)star),
                      "d"((uint32_t)(star >> 32)), "c"(MSR_STAR) : "memory");
    __asm__ volatile ("wrmsr" :: "a"((uint32_t)(uintptr_t)syscall_entry),
                      "d"(0u), "c"(MSR_LSTAR) : "memory");
    __asm__ volatile ("wrmsr" :: "a"(0x600u), "d"(0u), "c"(MSR_SFMASK)
                      : "memory");
    /* SWAPGS exposes the per-CPU block only while executing in the kernel. */
    if (cpu < APIC_MAX_CPUS) {
        __asm__ volatile ("wrmsr" :: "a"(0u), "d"(0u),
                          "c"(0xC0000101u) : "memory");
        __asm__ volatile ("wrmsr" ::
                          "a"((uint32_t)(uintptr_t)&smp_cpu_block[cpu]),
                          "d"(0u), "c"(0xC0000102u) : "memory");
    }
    kprintf("SMP: AP syscall MSRs live (LSTAR=%p)\r\n",
            (void*)(uintptr_t)syscall_entry);
}

/* Calibrate once on the BSP: run the LAPIC timer (div 16) against 100 PIT
 * ms and derive the 10 ms periodic count. No LAPIC interrupts yet (LVT
 * masked during measurement). */
uint32_t lapic_timer_calibrate(void)
{
    uint32_t start, end, delta, period;

    lapic_w32(LAPIC_DIVIDE, 0x3u);             /* divide by 16            */
    lapic_w32(LAPIC_LVT_TIMER, 0x10000u);      /* masked, one-shot        */
    lapic_w32(LAPIC_INIT_COUNT, 0xFFFFFFFFu);
    sleep_ms(100);
    start = 0xFFFFFFFFu;
    end   = lapic_r32(LAPIC_CUR_COUNT);
    delta = start - end;                       /* ticks per 100 ms        */
    period = delta / 10u;                      /* ticks per 10 ms         */
    if (period < 100000u)
        period = 100000u;
    if (period > 0x40000000u)
        period = 0x40000000u;
    s_timer_period = period;
    kprintf("APIC: timer calibrated: %u ticks/100ms -> period %u/10ms\r\n",
            (unsigned)delta, (unsigned)period);
    return period;
}

void lapic_timer_init(int idx, uint32_t period)
{
    (void)idx;
    if (!s_timer_gate_done) {
        /* IDT gate 0xE0 -> lapic_timer_stub (0x08 kernel code, like IRQs).
         * Installed once (BSP calibrates first, so it wins the race by
         * construction - APs arm later). */
        extern void irq_install_vector(uint16_t vector, uint64_t handler);
        irq_install_vector(LAPIC_TIMER_VECTOR, (uint64_t)(uintptr_t)lapic_timer_stub);
        s_timer_gate_done = 1;
    }
    lapic_w32(LAPIC_DIVIDE, 0x3u);             /* divide by 16            */
    /* Vector 0xE0, periodic mode, unmasked. */
    lapic_w32(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | 0x20000u);
    lapic_w32(LAPIC_INIT_COUNT, period ? period : s_timer_period);
}

/* LAPIC-timer ISR: per-CPU tick, EOI the LAPIC (never the PIC), preempt. */
void lapic_timer_handler(void)
{
    unsigned cpu = (unsigned)apic_current_cpu();

    if (cpu < APIC_MAX_CPUS)
        lapic_ticks[cpu]++;
    lapic_w32(LAPIC_EOI, 0);
    if (sched_ready && cpu < APIC_MAX_CPUS && smp_cur[cpu])
        lapic_timer_tick();
}
