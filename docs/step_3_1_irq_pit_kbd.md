# Lomsourt OS - Step 3.1 : Hardware IRQs + 8254 PIT + PS/2 Keyboard

The first **preemptive** layer of the kernel: a full IDT-driven hardware IRQ
framework (vectors 32..47), the 8254 PIT ticking at 100 Hz (`timer_ticks`,
`sleep_ms`), and a PS/2 keyboard driver on IRQ1 with a Set-1 scan-code decoder.
It also surfaces and fixes a latent bug in the 2.4 context switch - the saved
RFLAGS frame memoized IF=0, silently freezing all interrupts once the threads
took over.

---

## 1. Slab from the top: how an IRQ reaches C

```
 8254 CH0 OUT --+                  +--> IRQ0 = IDT vector 32
                 \                /
  8254 PIT  <    master PIC (0x20)      slave PIC (0xA0)
  keyboard 8042 >      |           \      |
               +------+             \    /
                 IRQ1 = IDT 33       +--> IRQ8-15 = vectors 40..47
                 (PS/2 port 1)            (RTC, mouse, IDE, ...)
```

- `pic_remap(0x20, 0x28)` (Step 2.4) moved the PICs OFF exceptions 0..15;
  IRQ0-7 live on vectors 32..39, IRQ8-15 on 40..47.
- `irq_init()` overwrites those 16 IDT gates so they point at the stub block.
- Each stub is **exactly 16 bytes** (`push qword N` + `jmp irq_common_stub`
  + NOP padding), so gate `j` = `irq_stubs_base + 16*j` - no jump table.
- Gate attr `0x8E` = 64-bit **interrupt gate**: the CPU clears IF on entry
  (no nesting) and the closing `iretq` restores every task's IF.

### 1.1 Frame handed to the dispatcher (`irq_regs_t`, irq.c)

| st. offset | register | from |
|-----------:|----------|------|
| `+0`..`+56` | R15 R14 R13 R12 R11 R10 R9 R8 | stub pushed `push r15...r8` |
| `+64`...`+112` | RBP RDI RSI RDX RCX RBX RAX | pushes after the call |
| `+120`     | irq number                              | per-stub `push qword N` |

`irq_common_handler(regs)` reads `regs->irq & 0x0F`, calls the registered
handler (or `NULL`), then EOIs. Dispatcher EOI rules:

```c
if (irq >= 8) outb(0xA0, 0x20);   /* slave first, then master cascade */
outb(0x20, 0x20);                 /* master always (IRQ0-7, or cascade) */
```

EOI is sent **unconditionally** - a spurious/unregistered IRQ is recovered
from instead of wedging the PIC.

---

## 2. 8254 PIT (`pit.c`)

Channel 0 input clock is 1.1931818 MHz. To hit a target frequency program the
16-bit **divisor** `1193182 / Hz`:

| frequency | divisor | bytes to port 0x40 |
|----------:|--------:|--------------------|
| 100 Hz (default) | 11931 (`0x2E9B`) | `0x9B` then `0x2E` |

Command byte `0x36` written to port 0x43 first: channel 0, **lobyte-then-hibyte**
access, **mode 3** (square wave: OUT toggles at the divisor midpoint so IRQ0
pulses exactly `frequency` times per second), binary countdown.

```c
outb(PIT_CMD, PIT_MODE3);                 /* 0x36                        */
outb(PIT_CH0, divisor & 0xFF);            /* low byte first...           */
outb(PIT_CH0, divisor >> 8);              /* ...then high                */
irq_register_handler(0, pit_tick_handler);/* timer_ticks++ per pulse     */
```

`sleep_ms(ms)`: computes `need = (ms*freq + 999)/1000`, loops `hlt` until
`timer_ticks >= target`. Each PIT IRQ wakes the `hlt`; the loop re-checks the
counter (rounds UP so even 1 ms pauses at least one boundary).

---

## 3. PS/2 keyboard (`keyboard.c`)

IRQ1 handler reads a byte from data port `0x60` (which clears the 8042 output
buffer flag) and decodes it with Set-1 tables:

- MAKE/break split: `break = make | 0x80`; shift state tracked from MAKES
  `0x2A`/`0x36` and BREAKS `0xAA`/`0xB6`.
- `0xE0` prefix = extended key (arrows etc.) - accepted and ignored.
- Decoded character is **echoed** `vga_putc(ch)` and mirrored into a small
  printable ring (`keyboard_typed()`) so input is provable even while the
  RR demo scrolls.

