# Step 5.1 - Interactive Kernel Shell & CLI (evidence & design notes)

## Summary

The kernel now boots into a real **interactive command shell** on top of the
preemptive scheduler.  The task that used to spin as a third worker
(`worker_boot`) instead becomes the shell task: it polls **two** input sources
and dispatches built-in commands, all while the 100 Hz PIT keeps preempting it
so the two CPU-bound workers round-robin beside it the whole session.

```
input path                editor                 dispatcher
PS/2 IRQ1 -> scancode     line_editor(c, SRC)    csh_run(line)
        -> Isr decodes    (256 B buffer,         (tokenize -> help/clear/
        -> VGA echo       Backspace edits,       ls/cat/mem/exec/reboot)
        -> FIFO push      Enter flushes)
COM1 RX  -> serial_getc() (LSR.bit0 poll)
        -> (never stems)  socket/chardev feed    shell_run() polls + executes
```

Evidence captured in this step (two independent input-path recordings):

- **`serial_step51_shell.log` (41,822 B)** - serial RX path.  The kernel's
  COM1 is attached to a TCP chardev socket; a host client waits for the
  `lomsourt:# ` prompt, then `help / ls / ls docs / cat hello.txt /
  cat cfg/system.conf / mem / exec user_app.elf / reboot`.  Every command
  runs; `exec` reports `dispatch=3 -> PASS` and `reboot` pulses the 8042 and
  QEMU (`-no-reboot`) shuts down.  The transcript also shows the `[A]/[B]`
  workers interleaving with the shell - proof the preemptive RR keeps running
  around the CLI.
- **`serial_step51_kb.log` (24,610 B)** - PS/2 keyboard path.  With serial
  redirected to a file, QEMU monitor `sendkey` steps type the same commands
  through the **guest's PS/2 port**: the IRQ1 handler echoes each glyph onto
  VGA, feeds the shell FIFO, and the editor's serial echo reproduces the typed
  text on COM1 (`h e l p`, `m e m`, `r e b o o t` are visible in the byte
  stream), after which the command output follows.
- No regression: `Step 4.2 / Step 4.3` still `PASS` in both logs (exit
  code `42`, marker `0x1337`), the three ELF dispatches are intact, and the
  DEMO_FAULT regression image still parks the machine at `v=00, IP=0x7e2c`.

## What was built

### `shell.h`, `shell.c` - the CLI itself

- `SHELL_LINE_MAX 256` byte line buffer, single-task ownership (the boot
  task), so no locking;
- `shell_init()` prints a banner and the first prompt; `shell_run()` is the
  never-returning poll loop;
- `line_editor(int c, int src)` - one decoded byte in, echo + buffer update.
  `src` (`SRC_KEYBOARD`/`SRC_SERIAL`) records **which sink already echoed the
  byte** so a byte is never printed twice to the same sink:
  - keyboard printables are VGA-echoed by the IRQ1 ISR (Step 3.1) and echoed
    to serial here; serial printables are echoed here to both sinks;
  - `'\b'`/`0x7F` erases the last glyph (ISR calls the new `vga_backspace()`
    for keyboard; the editor also emits `"\b \b"` to serial);
  - `'\n'`/`'\r'` echoes the line-break, executes, resets, prints a new prompt;
- `csh_run(char* line)` - a 3-token space tokenizer plus the command table;
- `shell_run()` drains both input queues in one pass then `hlt`s; the 100 Hz
  PIT wakes it, so preemption stays the master clock.

### `keyboard.c/h` - decoded-keystroke FIFO

The ISR keeps its existing VGA echo (now with a real `vga_backspace()` for
scan 0x0E instead of painting a control glyph) and additionally pushes every
decoded non-zero byte - printable, `'\b'`, `'\n'` - into a 128-byte ring
(`s_fifo`).  `keyboard_read()` returns one byte or `-1`; on overrun the oldest
byte is dropped so a fast typist can never stall the ISR.

### `serial.c/h` - polling RX

