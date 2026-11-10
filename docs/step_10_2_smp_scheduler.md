# Step 10.2 - SMP Spinlocks & Multi-Core Process Scheduler

Goal: atomic spinlock primitives for kernel synchronization + per-CPU Local APIC timer-driven preemptive scheduling across all 4 online CPU cores.

## New Files

- `spinlock.h` / `spinlock.c` - test-and-set bit lock (`lock bts` + `pause`)
- `docs/step_10_2_smp_scheduler.md` - this file

## Modified Files

- `apic.h` / `apic.c` - per-CPU LAPIC timer init, per-CPU TSS/RSP0, `apic_current_cpu()`, `smp_enter_task/current`, `lapic_timer_handler` (tick + EOI + `schedule()`)
- `sched.h` / `sched.c` - per-CPU runqueues (`smp_anchor`, `smp_qcount`), round-robin `schedule()` per CPU, work-stealing (`sched_steal`), load-balanced `sched_enqueue`, `sched_lock` guards all mutations
- `process.c` - `proc_lock` guards process table links, pid allocator, exit/wait handshake
- `vmm.c` - `vmm_lock` guards all page-table mutations (map/unmap/clone/destroy)
- `heap.c` - `heap_lock` guards first-fit allocator list (split/coalesce)
- `ahci.c` - `ahci_lock` guards per-port DMA command queues + transfer
- `net.c` - `net_lock` (plain, sleeps on ARP/FIN) guards socket table + UDP/TCP engines
- `syscall.c` - per-CPU `smp_cpu_block[GS]` fast path, `sys_dispatch_count` atomic inc
- `kernel.c` - Step 10.2 block: LAPIC timer arm, concurrent user process spawn on APs, telemetry dump
- `build.ps1` - compiles `spinlock.o`, `vmm.o`/`ahci.o` relinked with locks

## 1. Atomic Spinlock Infrastructure (`spinlock.c`)

```c
typedef struct { volatile uint32_t bit; } spinlock_t;   // bit 0 = held

void spinlock_init(spinlock_t* l);              // l->bit = 0
void spinlock_acquire(spinlock_t* l, uint64_t* flags);  // irq_save + lock bts + pause spin
int  spinlock_try_acquire(spinlock_t* l, uint64_t* flags); // one shot, no wait
void spinlock_release(spinlock_t* l, uint64_t flags);     // store 0 + irq_restore

// Plain (no IRQ mask) for locks whose holders sleep (net_lock):
void spinlock_acquire_plain(spinlock_t* l);
void spinlock_release_plain(spinlock_t* l);
```

**Assembly primitive** (`spinlock_acquire`):
```asm
lock btsl $0, %1      # atomic test-and-set bit 0, old value -> CF
setc %0               # CF=0 -> we won (bit was 0)
```
Losers poll `l->bit & 1` with `pause` (test-and-test-and-set).

**IRQ discipline**: every `_acquire` snapshots RFLAGS (`pushfq; pop; cli`) and stores in `*flags`; `_release` restores only if IF was set. This makes critical sections atomic against **both** remote CPUs **and** local IRQs (prevents deadlock when an IRQ handler spins on a lock the preempted task context holds).

**Lock order (global, never invert)**:
```
sched_lock -> proc_lock -> net_lock -> { vmm_lock, heap_lock, pmm_lock, ahci_lock }
                                      -> print_lock (innermost; kprintf never acquires)
```

## 2. Per-CPU Local APIC Timers (`apic.c`)

- `lapic_timer_calibrate()`: runs on BSP once. Programs LVT_TIMER one-shot masked, DIVIDE=16, INIT_COUNT=0xFFFFFFFF, sleeps 100 ms on PIT, reads CUR_COUNT delta → ticks/100ms → period = delta/10 (ticks/10ms). Clamped to [100000, 0x40000000].
- `lapic_timer_init(idx, period)`: installs IDT gate 0xE0 → `lapic_timer_stub` (once), programs DIVIDE=16, LVT = vector|0x20000 (periodic, unmasked), INIT_COUNT=period.
- `lapic_timer_handler()`: `lapic_ticks[cpu]++`, `lapic_w32(EOI,0)`, `if (sched_ready && smp_cur[cpu]) schedule();`

Each CPU (BSP + live APs) runs its own timer interrupt at ~100 Hz, driving preemptive `schedule()` on that CPU only.

## 3. Multi-Core Process Scheduler (`sched.c`)

### Per-CPU Runqueues
```
smp_anchor[cpu]  -> circular task ring (pinned anchor: cpu0=boot task, cpuN=idle[N])
smp_qcount[cpu]  -> member count (under sched_lock)
smp_cur[cpu]     -> currently RUNNING task on this CPU
smp_live_mask    -> bit i set when CPU i has entered schedule()
```

### `schedule()` (per CPU, called from timer ISR or explicit yield)
1. `spinlock_acquire(&sched_lock)`
2. Walk **this CPU's ring** from `cur->next`, find first `TASK_READY` whose `cpu_affinity` allows this CPU
3. If none (only anchor or blocked), try `sched_steal(cpu)`: take one READY unpinned task from the fullest live ring
4. If still none, mark cur `RUNNING` (if was READY), release, return (stay put)
5. Else: `next->state = RUNNING`, `smp_cur[cpu] = next`, `smp_enter_task(next)` (arms TSS.RSP0), release lock
6. `cpu_switch_context(cur, next)` — returns when this task is picked again
7. Re-acquire lock, mark `RUNNING` if resumed as READY, release

