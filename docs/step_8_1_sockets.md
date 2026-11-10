# Step 8.1 — POSIX Sockets and Portscan Utility

Goal: Ring-3 POSIX-ish networking. Kernel exposes `SYS_SOCKET (20)`,
`SYS_CONNECT (21)`, `SYS_SEND (22)`, `SYS_RECV (23)`, `SYS_CLOSE (24)`
over the existing `syscall`/`sysret` path; libc wraps them as
`socket()/connect()/send()/recv()/close()`; `/bin/scan` (spawned by the
shell `portscan <ip> <start> <end>` command) sweeps ≤16 ports with
TCP-connect (SYN) probes plus UDP datagram probes.

## 1. Kernel syscalls (`syscall.h` / `syscall.c`)

Numbers (also re-exported in `libc/syscall.h` so userspace never
hand-encodes magic):

```
SYS_SOCKET=20  socket(domain,type,proto) -> fd>=2 / -1
SYS_CONNECT=21 connect(fd,sockaddr*,len) -> 0 / -1
SYS_SEND=22    send(fd,buf,len,flags)    -> bytes / -1
SYS_RECV=23    recv(fd,buf,len,flags)    -> bytes / 0 EOF / -1
SYS_CLOSE=24   close(fd)                 -> 0 / -1
```

Descriptor mapping table (`syscall.c`):

- 16-entry static table `s_socks[]`, fd = `2 + slot`. fds 0/1 stay
  console (`do_write`/`do_read` untouched).
- Each slot: `used, kind (STREAM=1/DGRAM=2), owner_pid, remote_ip/port,
  has_remote, local_port (DGRAM only), rx_off (STREAM read offset into
  the shared `tcp.c` reassembly buffer), one-datagram UDP RX slot
  (`udp_buf[1536], udp_len, udp_src_*, udp_used)`.
- STREAM sockets share the single `tcp.c` engine: at most one fd owns
  it (`s_engine_fd`; second `connect` fails while owned). DGRAM sockets
  each bind a deterministic ephemeral port `50000 + slot` via
  `udp_listen()` + shared `sock_udp_cb()` demux (newest datagram wins;
  single-slot discipline, documented).
- Conventions (errno-less, see `libc/socket.h`): success = fd/bytes/0;
  empty non-blocking `recv` = `-1` (EAGAIN-like, polled again);
  orderly TCP EOF (CLOSED + drained) = `0`; everything else = `-1`.
  The 4th `flags` arg is accepted but always 0-semantics (the kernel
  ABI carries only three args).
- Safety: user string/struct/buffer copies go through a static kernel
  bounce buffer (`s_io_buf[2048]`) under `irq_save()/irq_restore()`;
  every `send`/`recv` path pumps `e1000_poll_rx()` + `tcp_poll()` first
  so pure send/recv wait loops cannot starve; `dispatch` does `sti`
  first (sleeping with IF clear wedged the CPU in bring-up).
- `do_connect`: AF_INET only, host-order sockaddr. DGRAM = store
  default peer. STREAM = `tcp_connect()` + claim engine, `rx_off=0`.
- `do_send`: DGRAM = ARP-resolve then `udp_send()`; STREAM = owner +
  ESTABLISHED check, one segment (`<= TCP_MAX_SEG`).
- `do_recv`: DGRAM = consume RX slot; STREAM = copy from
  `tcp_rx_data()+rx_off`, advance offset.
- `do_close`: DGRAM = `udp_unlisten()`; STREAM owner = bounded
  graceful FIN exchange (~2 s pump) then `tcp_abort()` fallback,
  release engine.
- `sock_cleanup_process(pid)` (called from `process_exit`): releases
  all slots owned by a dying pid so crashes cannot leak fds, wedge the
  TCP engine, or leave UDP ports armed.

## 2. Userspace C library (`libc/socket.h` / `libc/socket.c`)

*(Repo layout is `libc/`, not `user/` — same content the prompt calls
`user/libc.h` / `user/libc.c`.)*

- `socket.h`: `AF_INET=2, SOCK_STREAM=1, SOCK_DGRAM=2`,
  `struct sockaddr` / `struct sockaddr_in` (host order throughout —
  deliberate BSD simplification), `socklen_t`, prototypes for
  `socket/connect/send/recv/close`.
- `socket.c`: one-line `syscall4()` trampolines per call (`flags`
  explicitly ignored → 0-semantics). `build.ps1` compiles
  `libc_socket.o` once and links it into `scan.elf` (payload/init do
  not need it).

## 3. Security utility (`shell.c` / `bin/scan.c`)

*(Scanner lives at `bin/scan.c` → `bin/scan.elf`, not `user/scan.c` —
same role.)*

- Shell: `portscan <ip> <start_port> <end_port>` (`shell.c`
  `cmd_portscan`, wired into `help` + 4-token `csh_run` dispatch).
  Validates IP/ports (`start<=end`, ≤16 ports), packs `scan_args_t`
  `{magic=0x5343414E, ip, start, end}` and spawns `bin/scan.elf` via
  `process_create_app_args()`, then bounded-waits (~150 s via
  `schedule()`) and reaps: exit 0 = open TCP ports found (PASS),
  2 = done, none open, else FAIL. Timeout never wedges the shell.
- Scanner (`bin/scan.c`, Ring-3, socket syscalls only — a PASS proves
  end-to-end userspace networking): reads args from fixed VA
  `0x00B00F00` (falls back to 10.0.2.2:79-81), clamps to 16 ports,
  UDP phase first (slot 0 → local port 50000 so the harness can
  pre-forward replies; 3× `connect+send("SCAN")` per port, `sent` =
  open|filtered — honest, UDP openness is undecidable without ICMP),
  then one TCP socket per port (`OPEN` on connect / `CLOSED` on
  refusal) with an HTTP `GET /` marker check
  (`LOMSOURT-7.3-FETCH-OK`) on the first open port via a bounded
  poll budget (EOF ends early), then a bounded UDP-reply listen
  window; summary line; exits via `SYS_EXIT` (never `return` — no
  `_start` trampoline).
- `build.ps1` §0d compiles `bin/scan.c` with the full libc (incl.
  sockets) → `scan.elf` → packed into `initrd/bin/` by
  `gen_initrd.py` before the kernel build.

## Files

- Updated: `syscall.h`, `syscall.c`, `libc/syscall.h`,
  `libc/socket.h`, `libc/socket.c`, `shell.c`, `shell.h` (scan args),
  `process.h/.c` (spawn-args + reap hooks), `build.ps1`,
  `bin/scan.c`, `gen_initrd.py`.
- This doc: `docs/step_8_1_sockets.md`.
