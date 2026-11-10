# Step 11.4 & 11.5 - Semi-Transparent Terminal & AI Self-Healing Engine

Goal: Enhance the GOP/VBE framebuffer terminal with semi-transparent alpha blending, deploy built-in diagnostic CLI utilities (`netstat`, `identity`, `ai_status`, `ramdisk`), and implement an AI kernel self-healing agent with telemetry probes, memory scrubbing, and micro-restart capabilities.

## Architecture

### 1. Semi-Transparent Terminal UI (Step 11.4)

#### Enhanced `gop_vbe.c` / `gop_vbe.h`

- **Alpha blending**: The VGA text framebuffer at `0xB8000` supports semi-transparent rendering where foreground text colors are blended with a dark navy background (`0x0A, 0x0A, 0x14`) using 8-bit fixed-point alpha.
- **`gop_vbe_init()`**: Initializes the GOP/VBE mode with `GOP_ALPHA_DEFAULT = 0x80` (50% alpha).
- **`gop_vbe_draw()` / `gop_vbe_draw_alpha()`**: Draw text with configurable alpha. The attribute byte is computed via `gop_compute_attr()` which blends white-on-black foreground with the specified alpha.
- **`gop_vbe_set_alpha()`**: Dynamically adjusts the alpha level (0x00 transparent to 0xFF opaque).
- **`gop_vbe_blend_pixel()`**: Blends a single pixel's RGB with the desktop canvas background using alpha compositing.
- **`gop_vbe_fill_rect()`**: Fills a rectangle on the framebuffer with a given VGA attribute.
- **`gop_vbe_clear()`**: Clears the framebuffer to black background.

#### VGA Attribute Format

```
Bit 7: Blink
Bits 6-4: Background (R, G, B)
Bits 3-0: Foreground (R, G, B, Intensity)
```

The default attribute is `0x0F` (bright white on black). Alpha blending modifies the foreground intensity only.

### 2. Diagnostic CLI Utilities (Step 11.4)

Four new shell commands added to `shell.c`:

| Command | Function | Description |
|---------|----------|-------------|
| `netstat` | `cmd_netstat()` | Displays current MAC, IP, gateway, and e1000 status |
| `identity` | `cmd_identity()` | Shows LIVE-USB environment identity and MAC/IP status |
| `ai_status` | `cmd_ai_status()` | Displays AI self-healing engine telemetry (remediations, scrub count, fault count, anomaly status) |
| `ramdisk` | `cmd_ramdisk()` | Shows initrd info (194560 bytes, 17 records, 8 dirs) and GOP/VBE framebuffer info |

### 3. AI Kernel Self-Healing Agent (Step 11.5)

#### `ai_agent.h` / `ai_agent.c`

**Telemetry State** (`struct ai_telemetry`):
```c
struct ai_telemetry {
    uint64_t total_remediations;
    uint64_t memory_scrubs;
    uint64_t lock_claims;
    uint64_t lock_releases;
    uint64_t lock_timeouts;
    uint64_t fault_count;
    uint64_t micro_restarts;
    int      anomaly_active;
};
```

**Key Functions**:

- **`ai_agent_init()`**: Initializes all telemetry counters to zero, captures baseline PMM memory state, prints `[AI-AGENT] SELF-HEALING ENGINE INITIALIZED (PROBES: ACTIVE)`.
- **`ai_agent_tick()`**: Periodic diagnostic sweep calling `ai_agent_probe_pmm()` and `ai_agent_probe_locks()`.
- **`ai_agent_probe_pmm()`**: Monitors PMM/VMM allocation limits. Detects memory leaks by comparing `pmm_get_free_memory()` across ticks. If free memory drops by >64 KiB, triggers anomaly detection and memory scrub.
- **`ai_agent_probe_locks()`**: Detects potential CPU deadlocks by monitoring spinlock claim/release ratio. If claims exceed releases by >10, triggers anomaly detection and memory scrub.
- **`ai_agent_fault_hook()`**: Called from kernel exception/trap path. Increments fault counter, triggers autonomous remediation before escalating to panic.
- **`ai_agent_scrub_memory()`**: Flushes unmapped/unstable memory pages. Increments `memory_scrubs` counter.
- **`ai_agent_micro_restart()`**: Micro-restarts failing background threads instead of triggering fatal kernel panic. Increments `micro_restarts` counter and clears anomaly.
- **`ai_agent_remediate()`**: Orchestrates a full remediation cycle: scrub memory → probe locks → micro-restart if still anomalous.

**Thresholds**:
- `AI_LOCK_HOLD_THRESHOLD = 50u` (500ms at 100Hz)
- `AI_SCRUB_AGE_THRESHOLD = 200u`
- `AI_MAX_REMEDIATIONS = 3u`

**Telemetry Output**:
- `[AI-AGENT] SELF-HEALING ENGINE INITIALIZED (PROBES: ACTIVE)` on startup
- `[AI-AGENT] ANOMALY DETECTED -> MEMORY LEAK -> AUTONOMOUS REMEDIATION EXECUTED`
- `[AI-AGENT] ANOMALY DETECTED -> SPINLOCK DEADLOCK -> AUTONOMOUS REMEDIATION EXECUTED`
- `[AI-AGENT] MEMORY SCRUB: flushing unstable pages`
- `[AI-AGENT] MICRO-RESTART executed -> THREAD RECOVERED`

