#ifndef MOP_APIC_H
#define MOP_APIC_H

#include <stdint.h>
#include "task.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Local APIC + SMP bring-up (Step 10.1)
 *
 *  apic_init()   parses the ACPI MADT for Local-APIC / IOAPIC records, maps
 *                the Local APIC MMIO window into the kernel address space
 *                and enables the APIC (spurious-vector enable). Returns the
 *                number of enabled Local APICs (CPUs), or -1 when no MADT
 *                exists (caller stays uniprocessor).
 *  smp_boot_aps() sends INIT + 2x STARTUP IPIs per Intel MP protocol to every
 *                enabled AP (all LAPIC IDs except the BSP), each with its own
 *                PMM stack and the shared trampoline mailbox; APs park in
 *                ap_entry64() after signalling. Returns live APs (0 = UP).
 *  ap_entry64()  64-bit C entry for woken APs (target of the trampoline).
 * ------------------------------------------------------------------------- */

#define APIC_MAX_CPUS     16u
#define APIC_TRAMP_BASE   0x7000u     /* must match ap_tramp.asm TRAMP_BASE */
#define APIC_TRAMP_VECTOR 0x07u       /* SIPI vector: start = vector * 0x1000,
                                       * so 0x07 -> 0x7000 (NOT 0x70!)      */

int      apic_init(void);
int      smp_boot_aps(void);
void     ap_entry64(void);

/* ---- Step 10.2 : per-CPU layer + LAPIC timers ------------------------------
 * smp_cur[cpu] is this CPU's running task (replaces the UP current_task).
 * smp_id_to_cpu[] maps LAPIC ID -> cpu index (zeroed = cpu 0, safe pre-init).
 * smp_lapic_base is the MMIO base C fast paths read (0xFEE00000 until the
 * MADT override lands); smp_ready gates MMIO use before mapping.
 * smp_tss_ptr[cpu] points at that CPU's TSS (cpu 0 aliases sys_tss).
 * lapic_ticks[cpu] counts LAPIC timer periods per CPU (telemetry).
 * smp_live_mask has bit i set for each CPU executing schedule() (BSP + acked
 * APs after their first switch).
 *
 * SYSCALL FAST-PATH BLOCKS (smp_cpu_block): syscall_entry.asm cannot spare
 * a register to compute a cpu index (every GPR is live user state), so each
 * CPU addresses its scratch through GS: AP/BSP bring-up programs
 * KERNEL_GS_BASE with the block and entry/exit pair SWAPGS around CPL0.
 * User GS_BASE remains zero. Layout:
 *   +0  sc_num    stashed syscall number
 *   +8  sc_ursp   frozen user RSP
 *   +16 sc_rsp0   this CPU's TSS.RSP0 mirror (kstack switch target)
 *   +24 sc_cur    this CPU's running task (mirror of smp_cur[cpu])
 *   +32 sc_uexit  legacy-exit flag for this CPU (was global)
 * GS is untouched by IRQ stubs/panic/restart paths, so the pairing cannot
 * leak: only syscall_entry (+ its legacy exit) ever swaps. */
typedef struct {
    uint64_t sc_num;
    uint64_t sc_ursp;
    uint64_t sc_rsp0;
    task_t*  sc_cur;
    uint64_t sc_uexit;
    uint64_t pad[3];
} smp_cpu_block_t;

extern smp_cpu_block_t smp_cpu_block[APIC_MAX_CPUS];
extern task_t*   smp_cur[APIC_MAX_CPUS];
extern uint8_t   smp_id_to_cpu[256];
extern uint64_t  smp_lapic_base;
extern volatile uint8_t smp_ready;
extern void*     smp_tss_ptr[APIC_MAX_CPUS];
extern volatile uint64_t lapic_ticks[APIC_MAX_CPUS];
extern volatile uint32_t smp_live_mask;

/* LAPIC ID -> 0..15 cpu index (0 when unmapped/pre-init: BSP by definition). */
int apic_current_cpu(void);

/* Arm TSS.RSP0 and syscall-entry mirrors for task t (post-switch/user entry). */
void smp_enter_task(task_t* t);
/* Same for whoever runs here now (asm user-entry trampolines call this). */
void smp_enter_current(void);

/* Build cpu idx's GDT copy + TSS and point smp_tss_ptr at it (BSP, pre-SIPI).
 * The tables are static BSS (identity-mapped: VA == phys for LGDT/TR). */
void smp_cpu_build(int idx);

/* Load this CPU's GDT copy + TR (asm, runs on the AP itself). */
void smp_ap_load(uint64_t gdt_phys);

/* Program syscall MSRs (EFER.SCE/STAR/LSTAR/SFMASK) on this CPU (APs). */
void syscall_msrs_ap(void);

/* Calibrate the LAPIC timer from the PIT (BSP, once) + arm this CPU. */
uint32_t lapic_timer_calibrate(void);
void     lapic_timer_init(int idx, uint32_t period);

/* LAPIC-timer ISR (asm stub vectors here): tick, EOI, preempt. */
void lapic_timer_handler(void);

extern int      g_apic_cpus;                    /* enabled LAPICs (BSP incl.) */
extern int      g_apic_aps_live;                /* APs that signalled ready   */
extern uint8_t  g_apic_cpu_ids[APIC_MAX_CPUS];  /* LAPIC IDs, [0] = BSP       */
extern uint64_t g_apic_base;                    /* LAPIC MMIO phys base       */
extern uint64_t g_ioapic_base;                  /* IOAPIC MMIO phys (0 = none)*/

#endif /* MOP_APIC_H */
