# Stage 8 — Security and Sockets Summary (Steps 8.1 → 8.2)

Lomsourt OS exposes Ring-3 POSIX-ish networking over syscalls 20–24 and ships
two Ring-3 security tools: a TCP/UDP port scanner (`/bin/scan`) and a
promiscuous packet sniffer (`/bin/sniffer`). Both tools run entirely through
syscalls, so a PASS proves end-to-end userspace networking. Per-step design
notes: `docs/step_8_1_sockets.md`, `docs/step_8_2_sniffer.md`.

## 1. Ring-3 POSIX Sockets Architecture (`syscall.h` / `syscall.c`)

Syscall mapping (dispatched in `syscall_dispatch()` over the existing
`syscall`/`sysret` path, `sti` first so PIT-driven sleeps never wedge):

```
SYS_SOCKET=20  socket(domain,type,proto) -> fd >= 2 / -1
SYS_CONNECT=21 connect(fd,sockaddr*,len) -> 0 / -1
SYS_SEND=22    send(fd,buf,len,flags)    -> bytes / -1
SYS_RECV=23    recv(fd,buf,len,flags)    -> bytes / 0 EOF / -1
SYS_CLOSE=24   close(fd)                 -> 0 / -1
```

Kernel socket descriptor table (`syscall.c`):

- 16-entry static table `s_socks[]`, `fd = 2 + slot`. fds 0/1 stay console
  (`do_write`/`do_read` untouched).
- Per-slot state (`ksocket_t`): `used, kind, owner_pid, remote_ip/port,
  has_remote, local_port` (DGRAM only), `rx_off` (STREAM read offset into the
  shared `tcp.c` reassembly buffer), one-datagram UDP RX slot
  (`udp_buf[1536], udp_len, udp_src_*, udp_used`), `raw_next` (RAW read
  cursor / frame sequence number).
- STREAM sockets share the single `tcp.c` engine: at most one fd owns it
  (`s_engine_fd`; a second `connect` fails while owned). DGRAM sockets each
  bind a deterministic ephemeral port `50000 + slot` via `udp_listen()` plus
  a shared `sock_udp_cb()` demux (newest datagram wins, single-slot
  discipline). RAW sockets (`AF_PACKET=17` / `SOCK_RAW=3`) are capture-only
  taps over a global 16-frame × 1600 B promiscuous ring
  (`s_raw_buf/s_raw_len`, `s_raw_head` = lifetime counter) fed by
  `sock_raw_tap()` from `net_receive()` *before* ethertype demux; each RAW fd
  carries its own cursor so N sniffers each see every frame (overrun
  fast-forwards to the oldest still-ringed frame, never wedges).
- `do_connect`: AF_INET only, host-order sockaddr. DGRAM = store default
  peer. STREAM = `tcp_connect()` + claim engine, `rx_off = 0`. RAW = no-op 0.
- `do_send` / `do_recv`: pump `e1000_poll_rx()` + `tcp_poll()` first so pure
  wait loops cannot starve. DGRAM send = ARP-resolve then `udp_send()`;
  STREAM send = owner + ESTABLISHED check, one segment (`<= TCP_MAX_SEG`).
  DGRAM recv = consume RX slot; STREAM recv = copy from
  `tcp_rx_data()+rx_off`; RAW recv = frame at cursor (truncated to buffer);
  empty non-blocking recv = `-1` (EAGAIN-like, polled again), orderly TCP EOF
  (CLOSED + drained) = `0`. RAW send always `-1` (no raw TX).
- FD management: user buffers copied through a static kernel bounce buffer
  (`s_io_buf[2048]`) under `irq_save()/irq_restore()`; `flags` accepted but
  always 0-semantics (ABI carries three args); `do_close` runs `udp_unlisten()`
  (DGRAM) or a bounded (~2 s pumped) graceful FIN exchange then `tcp_abort()`
  fallback and engine release (STREAM owner).
- Process cleanup: `sock_cleanup_process(pid)`, called from `process_exit`,
  releases every slot owned by the dying pid (`udp_unlisten()` / `tcp_abort()`
  + engine release) so crashes cannot leak fds, wedge the TCP engine, or leave
  UDP ports armed.

## 2. Security Tooling Breakdown

### 2.1 Port scanner (`bin/scan.c` → `scan.elf` → `bin/scan.elf`)

- Spawned by shell `portscan <ip> <start> <end>` via `process_create_app_args()`
  with `scan_args_t { magic=0x5343414E ("SCAN"), ip, start, end }` at fixed VA
  `0x00B00F00`; falls back to `10.0.2.2:79–81` without a valid block; range
  clamped to ≤16 ports.
