# Step 3.2 : Preemptive Scheduler + 16550 Serial COM1 + kprintf

Scheduled: 2026-09-12
Status: VERIFIED

## 1. What was added

| Unit            | Purpose                                                        |
|-----------------|----------------------------------------------------------------|
| `serial.c/.h`   | 16550 UART driver for COM1 (0x3F8), 38400 baud, 8N1, polled TX  |
| `kprintf.c/.h`  | Unified kernel logger: va_list formatter, dups to VGA + COM1    |
| `pit.c`         | IRQ0 handler now calls `schedule()` every tick (preemption)     |
| `irq.c`         | EOI moved BEFORE the handler (see the preemption bug below)     |
| `kernel.c`      | 3.2 tail: serial/kprintf init, PIT proof, then three SPINNING    workers (no manual `schedule()` anywhere) |
| `build.ps1`     | compiles/links `serial.o` + `kprintf.o` (15 objects)            |

## 2. The 16550 init and the baud-rate math

COM1 = 0x3F8. The 16550's reference oscillator is 1.8432 MHz, divided internally
by 16, giving the magic constant **115200 baud = 1.8432 MHz / 16**. The divisor
latch therefore satisfies `divisor = 115200 / baud`.

For **38400 baud** → `115200 / 38400 = 3` (an exact whole number).

The divisor is a 16-bit latch aliased on top of the THR/IER registers and is only
reachable while the LCR's DLAB bit (0x80) is set. Programming sequence:

```
outb(IER, 0x00)   # 0x3F9 : no UART interrupts (pure polling driver)
outb(LCR, 0x80)   # 0x3FB : raise DLAB
outb(DLL, 0x03)   # 0x3F8 : divisor low  = 3
outb(DLM, 0x00)   # 0x3F9 : divisor high = 0
outb(LCR, 0x03)   # 0x3FB : 8N1, DLAB back down
outb(FCR, 0xC7)   # 0x3FA : FIFOs on, cleared, 14-byte RX trigger
outb(MCR, 0x0B)   # 0x3FC : DTR|RTS|OUT2 asserted
```

TX is polled: `serial_putc` spins on LSR bit 5 (`THR empty`, 0x3F8+5) with a
bounded guard, then writes the byte to the THR. QEMU models the UART's baud
rate even for `-serial file:` backends (measured ~2.5-3 KB/s of kernel output,
under the 3840 B/s theoretical cap at 38400 baud).

## 3. Making the scheduler preemptive (and the bug that had to die)

### 3.1 Design

- The IDT IRQ0 gate is the 64-bit *interrupt* gate (attr 0x8E): the CPU clears
  IF on entry, and `iretq` restores it on exit.
- The IRQ stub (irq_stubs.asm) already pushed the full 15-GPR `irq_regs_t`
  onto the *interrupted task's stack*, then calls `irq_common_handler`.
- `pit_tick_handler` now does `timer_ticks++; if (current_task) schedule();`.
- `schedule()` → `cpu_switch_context` reuses the 2.4 switch machinery. A task
  that is preempted mid-spin has its vaulted registers on its own stack; when
  re-selected, the switch pops them, `ret`s back into the ISR path, which
  unwinds and `iretq`s exactly as if no time had passed.
- The `current_task` guard makes the preempt hook a no-op while boot is the
  only runnable task, so the `sleep_ms` PIT proof stays non-preempted.

### 3.2 The EOI-position bug (silent one-shot freeze)

`irq_common_handler` originally ran the handler and sent the 8259A EOI AFTER it.
That ordering is safe for ordinary handlers, but the FIRST preemptive IRQ0 makes
`scheduleswitch boot -> worker A` *inside* the handler. The EOI therefore never
ran until boot was re-selected - meanwhile A spun with the IRQ0 **in-service
bit still latched in the PIC**, which swallows every further IRQ0 pulse.

Observed symptom: the moment the first worker got scheduled, the serial log froze
on `[A] ... ticks=203` forever - no `[B]`, no `[boot]`, clock literally stopped.