### `sched_enqueue(task_t* t)` — load balancing
- If `t->cpu_affinity >= 0`: pinned → home ring
- Else: pick **least-loaded LIVE** CPU (iterates `smp_qcount`), append to tail

### `sched_steal(unsigned cpu)` — work stealing
- Find live victim ring with `qcount > 1` (more than its idle anchor)
- Take first READY unpinned non-anchor task, move to this CPU's tail

### AP Registration / Cleanup
- `sched_add_cpu(cpu, anchor)` — BSP calls as APs come live (anchor = AP's idle task)
- `sched_retire_cpu(cpu)` — re-home survivors to affinity or cpu0, drop anchor (used when AP fails to ack)

## 4. Kernel Main Integration & Testing (`kernel.c`)

After Step 10.1 SMP census:

```c
if (g_apic_cpus > 1 && g_apic_aps_live > 0) {
    period = lapic_timer_calibrate();
    lapic_timer_init(0, period);           // BSP timer

    // Spawn one user process per live AP (pinned via affinity)
    for (i = 1; i < g_apic_cpus && i < 4; i++) {
        test_name = (i==1)?"fork_test.elf":(i==2)?"scan.elf":"sniffer.elf";
        p = process_create_app(test_name, &entry);
        if (p) p->task->cpu_affinity = i;
    }

    sleep_ms(500);  // let APs pick up tasks

    // Telemetry dump
    kprintf("smp_live_mask = 0x%x\n", smp_live_mask);
    for (i = 0; i < g_apic_cpus; i++)
        kprintf("CPU %d: ticks=%llu cur_pid=%u qcount=%u\n",
                i, lapic_ticks[i], smp_cur[i]?smp_cur[i]->pid:0, smp_qcount[i]);
}
```

**Expected serial excerpt (`-smp 4`, all APs live)**:
```
===== Step 10.2 : SMP Spinlocks & Multi-Core Scheduler =====
Step 10.2: BSP LAPIC timer armed (period=1234567, vector=0xE0)
Step 10.2: spawned 'fork_test.elf' pid=103 on CPU 1 (entry=0x400000)
Step 10.2: spawned 'scan.elf' pid=104 on CPU 2 (entry=0x400000)
Step 10.2: spawned 'sniffer.elf' pid=105 on CPU 3 (entry=0x400000)
Step 10.2: Multi-core telemetry after 500 ms:
  smp_live_mask = 0xf (bits 0..3)
  CPU 0: lapic_ticks=52  cur_pid=0  qcount=3
  CPU 1: lapic_ticks=49  cur_pid=103  qcount=2
  CPU 2: lapic_ticks=50  cur_pid=104  qcount=2
  CPU 3: lapic_ticks=48  cur_pid=105  qcount=2
  Total scheduler tasks: 8
  VMM lock contention: OK (spinlocks protecting PMM/VMM/heap/AHCI/proc/net)
Step 10.2: SMP scheduler + LAPIC timers -> PASS
```

## 5. Build & Run

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1   # QEMU -smp 4
```

**QEMU command** (from build output):
```bash
qemu-system-x86_64 -drive format=raw,file=build/lomsourt.img,if=floppy \
    -net nic,model=e1000 -net user -serial stdio -monitor null -smp 4
```

## Verification Checklist

| Item | Expected |
|------|----------|
| `spinlock_acquire` uses `lock bts` + `pause` | ✅ |
| IRQ-safe: `_acquire` masks IF, `_release` restores | ✅ |
| Lock order respected in all call paths | ✅ |
| `lapic_timer_calibrate` runs once on BSP | ✅ |
| Each live CPU arms periodic LAPIC timer | ✅ |
| `lapic_timer_handler` ticks, EOIs, calls `schedule()` | ✅ |
| Per-CPU runqueues (`smp_anchor`, `smp_cur`, `smp_qcount`) | ✅ |
| `schedule()` round-robin on own ring | ✅ |
| Load-balanced `sched_enqueue` (least-loaded live CPU) | ✅ |
| Work-stealing `sched_steal` on idle | ✅ |
| User processes spawn on APs with affinity | ✅ |
| Telemetry shows per-CPU ticks, running PIDs, queue depths | ✅ |
| All prior stages (4.2..9.3) still PASS | ✅ |

## Known Limitations / Follow-ups

- **TLB shootdown**: not yet implemented; `vmm_unmap_page`/`vmm_clear_user_range` only `invlpg` locally. Cross-CPU TLB flush needed for full SMP page-table coherency (future step).
- **Timer calibration**: uses PIT (100 ms) on BSP; assumes invariant TSC not available. Could refine with `CPUID.80000007H:EDX[8]` invariant TSC check.
- **Idle loop**: APs park in `hlt` inside `smp_idle_fn` (scheduled as pinned idle task). No `mwait`/`monitor` yet.
- **IRQ affinity**: IOAPIC not yet used to route device IRQs to specific CPUs; all legacy PIC IRQs (PIT/keyboard) stay on BSP.