# Lomsourt OS - Step 2.4 : Kernel Threads + Round-Robin Scheduler

Cooperative **kernel threads** with a manually fabricated first frame, a
single assembly context switch, and a circular round-robin run queue. This
document covers the frame layout, the switch procedure, the scheduler queue,
the 8259A pitfall that made it crash intermittently, and the QEMU
verification logs.

---

## 1. Thread control block (`task.h` / `task.c`)

```c
typedef struct task {
    uint64_t  rsp;        /* offset 0 : saved/manufactured stack pointer */
    uint32_t  state;      /* offset 8 : READY / RUNNING / ZOMBIE        */
    uint32_t  ticks;      /*          : times selected by schedule()    */
    uint32_t  pid;
    void*     stack_base;
    struct task* next;    /* singly-linked RR queue                      */
} task_t;
```

Layout rule: **`rsp` MUST be at offset 0**, because `switch.asm` reads and
writes it straight from the `[rdi]` / `[rsi]` registers without knowing the
struct type — the context switch is a pure memory-to-register juggle.

Each thread gets its own 4 KiB stack from `kmalloc` (heap base
`0xFFFF800000000000`). The kernel's own `kernel_main` becomes the **boot
task** (pid 0): its saved context simply lives on the bootstrap stack,
so it participates in the same queue as every spawned thread.

---

## 2. The context switch (`switch.asm`)

`cpu_switch_context(old, new)` — both arguments are `task_t*`:

```asm
cli                       ; no interrupt may land mid-switch
pushfq                    ; save RFLAGS
push rbx rbp r12 r13 r14 r15
mov  [rdi], rsp           ; old->rsp = current stack   (old frame lives on old stack)
mov  rsp, [rsi]           ; inherit the new stack
pop  r15 r14 r13 r12 rbp rbx
popfq                     ; restore IF over the switch boundary
ret                       ; pop RIP -> resume new task
```

### 2.1 Frame layout (relative to the saved `rsp` value)

| Offset | Register      | Manufactured value for a fresh thread |
|--------|---------------|---------------------------------------|
| `+0`   | R15           | `0` |
| `+8`   | R14           | `0` |
| `+16`  | R13           | `0` |
| `+24`  | R12           | `0` |
| `+32`  | RBP           | `0` |
| `+40`  | RBX           | `0` |
| `+48`  | RFLAGS        | `0x202`  (IF set) |
| `+56`  | RIP           | thread entry function |

`task_stack_seed()` builds this 64-byte frame by hand at the top of a fresh
stack, so the same `pop`/`popfq`/`ret` sequence that restores a *running*
task's frame works verbatim for a *never-run* task.

### 2.2 Stack alignment discipline

x86-64 SysV demands `RSP % 16 == 8` at function entry. A `ret` into the
entry is not a `call`, so the entry RSP is pre-selected:

```
top       = stack_base + 4096           (kmalloc payload, 16-aligned)
rsp0      = top - 72                     (64-byte frame + 8 pad)
entry RSP = rsp0 + 64 = top - 8   ≡ 8 mod 16   <-- ABI satisfied
```

---

## 3. Round-robin scheduler (`sched.h` / `sched.c`)

- `sched_init()` — starts the circular list with the static boot task as the
  anchor (pid 0); `current_task` = boot.
- `task_create(fn)` — kmalloc a TCB + stack, set pid/state, seed the frame,
  then `sched_enqueue()` (tail insert). Queue: `boot -> A -> B -> boot`.
- `schedule()` — mark current `READY`, walk `next`, skipping anything not
  `READY` (never selects a `ZOMBIE`), bump `ticks`, set `current_task`,
  call `cpu_switch_context(old, new)`. Returns only when switched back.
- `task_exit()` — mark self `ZOMBIE`, yield; `hlt` only if nobody is ready.