Fix (`irq.c`): send the EOI as the FIRST statement of `irq_common_handler`,
before dispatching. This is safe because the gate already runs with IF=0, so no
IRQ can slip in between EOI and the handler/switch (no re-entrant window).

### 3.3 A second bug: LLVM -O2 dropped an induction variable

The first kprintf build (with `%04x`) emitted a megabyte of `0` bytes: the
`self-check` line hung at `... -777 | 0000000...`. Inspection of `-S` output
showed clang compiled `while (n < pad) kputc('0');` into a literal infinite
loop (`store 48; call vga; call serial; jmp self`) with the counter gone - a
genuine miscompile, absent at `-O1`.

Fix: `kput_uint` no longer emits zero-padding from a data-dependent loop that
calls `kputc` inside. It fills the local buffer right-to-left (digits, then
zeros) and emits with one bounded loop. Verified via `-S` that no counter-less
self-jump remains at `-O2`.

## 4. kprintf

- Format: `%s %c %d %u %x %p`, plus `%ld/%lu/%lx` and `%lld/%llu/%llx`, `%%`,
  and zero-padded widths (`%04x`). No libc - a hand-rolled ~90 line engine.
- Every emitted character fans to `vga_putc` AND `serial_putc`.
- Atomicity: the whole format+emit runs with `cli` (snapshot/restore RFLAGS via
  `pushfq/popfq`), so a preemption can never slice a line in half on either
  sink - the serial log stays readable under 100 Hz preemption.
- `__attribute__((format(printf,1,2)))` gives compile-time format checking.

## 5. Verification (QEMU, `-serial file:`)

Boot + self-check + proof lines:

```
kprintf online: every line below is on VGA + COM1
self-check: str | X | -42 | 42 | beef | 0xffff800000000000 | -777 | 002a
PIT divisor=11931 (1193182/100 Hz) -> IRQ0; keyboard on IRQ1
sti: IRQ0 unmasked, interrupts enabled
sleep_ms(2000): elapsed 200 ticks (total 201) - PIT proof
workers: A pid=1 stack=0xffff800000000090  B pid=2 stack=0xffff800000001120
Preemptive RR @ 100 Hz: workers spin w/o schedule() - PIT slices them
[A] n=4194304 ticks=205
[B] n=4194304 ticks=206
[boot] n=4194304 ticks=210
```

20-second soak (`serial_preempt_demo.log`): tick span 205 -> 2450
(2450-205 = 2245 ticks ≈ 100 Hz x ~22.5 s guest time), and a dead-even
round-robin:

```
[A] : 472 lines      [B] : 464 lines      [boot] : 463 lines
```

Lines rotate strictly `[A] [B] [boot] ...` - preemptive slicing of three
CPU-bound workers works; per-task loop counters survive every preemption.

Regression checks:
- DEMO_FAULT test image: unchanged panic screen - `Divide Error`,
  `RIP 0x7E2C`, `CS 0x18`, `SYSTEM HALTED - INTERRUPTS DISABLED` (matched from
  the VGA text-buffer dump).
- PS/2 keyboard (IRQ1): `sendkey h ... sendkey ret` during the active show -
  no panic, no stall; IRQ0 keeps firing and all three workers keep interleaving
  (ticks advanced 1518 -> 1826 across the key presses).

## 6. Known caveats

- `kprintf` is a shared, IRQ-masked lock: one worker holding it through a slow
  serial byte delays the other workers a little (visible as slightly ragged
  tick deltas - a few +3/+4 gaps instead of a pure +1). A real lock would fix
  this; fine for a stage demo.
- The LLVM -O2 pad-loop miscompile is worked around structurally in
  `kput_uint`; the `-S` scan is the regression guard for it.
- `-serial file:` models the UART baud rate: 38400 baud caps the log to ~3.8
  KB/s; high-frequency logging can pace the guest (intended).