`serial_getc()` gates the read on LSR bit 0 (Data Ready) and returns the byte
from the RBR, or `-1`.  The 16550 stays interrupt-free (`IER == 0`); the
shell's drain-while-available loop empties the 14-byte RX FIFO long before it
can overflow.

### `vga.c/h` - `vga_backspace()`

`vga_backspace()` moves the cursor one cell left (wrapping up to the previous
line) and blanks the cell - the BIOS keyboard-semantics echo for `'\b'`, and
the piece that keeps the VGA text buffer free of control-cell garbage while
editing.

### `kernel.c` - boot task becomes the shell

The tail of `kernel_main` now does:

```
ta = task_create(worker_a);
tb = task_create(worker_b);
pic_unmask(1);
...
shell_init();
shell_run();      /* never returns: boot task = shell, still preempted */
```

`worker_boot()` is gone; the header comment documents the role swap.

### `build.ps1`

`shell.c` compiled, `shell.o` linked, and added to the cleanup list;
`kernel.bin` grows from 32200 to **36904 bytes (73 sectors)**.

## Input-editing details worth keeping

- **Echo is inherently mirror-sync, not double-echo**: each physical source is
  echoed to each sink exactly once, so the VGA console and the serial window
  stay identical even with both inputs live at once.
- **Type-ahead is safe**: because execution flushes at Enter *inside* the
  drain loop, a pasted multi-line block (`help\nls\n`) executes line by line;
  a quick second line simply lands in the next prompt.
- **Worker noise is evidence, not a bug**: `[A]/[B]` counter lines interleave
  with `lomsourt:# ` prompts in the transcripts precisely because the shell
  task is itself preemptible - the point of the milestone.

## Command reference (as built)

| command | behaviour |
| --- | --- |
| `help` | prints the command table |
| `clear` | `vga_clear()` |
| `ls [<path>]` | VFS `readdir` walk; prints type (`d`/`r`), raw mode number (0755 shows as 493), size, name |
| `cat <file>` | VFS `read` in 128-byte chunks; only `\n \r` + printable reach the console |
| `mem` | PMM total/used/free MiB + heap free bytes/blocks |
| `exec <elf>` | `elf_load_file` + `switch_to_user`; prints `PASS`/`FAIL` from the exit code/marker contract; also reports ticks + dispatch count |
| `reboot` | `outb(0x64, 0xFE)` 8042 warm reset |

## Verification / how to replay

Serial-RX run (primary evidence):

```
qemu-system-x86_64 -drive format=raw,file=lomsourt_os.bin,if=floppy ^
  -serial chardev:s0 -chardev socket,id=s0,host=127.0.0.1,port=43001,server=on,nowait ^
  -display none -no-reboot
```

connect a TCP client, wait for `lomsourt:# `, then feed the eight commands of
`serial_step51_shell.log`.  The 4.2 embedded payload keeps ring 3 alive for
its (deliberate) delay loop, so a boot takes tens of seconds under TCG before
the prompt appears - wait for it.

PS/2 run:

```
qemu-system-x86_64 -drive format=raw,file=lomsourt_os.bin,if=floppy ^
  -serial file:serial_step51_kb.log -monitor tcp:127.0.0.1:43002,server,nowait ^
  -display none -no-reboot
# then, in the monitor:
sendkey h ; sendkey e ; sendkey l ; sendkey p ; sendkey ret
sendkey m ; sendkey e ; sendkey m ; sendkey ret
sendkey r ; sendkey e ; sendkey b ; sendkey o ; sendkey o ; sendkey t ; sendkey ret
```

## Files touched

- new: `shell.h`, `shell.c`, `docs/step_5_1_kernel_shell.md`
- `keyboard.c/h`, `serial.c/h`, `vga.c/h` - input plumbing
- `kernel.c` - boot-task role swap
- `build.ps1` - `shell.o` wiring
- evidence: `serial_step51_shell.log`, `serial_step51_kb.log`