```c
keyboard_init() = keyboard_flush()              /* drain boot noise */
                  + outb(0x64, 0xAE)            /* enable PS/2 port 1 */
                  + irq_register_handler(1, keyboard_irq_handler)
```

---

## 4. The bug this step surfaced (and fixed)

`kernel_main` enables IRQs with `sti`, then the PIT proof runs
`sleep_ms(2000)`, then the 2.4 cooperative loop starts. The QEMU `-d int`
log showed ~203 IRQ0 deliveries **during the sleep window and then silence**;
the live VGA froze `T=205` while the A/B threads kept printing. The per-task
`RFLAGS` (via the monitor on a live guest) read `0x97` - **IF was cleared**.

Root cause (`switch.asm`, from 2.4):

```asm
cli                         ; atomicity: mask IRQs while stacks swap
pushfq                      ; <-- saves RFLAGS *with IF=0* !
```

The task frame *should* restore every task with IF enabled
(manufactured frames use `0x202`). Because `pushfq` ran after `cli`, every
real context save recorded IF=0, so after each task's **first** yield `popfq`
resumed it with IF disabled - the whole kernel became interrupt-immune about
200 ms into the RR loop.

Fix - OR the IF bit into the saved frame:

```asm
cpu_switch_context:
    cli
    pushfq
    or qword [rsp], 0x200       ; resume every task with IF set again
    push rbx rbp r12 r13 r14 r15
    ...
```

Together with the interrupt gates this gives the invariant the kernel now
relies on: **every context (boot or thread) runs with IF=1 unless inside an
interrupt handler or an explicit `cli` critical section.**

---

## 5. Driver init order in `kernel_main` (Step 3.1 block)

```
pic_remap(0x20,0x28); pic_mask_all();      // from 2.4 - before any sti
irq_init();        // IDT gates 32..47 -> stubs
pit_init(100);     // 100 Hz, timer_ticks=0, handler on IRQ0
keyboard_init();   // IRQ1 handler + Set1 decoder
pic_unmask(0); pic_unmask(1);
sti;               // first programmatic IF enable
sleep_ms(2000);    // tick-accuracy proof (~200 ticks)
"Type now (3 s window)" -> sleep_ms(3000) -> "Typed: <ring>"
RR boot loop: vga "T=<ticks> typed:<ring>  M A<n> B<n>"
               + every 100 ticks a "System Ticks: n" line
```

---

## 6. QEMU verification (current build: 13 linked objects, images 16896 B)

### 6.1 Preemptive timer keeps flowing through the RR loop

```
T=1303 typed:hi world  M A2815 B2815
T=1303 typed:hi world  M A2816 B2816
  System Ticks: 1304
T=1304 typed:hi world  M A2817 B2817
T=1304 typed:hi world  M A2818 B2818
```

Tick counter advances continuously (~100/s), the `System Ticks:` line is
surfaced every whole second, and the A/B/RR interleave stays intact - IRQ0 is
now delivered preemptively on every task stack without crashing or freezing.

### 6.2 Keyboard decode + echo (QEMU monitor `sendkey`)

```
sendkey h i spc w o r l d ret   ->   every boot line reads "typed:hi world"
```

The window prints prove the wired ring (not just the scatter) saw the input.

### 6.3 Boot section (idle/sleep window, before threads start)

```
===== Step 3.1 : Hardware IRQs + PIT + PS/2 =====
PIT divisor: 11931 (1193182 / 100 Hz, mode 3 square wave)
IRQ0 (PIT) + IRQ1 (PS/2) unmasked; interrupts enabled (sti)
sleep_ms(2000): ticks 1
```

### 6.4 DEMO_FAULT IDT regression (unchanged baseline)

```
*** LOMSURT OS - KERNEL PANIC ***
Divide Error
RIP : 0000000000007E2C    CS : 0000000000000018
SYSTEM HALTED - INTERRUPTS DISABLED
```

---

## 7. Files

- `irq_stubs.asm`  - 16 × 16-byte IDT stubs + `irq_common_stub` save/restore
- `irq.c` / `irq.h` - gate patching, handler table, dispatcher, EOI
- `pit.c` / `pit.h` - PIT divisor math, `timer_ticks`, `sleep_ms`
- `keyboard.c` / `keyboard.h` - Set-1 decode, shift/extended, echo + ring
- `switch.asm`    - IF-preserving context switch (this step's fix)
- `pic.c` / `pic.h` - `pic_mask` / `pic_unmask` added for IRQ-level control
- `kernel.c` / `build.ps1` - 3.1 init block + RR tick/typed readout; wiring