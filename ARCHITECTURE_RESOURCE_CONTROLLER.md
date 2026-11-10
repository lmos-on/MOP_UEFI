# MOP OS - Absolute Resource Controller Architecture

This document describes the three-phase resource controller subsystem that
transforms the kernel from a cooperative, monolithic GUI loop into a
preemptive, quota-enforced, Ring-0-dictator microkernel-style executive.

> **Guiding principle:** The kernel (Ring 0) is the absolute dictator over
> CPU time, RAM, and hardware interrupts. The GUI and all applications run
> in isolated Ring 3 and request resources exclusively through validated
> system calls. No task may monopolize the CPU or RAM.

---

## Phase 1: Absolute Memory Management

### 1.1 Physical Memory Manager (PMM)

**File:** `pmm_enhanced.h` / `pmm_enhanced.c`

The PMM tracks every byte of physical RAM using a two-tier allocator:

| Tier | Granularity | Purpose |
|------|-------------|---------|
| Bitmap | 4 KiB page | Tracks whether each page is managed (usable RAM) or unmanaged (reserved/ACPI/NVS/bad). |
| Buddy allocator | 2^order pages (4 KiB .. 4 MiB) | Power-of-2 contiguous runs for drivers, page tables, large allocations. |

**E820 parsing:** At boot, the bootloader's INT 0x15 EAX=0xE820 memory map is
passed to `pmm_enhanced_init()`. Every usable range is inserted into the buddy
pool; all other ranges stay reserved. A compiled-in default map (QEMU 128 MiB)
is used when no bootloader map is available.

**Buddy algorithm:** Each free page is a head of an order-0 block in an
intrusive singly-linked list (`g_buddy_free_lists[0]`). Allocation searches
upward for the smallest order >= request, splits the block down to the exact
order, and inserts intermediate halves back into their order lists. Free
coalesces with the buddy at each order (XOR page index with 1<<order) up to
`PMM_BUDDY_MAX_ORDER` (10 = 4 MiB max run).

**Per-page metadata:** One bit per page in `g_buddy_bitmap` marks whether the
page is in the buddy pool. Allocated pages store their order in the first 8
bytes of the frame (so `free` knows the block size). Free pages use those 8
bytes as the intrusive list `next` pointer — no extra memory overhead.

### 1.2 Virtual Memory Manager (VMM)

**File:** `vmm_enhanced.h` / `vmm_enhanced.c`

x86_64 4-level paging (PML4 -> PDPT -> PD -> PT) with 4 KiB pages.

**Permission model (Ring 0 vs Ring 3):**
- `PTE_KERNEL_RW` = Present | Read/Write (supervisor only)
- `PTE_USER_RW`   = Present | Read/Write | User (ring 3 accessible)
- `PTE_USER_RX`   = Present | User (execute, no write — for code segments)

Every PTE walk checks the U/S bit at each level; a CPL-3 access to a
supervisor-only page triggers #PF.

**Copy-on-write (COW):** The `PTE_COW` bit (software bit 9 in the PTE) marks
pages shared between parent and child after `fork()`. The first write triggers
#PF; `vmm_cow_fault()` allocates a private frame, copies the page, and remaps
it as private `PTE_USER_RW`. Page reference counts (`page_ref_inc/dec`)
track sharing so frames are freed only when the last mapping disappears.

### 1.3 Kernel Heap

**File:** `heap.c` (unchanged) + quota integration via `resource_charge_ram`.

The existing first-fit allocator with 16-byte alignment and coalescing is kept.
Each `pmm_alloc_page` call from `kmalloc` now routes through
`resource_charge_ram()` so the kernel's own allocations are charged against the
allocating task's quota.

---

## Phase 2: Preemptive Multitasking & APIC Scheduler

### 2.1 Timer Source: Local APIC Timer

**File:** `apic.c` + `sched_preempt.c`

The Local APIC timer fires at 1000 Hz on every CPU. It replaces the PIT as the
preemption source. The PIT remains for `sleep_ms()` and legacy ticks.

Timer vector: `0xE0` (LAPIC_TIMER_VECTOR). Installed via `irq_install_vector()`.
Armed via `lapic_timer_init()` in `apic.c`.

### 2.2 Task Control Block (TCB)

**File:** `sched_preempt.h`