- UDP phase first (slot 0 → local port 50000, deterministic so the harness can
  pre-forward replies): 3× `connect + send("SCAN")` per port
  (`sent` = open|filtered — honest, UDP openness is undecidable without ICMP).
- TCP sweep: one `socket(AF_INET, SOCK_STREAM)` per port — `OPEN` on connect
  success (SYN handshake incl. ARP), `CLOSED` on refusal — each closed after
  probing. On the first open port, sends `GET / HTTP/1.0` and runs a bounded
  poll budget (up to 200 × 150 `recv_wait` rounds, EOF ends early), checking
  for the `LOMSOURT-7.3-FETCH-OK` HTTP marker; then a bounded UDP-reply listen
  window (≤60 rounds, ≤2 replies) on port 50000.
- Prints per-port lines plus `scan: done - tcp open=%u closed=%u udp_sent=%u
  udp_heard=%u`; exits via `SYS_EXIT` (0 = opens found, 2 = none open; never
  `return` — no `_start` trampoline). No sleep syscall: waits are bounded
  busy-poll loops.

### 2.2 Packet sniffer (`bin/sniffer.c` → `sniffer.elf` → `bin/sniffer.elf`)

- Spawned by shell `sniffer <count>` through the same 12-byte spawn-args block
  (magic `"SNIF"=0x534E4946`, count in the `ip` slot; default 5, clamp 32).
- Opens `socket(AF_PACKET, SOCK_RAW, 0)`; each frame arrives via
  `recv(fd, buf, len)` = oldest unread whole Ethernet frame (truncated to the
  user buffer when smaller).
- Mechanics: `sock_raw_tap()` copies every `e1000_poll_rx()` frame into the
  ring under `irq_save()`; `do_recv()` pumps RX + TCP timers, then delivers
  the cursor frame and advances it. `connect()` is a no-op, `send()` fails,
  close is a plain slot release.
- Protocol parsing (all Ring-3, `dissect()`): MAC header + ethertype demux
  (ARP opcode/sender/target IP, IPv4 vs. `non-IP, no further decode`), IP
  header (src/dst, proto, len, IHL validation), then L4: ICMP (type/code/id/seq),
  TCP (ports, seq/ack, S/A/P/F/R flags, window, header-length aware), UDP
  (ports, len), unknown L4 = raw dump. Runt/truncated/bad-header cases reported,
  never faulted.
- Hex/ASCII payload dump: first 64 bytes, 16 B/row, tcpdump-style
  (`offset: hex |ascii|`). 1600 B frame buffer is file-scope (user stack is one
  4 KiB page; `printf` already owns 512 B). Bounded `recv_wait()` budget per
  frame; timeout → `SYS_EXIT(1)`, all captured → `SYS_EXIT(0)`.

## 3. Codebase File Inventory & Build Updates

| File | Role |
|------|------|
| `syscall.h` | `SYS_SOCKET..SYS_CLOSE` (20–24), `sock_raw_tap()` / `sock_cleanup_process()` decls |
| `syscall.c` | Socket table, `do_socket/connect/send/recv/close`, raw ring, dispatch cases 20–24 |
| `net.c` | `net_receive()` calls `sock_raw_tap()` before demux |
| `libc/socket.h` | `AF_INET=2, AF_PACKET=17, SOCK_STREAM=1, SOCK_DGRAM=2, SOCK_RAW=3`, `sockaddr_in` (host order), errno-less contract |
| `libc/socket.c` | One-line `syscall4()` trampolines for `socket/connect/send/recv/close` |
| `bin/scan.c` | Ring-3 port scanner (UDP probes, TCP SYN connects, HTTP marker check) |
| `bin/sniffer.c` | Ring-3 sniffer (Ethernet/ARP/IP/ICMP/TCP/UDP decode, hex/ASCII dump) |
| `shell.c` / `shell.h` | `portscan` + `sniffer` commands, arg validation, spawn + bounded wait/reap |
| `process.h` / `process.c` | Spawn-args block (`SCAN_ARG_VA`), exit hook into `sock_cleanup_process()` |
| `build.ps1` (§0d/§0e) | Compiles `bin/scan.c` → `scan.elf` and `bin/sniffer.c` → `sniffer.elf` with full libc incl. `libc_socket.o` (user.ld, `-e main`, no build-id) |
| `gen_initrd.py` | Packs `scan.elf` → `bin/scan.elf` and `sniffer.elf` → `bin/sniffer.elf` (USTAR `initrd.img`, with `bin/` dir) |
| `docs/step_8_1_sockets.md`, `docs/step_8_2_sniffer.md` | Per-step design notes |
| `docs/STAGE_8_SECURITY_SUMMARY.md` | This file |