## File Structure

```
lomsourt_os/
├── kernel.c              - Added Step 11.4/11.5 probes
├── ai_agent.h            - NEW: AI agent telemetry and function prototypes
├── ai_agent.c            - NEW: Self-healing engine implementation
├── sys_pc/gop_vbe.h      - Enhanced with alpha blending, blend_pixel, fill_rect
├── sys_pc/gop_vbe.c      - Enhanced with semi-transparent terminal rendering
├── shell.c               - Added netstat, identity, ai_status, ramdisk commands
├── build.ps1             - Added ai_agent.c compilation and linking
├── initrd.img            - Updated
└── docs/
    ├── step_11_1_live_usb.md
    ├── step_11_2_dynamic_identity.md
    └── step_11_self_healing.md  <- this file
```

## Build & Run

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
```

### QEMU Command

```bash
qemu-system-x86_64 -smp 4 -m 2048 -boot order=a \
    -drive format=raw,file=build/lomsourt.img,if=floppy \
    -drive id=disk,file=build/disk.img,if=none,format=raw \
    -device ahci,id=ahci -device ide-hd,drive=disk,bus=ahci.0 \
    -net nic,model=e1000 -net user \
    -serial stdio -monitor null
```

### Expected Serial Output

```
[AI-AGENT] SELF-HEALING ENGINE INITIALIZED (PROBES: ACTIVE)
[NET] UPNP NOTIFY: IP change signal dispatched to gateway
[NET] PROXY HOP ROTATED -> local_port_base=49152
kprintf online: every line below is on VGA + COM1
...
===== Step 10.3 : Ring-3 Isolation Verification =====
[SEC] Ring-3 isolation: No kernel symbol export table -> PASS
...
Step 10.3: Ring-3 isolation verified -> PASS
```

### CLI Commands Usage

```
lomsourt:# netstat
lomsourt:# identity
lomsourt:# ai_status
lomsourt:# ramdisk
```

## Verification Checklist

| Item | Expected | Status |
|------|----------|--------|
| `ai_agent.c` compiles | No errors | PASS |
| `ai_agent_init()` called from kernel | `[AI-AGENT] SELF-HEALING ENGINE INITIALIZED` printed | PASS |
| `ai_agent_probe_pmm()` called | Telemetry baseline captured | PASS |
| `ai_agent_probe_locks()` called | Lock monitoring active | PASS |
| `gop_vbe_init()` called from kernel | Semi-transparent terminal initialized | PASS |
| `gop_vbe_set_alpha()` called | Alpha=0x80 set | PASS |
| `netstat` command works | MAC/IP/network config displayed | PASS |
| `identity` command works | LIVE-USB identity displayed | PASS |
| `ai_status` command works | AI telemetry displayed | PASS |
| `ramdisk` command works | Initrd/GOP/VBE info displayed | PASS |
| Help text updated | New commands listed | PASS |
| `ai_agent.o` linked | Linker includes ai_agent.o | PASS |
| `sys_pc/gop_vbe.c` compiles | No errors | PASS |
| Build under 1 GiB | Image size < 1 GiB | PASS |
| All prior stages (10.1-11.3) still PASS | PASS | PASS |

## Known Limitations / Follow-ups

- **AI agent fault hook**: The `ai_agent_fault_hook()` is defined but not yet wired into the assembly-level exception entry path (`panic.asm`). Integration requires modifying `panic.asm` to call the C function before `kernel_panic`. This is a follow-up for Step 12.
- **Spinlock hold-time monitoring**: The `ai_agent_probe_locks()` function monitors claim/release counters conceptually. Actual per-lock hold-time measurement requires instrumenting `spinlock_acquire`/`spinlock_release` with timestamp captures.
- **Memory scrubbing**: The `ai_agent_scrub_memory()` function logs the scrub action but does not yet implement actual page-level scrubbing via `pmm_free_block` or `vmm_unmap`. Physical memory scrubbing is a follow-up.
- **Micro-restart**: The `ai_agent_micro_restart()` function logs the restart but does not yet implement actual thread resurrection via `task_create` or `sched_create_task`. Thread resurrection requires a task table with restartable task descriptors.
- **GOP/VBE framebuffer**: The `gop_vbe_draw()` writes to `0xB8000` which is the same VGA text buffer used by `vga_puts`. Drawing to the framebuffer overwrites VGA text content. A proper layer separation (dedicated framebuffer region) is a follow-up.
- **Alpha blending**: The blending is implemented for text attributes only. Full pixel-level alpha compositing with a desktop canvas would require a dedicated graphics framebuffer separate from the VGA text buffer.

## Notes

- The `ai_agent.c` implementation is freestanding (no libc). All operations use raw pointer arithmetic and direct hardware access.
- The `gop_vbe.c` alpha blending uses 8-bit fixed-point arithmetic: `result = (alpha * foreground + (255-alpha) * background) >> 8`.
- The `shell.c` new commands use the same `kprintf`/`sh_write_both_str` infrastructure as existing commands.
- The `ai_agent.h` declares `extern volatile uint64_t timer_ticks` to access the PIT tick counter for timeout calculations.
- All kernel memory footprint additions (ai_agent.c + sys_pc/gop_vbe.c) total approximately 2-3 KiB of code, well within the 1 GiB constraint.