```c
typedef struct task {
    uint64_t rsp;          /* +0 : saved stack pointer (frame base)      */
    uint8_t  state;        /* +8 : READY / RUNNING / ZOMBIE / ...      */
    uint32_t pid;          /* +16                                        */
    uint64_t ticks;        /* +24 : times scheduled                      */
    void*    stack_base;   /* +32 : kernel stack                         */
    struct task* next;     /* +40 : MLFQ linkage                         */
    uint64_t cr3;          /* +48 : PML4 root (address space)            */
    uint64_t kstack_top;   /* +56 : TSS.RSP0 while running               */
    uint64_t u_rsp, u_rip, u_flags; /* +64-80 : user context                  */
    uint8_t  has_user;     /* +88 : Ring 3 task flag                     */
    void*    proc;         /* +96 : owning process                       */
    uint8_t  mlfq_level;   /* +104: priority level (0=highest)           */
    uint64_t quantum_left; /* +112: ticks remaining this quantum         */
    uint64_t cpu_time_ns;  /* +120: cumulative CPU time                  */
    int      cpu_affinity; /* +136: pinned CPU or -1                     */
    uint8_t  parked;       /* +144 */
    cpu_state_t ctx;       /* +152: full GPR + FPU state                 */
    /* Resource quotas (Phase 3): */
    uint64_t ram_pages_max;   /* +664 */
    uint64_t ram_pages_used;  /* +672 */
    uint64_t cpu_quota_ns;    /* +680 */
    uint64_t cpu_used_ns;     /* +688 */
} task_t;
```

`cpu_state_t` saves all 16 GPRs + RFLAGS + RIP + 512-byte FPU/SSE state
(XSAVEOPT format). This guarantees a preempted task resumes exactly as if no
time passed.

### 2.3 Scheduler: Multi-Level Feedback Queue (MLFQ)

**File:** `sched_preempt.c`

Four priority levels. New tasks start at level 0 (highest).

| Level | Quantum | Typical workload |
|-------|---------|------------------|
| 0 | 1 ms | Interactive (GUI, shell) |
| 1 | 4 ms | Normal user apps |
| 2 | 16 ms | Background tasks |
| 3 | 64 ms | CPU-bound / low priority |

**Promotion/demotion rules:**
- Task uses full quantum → demote one level (CPU-bound).
- Task yields or blocks on I/O → promote one level (interactive).
- New tasks → level 0.

**Preemption:** On every LAPIC timer tick, `schedule_preempt()` saves the
current task's full state, decrements its quantum, and picks the highest
priority READY task. A context switch via `switch_task.asm` swaps stacks and
registers. The preempted task is re-queued at the tail of its level.

### 2.4 Context Switch Assembly

**File:** `switch_task.asm`

Saves all registers (including XSAVEOPT FPU state) into the old task's
`cpu_state` frame, switches RSP to the new task's frame, restores all
registers, and returns to the new task's RIP via a return-address slot
trick. CR3 is switched before the stack swap so the new task's page tables
are active.

---

## Phase 3: Resource Quotas & GUI Integration

### 3.1 Resource Quota Controller

**File:** `resource.h` / `resource.c`

Every process has a `resource_control_t` with hard quotas and running usage:

```c
typedef struct resource_quota {
    uint64_t ram_pages_max;    /* 0 = unlimited */
    uint64_t cpu_quota_ns;     /* per-second CPU budget (0 = unlimited) */
    uint64_t max_fds;
    uint64_t max_events;
} resource_quota_t;
```

**Enforcement points:**
- **RAM:** `pmm_alloc_page()` → `resource_charge_ram()`. If the task would
  exceed `ram_pages_max`, allocation fails (returns NULL). The GUI cannot
  allocate more memory than its quota.
- **CPU:** At each quantum end, the scheduler calls `resource_charge_cpu()`.
  If `cpu_time_ns > cpu_quota_ns` for the current 1-second period, the task is
  throttled: demoted to MLFQ level 3 (lowest priority).
- **Reset:** `resource_reset_cpu_period()` zeroes CPU usage once per second.

### 3.2 GUI Refactoring: From Monolithic Loop to Ring 3 Process

**Before (Ring 0, monolithic):**
```c
void gui_task(void) {
    for (;;) {
        gui_update();       /* polls mouse_read() directly       */
        schedule();         /* cooperative yield only            */
    }
}
```
Problems: GUI polls hardware directly, cannot be preempted mid-frame, no RAM
quota, no CPU budget, runs at CPL 0 with unrestricted hardware access.