The demo interleaves three tasks on the VGA — `M` from boot, `A<n>` from
thread A, `B<n>` + CRLF from thread B — one triple per RR cycle, counters
retained on the threads' own stacks.

---

## 4. Critical bug found & fixed : the 8259A / IF race

### 4.1 Symptom

Startup was **nondeterministic**: most boots ran the demo forever; some
boots panicked with a **Double Fault** the instant the scheduler started.
The very first frame restore was the same code, so the manufactured frames
were fine — post-crash memory dumps showing "zeroed frames" were just the
exception delivery overwriting the thread's stack.

### 4.2 Root cause

On x86 the 8259A PIC maps IRQ lines to vectors **8..15** — the same slots
as the CPU exceptions. Our step-1.5 IDT installs the *exception* handlers on
those vectors. `popfq` in `cpu_switch_context` is the FIRST time IF is
enabled after boot; the PIT (IRQ0) then fires **vector 8 = our #DF slot**,
so the timer looks exactly like a Double Fault panic. SeaBIOS leaves the PIC
mask register in an indeterminate state, so whether the timer slip was armed
depended on boot timing.

Confirmed in `-d int` traces: `Servicing hardware INT=0x08` at the `popfq`
of `cpu_switch_context`, then a #DF at the following `ret`.

### 4.3 Fix (`pic.h` / `pic.c`)

Early in `kernel_main`, before anything can enable IF:

- `pic_remap(0x20, 0x28)` — ICW1-4 sequence moving the master PIC to vectors
  `0x20..0x27` and the slave to `0x28..0x2F` (canonical offsets above all
  exceptions).
- `pic_mask_all()` — IMR `0xFF` on both PICs, so **no** IRQ is delivered
  until a device driver explicitly unmasks one (future timer/serial steps).

The `#DF` slot (vector 8) is now unreachable by hardware; the IDT keeps
vector 8..15 exclusively for CPU exceptions.

---

## 5. Build pipeline

`build.ps1` adds to the step-2.x set:

```
nasm -f elf64 switch.asm -o switch.o     # context switch, pure assembly
zig cc -c task.c sched.c pic.c           # TCB mgmt, scheduler, PIC remap
link kernel.elf ... switch.o pic.o
```

---

## 6. Verification logs (QEMU)

### 6.1 Main image (`lomsourt_os.bin`)

After the step 2.2 / 2.3 output, the scheduler section prints the three-way
interleave. VGA text RAM sampled after 2 s and 20 s:

```
M A672 B672                  M A9762 B9762
M A673 B673                  M A9763 B9763
M A674 B674                  M A9764 B9764
...                          ...
M A695 B695                  M A9766 B9766
(2 s sample, ~350 cyc/s)     (20 s sample, ~490 cyc/s)
```

- Boot task prints `M `, thread A prints `A<n> `, thread B prints `B<n>` +
  CRLF, each yielding once per round — proof that `rsp` survives the round
  trip on all three stacks (counters live on the thread stacks).
- Same binary booted repeatedly + long-running sample: **no panic** since the
  PIC fix (previously intermittent Double Fault, see section 4).

### 6.2 IDT regression (`lomsourt_os_test.bin`, `DEMO_FAULT`)

```
*** LOMSURT OS - KERNEL PANIC ***
Divide Error
RIP : 0000000000007E2C
CS  : 0000000000000018
RSP 0000000000090000
```

The `#DE` trap still routes through the IDT and dumps the saved frame
unchanged — adding threads + PIC did not disturb earlier memory layout.

---

## 7. Next steps (roadmap)

1. PIT/APIC timer interrupt (needs the pic un-mask of IRQ0 + an IDT gate at
   vector 0x20; enables preemptive `schedule()` and `sleep()`).
2. `task_exit`/cleanup of zombie stacks; an idleness waiter when no task is
   ready.
3. Spinlock/atomic ops for cross-thread shared data.
4. Wait queues / semaphores on top of the scheduler.