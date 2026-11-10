# Step 8.2 — Raw Sockets & Packet Sniffer

Goal: promiscuous Layer-2 capture for Ring 3. The kernel extends the
Step 8.1 socket table with `AF_PACKET (17)` / `SOCK_RAW (3)` backed by a
global frame ring fed from the RX path; `/bin/sniffer` (spawned by the
shell `sniffer <count>` command) decodes each captured Ethernet frame
(MAC, ARP/IP, ICMP/TCP/UDP, hex/ASCII payload) entirely through
syscalls 20..24.

## 1. Kernel (`syscall.c` / `syscall.h`, `net.c`)

- `sock_raw_tap(frame, len)` (`syscall.c`, declared in `syscall.h`):
  copies one incoming frame into a 16-slot × 1600 B static ring
  (`s_raw_buf/s_raw_len`, `s_raw_head` = lifetime frame counter).
  Called from `net_receive()` (`net.c`) *before* ethertype demux, so RAW
  sockets see everything `e1000_poll_rx()` delivers — ARP, IPv4
  (ICMP/TCP/UDP), and ethertypes the stack itself ignores. Truncates at
  1600 B (documented). Runs under `irq_save()` (tap executes inside the
  poll path, possibly with IF already clear — the guard nests safely).
- `do_socket()`: additionally accepts `(AF_PACKET, SOCK_RAW)`. New RAW
  fds snapshot `raw_next = s_raw_head` (only frames from now on).
- `ksocket_t` gains `raw_next`: a per-socket read cursor (sequence
  number), so N simultaneous sniffers each receive every frame —
  no fan-out loss, no cross-talk.
- `do_connect()` on RAW = no-op `0` (connectionless); `do_send()` on
  RAW = `-1` (capture-only, no raw TX — stated in `libc/socket.h`).
- `do_recv()` on RAW: pumps `e1000_poll_rx()` + `tcp_poll()` like every
  other kind (a wait loop with no polling watches a ring that never
  drains), then delivers the frame at the socket cursor (truncated to
  the user buffer when smaller), advances the cursor. Empty = `-1`
  (EAGAIN-like, silent); overrun (cursor older than the 16-ring window)
  fast-forwards to the oldest still-ringed frame instead of wedging.
- `do_close()` / `sock_cleanup_process()`: RAW holds no engine or
  listener, so the generic slot release covers it (symmetric with 8.1:
  crashes cannot leak RAW fds).

## 2. Userspace (`libc/socket.h`, `bin/sniffer.c`)

- `libc/socket.h`: `AF_PACKET 17`, `SOCK_RAW 3` + RAW semantics in the
  header doc. No wrapper changes (`socket/recv/close` trampolines
  already generic).
- `bin/sniffer.c` → `bin/sniffer.elf`: reads its frame count from the
  fixed-VA spawn-args block (`SCAN_ARG_VA`, magic `"SNIF"`, count in
  the `ip` slot — same 12-byte layout as the scan ABI, so
  `process_create_app_args()` is untouched; default 5, clamp 32),
  opens `socket(AF_PACKET, SOCK_RAW, 0)`, then per frame a bounded
  busy-poll `recv_wait()` (no sleep syscall exists) and a decoder:
  MAC + ethertype → ARP (opcode, sender/target IP) / IPv4 (src/dst,
  proto, len) → ICMP (type/code/id/seq), TCP (ports, seq/ack, SAAPFR
  flags, window), UDP (ports, len) → 64 B hex/ASCII dump (16 B/row).
  Exits via `SYS_EXIT` (0 = all captured, 1 = raw-socket/timeout
  failure); never `return`s (no `_start` trampoline). The 1600 B frame
  buffer is file-scope — the user stack is a single 4 KiB page and
  `printf` already owns 512 B of it.

## 3. Shell + build (`shell.c`, `build.ps1`, `gen_initrd.py`)

- `shell.c`: `sniffer <count>` (`cmd_sniffer` + `help` line + dispatch).
  Strict 1..32 numeric parse, `e1000_ready` gate, spawns
  `bin/sniffer.elf` through the existing scan-args block, then the same
  bounded 150 s `schedule()` wait + reap pattern as `portscan`
  (reuses the pointer-keyed `g_scan_proc` / `process_scan_done` hooks —
  only one scan-family child runs at a time): exit 0 = PASS.
- `build.ps1` §0e compiles `bin/sniffer.c` with the full libc (incl.
  sockets) → `sniffer.elf` (+ cleanup entry); `gen_initrd.py` packs it
  as `bin/sniffer.elf`.

## Files

- Updated: `syscall.h`, `syscall.c`, `net.c`, `libc/socket.h`,
  `shell.c`, `build.ps1`, `gen_initrd.py`.
- New: `bin/sniffer.c`, `docs/step_8_2_sniffer.md` (this file).