**After (Ring 3, event-driven, quota-controlled):**

```
IRQ12 (mouse) ──▶ event_queue_push() ──┐
IRQ1  (keyb) ──▶ event_queue_push() ──┼──▶ sys_event_wait() ──▶ GUI server
                                      │     (Ring 3 process)
gui_draw_rect() ──▶ sys_gui_draw() ──┘        (quota-checked by kernel)
gui_move_cursor() ──▶ sys_gui_cursor() ───────┘
```

**Files:** `event_queue.h` / `event_queue.c`, `gui_server.h` / `gui_server.c`

The GUI server is a user process (`gui_server_main()`) with its own address
space (PML4 slot 0). It communicates with the kernel exclusively through
syscalls:

| Syscall | Purpose | Kernel mediation |
|---------|---------|------------------|
| `SYS_EVENT_WAIT` | Block for input | Puts task in BLOCKED state; wakes on IRQ event |
| `SYS_EVENT_POLL` | Non-blocking input check | Copies from ring buffer to user buffer |
| `SYS_GUI_DRAW` | Draw rectangle | Kernel validates coords, writes VBE |
| `SYS_GUI_CURSOR` | Move cursor | Kernel updates cursor position |
| `SYS_GUI_SYSMON` | Update sysmon | Kernel renders resource bar |
| `SYS_GET_QUOTA` | Read own quota | Returns resource_control_t |
| `SYS_SET_QUOTA` | Lower own quota | Can only reduce, never increase |

**New syscall numbers:** 30-37 (see `syscall_ext.h`).

### 3.3 Event Queue (Lock-Free Ring Buffer)

**File:** `event_queue.h` / `event_queue.c`

Single-producer (IRQ handler) / single-consumer (GUI task) ring buffer with
256 slots per device (mouse + keyboard). No spinlock: head is written only by
the producer, tail only by the consumer. x86-64's strong memory ordering plus
compiler barriers provide sufficient synchronization.

Event record (`event_t`, 32 bytes):
```c
typedef struct event {
    uint32_t type;        /* EV_MOUSE_MOVE, EV_MOUSE_BTN, EV_KEY_PRESS, ... */
    uint32_t timestamp;   /* sched_ticks                                      */
    union { ... } data;   /* dx/dy/buttons or scancode or resize dimensions   */
} event_t;
```

---

## Boot Integration (kernel_main)

The following sequence replaces the old cooperative GUI startup:

```c
// 1. Initialize enhanced PMM from E820 map
pmm_enhanced_init(e820_map, e820_count, NULL);

// 2. Initialize preemptive scheduler (LAPIC timer 1000 Hz)
sched_preempt_init();
sched_register_lapic_timer();   // install vector 0xE0 handler

// 3. Initialize resource controller
resource_controller_init();

// 4. Create the GUI as a Ring 3 user task
task_t* gui_task = task_create_user(
    gui_server_entry,           // Ring 3 entry point
    USER_STACK_TOP,             // user stack
    USER_CODE_VA,               // user entry (0x400000)
    gui_cr3                     // GUI's private PML4
);
resource_attach(gui_task, &(resource_quota_t){
    .ram_pages_max = 64,   /* 256 KiB max RAM for GUI */
    .cpu_quota_ns  = 50000000, /* 50 ms CPU per second */
    .max_events    = 256,
});

// 5. Enable interrupts (sti) — LAPIC timer now preempts all tasks
__asm__ volatile ("sti");
```

---

## Files Summary

| File | Phase | Purpose |
|------|-------|---------|
| `include_paging.h` | 1 | PTE constants, flags, index macros |
| `pmm_enhanced.h/.c` | 1 | E820 parsing + buddy allocator |
| `vmm_enhanced.h/.c` | 1 | COW, per-process PML4, Ring 0/3 permissions |
| `sched_preempt.h/.c` | 2 | MLFQ scheduler, LAPIC timer, task quotas |
| `switch_task.asm` | 2 | Full-state context switch (GPR + FPU) |
| `resource.h/.c` | 3 | Quota tracking & enforcement |
| `event_queue.h/.c` | 3 | Lock-free ring buffer for GUI input |
| `syscall_ext.h` | 3 | New syscall numbers (30-37) |
| `syscall_dispatch_ext.c` | 3 | Syscall handlers for GUI/events |
| `gui_server.h/.c` | 3 | Ring 3 GUI server reference implementation |
