# Stage 7 - Networking Subsystem Summary (Steps 7.1 -> 7.3)

Lomsourt OS grew a complete Layer 1-4 network stack on top of its monolithic
kernel: PCI enumeration, an Intel 82540EM (e1000) DMA driver, Ethernet/ARP,
IPv4/ICMP, UDP datagrams and a TCP state machine with a working `fetch`
client - all verified live against QEMU SLIRP user-net with zero compilation
warnings (`-Wall -Wextra`).  Evidence: `serial_step71_pass.log` (DMA rings),
`serial_step72_pass.log` (ARP/ping), `serial_step73_pass.log` (UDP/TCP,
QEMU exit 0).  Per-step design notes: `docs/step_7_1_e1000.md`,
`docs/step_7_2_arp_icmp.md`, `docs/step_7_3_tcp_udp.md`.

## 1. Architecture

### 1.1 e1000 PCI MMIO + DMA rings (`pci.c`, `e1000.c`)

- `pci_init()` scans buses 0..255 x slots 0..31 through config ports
  0xCF8/0xCFC (multifunction-aware), logs
  `bus:slot.func vendor:device class irq bar0 cmd` per device, and latches
  the first `8086:100E`: `0:3.0, class 2:0, irq 11, BAR0 0xFEBc0000`.
- The driver maps the 128 KiB BAR0 window 1:1 (32 pages via `vmm_map_page`,
  the Step 6.1 mechanism), enables PCI COMMAND mastering (`0x103 -> 0x107`
  - SeaBIOS leaves bit 2 clear, without which DMA silently no-ops), reads
  the MAC from RAL/RAH (`52:54:00:12:34:56`; QEMU has no EEPROM behind
  EERD), resets, links up (`SLU|ASDE`, `STATUS.LU`), clears the MTA, and
  arms **32-entry RX + TX descriptor rings** (`RCTL=0x400801a`,
  `TCTL=0x4010a`, `TIPG=0xA0280A`).  Polling-only; IMS stays masked.
- TX descriptors start life DONE (software-owned); `e1000_send_packet()`
  checks DD, copies the frame, sets len + `EOP|IFCS|RS`, kicks TDT and polls
  DD (never blocks; `tx_cur` steps over dead slots so one lost completion
  can't wedge the ring).  RX descriptors start hardware-owned; the poller
  logs, dispatches, then recycles each completed frame.

### 1.2 Packet dispatch loop

```
e1000_poll_rx()  (boot self-test, arp_resolve, ping/fetch/udplisten loops)
  -> e1000_rx_handler_t  (registered by net_init, NULL-checked)
    -> net_receive() : EtherType demux (0x0806 / 0x0800)
      -> arp_receive() | ip_receive()
        -> icmp_receive() | tcp_receive() | udp_receive()
          -> replies via e1000_send_packet() (synchronous, TX-only: no
             reentrancy hazard with the RX walk)
```

 Shell commands pump the loop explicitly (`rxpoll`, `ping`,
`udplisten`, `fetch`, `arp_resolve`); there is no background RX thread.

### 1.3 Memory footprint (networking only)

| Object | Size |
|--------|------|
| BAR0 MMIO mapping (+ its page-table pages) | 128 KiB window, ~a dozen PMM table pages |
| RX ring + 32 x 2048 B buffers | 1 + 32 pages = 132 KiB DMA |
| TX ring + 32 x 2048 B buffers | 1 + 32 pages = 132 KiB DMA |
| TCP RX reassembly buffer + last-segment store + TX frame | ~11 KiB BSS |
| UDP TX buffer, ARP table (16 x 14 B), ICMP/UDP listeners | ~2 KiB BSS |
| **Total DMA + driver state** | **~280 KiB** (all PMM-tracked, freed never - driver lifetime = uptime) |

Address plan (QEMU user-net): us `10.0.2.15/24`, gateway `10.0.2.2`,
MAC live from the card.  IPs are host-order `uint32_t` (byte 0 = first
octet); every wire field is built with `htons/htonl` and parsed with
`ntohs/ntohl` - enforced after the Step 7.3 checksum saga (below).

## 2. Protocol compliance matrix

| Protocol | Implemented | Simplifications (documented, not oversights) |
|----------|-------------|----------------------------------------------|
| Ethernet II | dst/src/type, broadcast + unicast-promiscuous RX | No VLAN, no jumbo |
| ARP (RFC 826) | cache (16, hear-and-cache, round-robin evict), request, reply-to-us, resolve-with-retries | No gratuitous-ARP transmit, no expiry timers |
| IPv4 (RFC 791) | ver/IHL/checksum/dest/frag validation, DF set on TX | No options (IHL>5 dropped), no reassembly (fragments dropped) |
| ICMP (RFC 792) | echo request->reply (addrs swapped, fresh checksums), echo-reply matching by id/seq | No other types; no ICMP errors generated |
| UDP (RFC 768) | pseudo-header checksum TX, length + dual-dialect checksum RX, 8-slot listener table | Single-segment datagrams (<=1476 B payload), no multicast |
| TCP (RFC 793 subset) | CLOSED->SYN_SENT->ESTABLISHED->FIN_WAIT_1/2->LAST_ACK->CLOSED, RST handling, seq/ack accounting (SYN/FIN consume 1), in-order delivery + re-ACK, SYN/data retransmit timers, window 4096 | One connection at a time, no options/MSS parsing (2 KiB RX buffers bound segments), no SACK/window-scaling/keepalive/TIME_WAIT, immediate close on final ACK |

Checksum doctrine (the hard-won rule): **transmit strictly RFC-correct
(big-endian sums, `htons()` on every store - 9 sites); receive accepts a
packet verifying under *either* dialect.** QEMU SLIRP emits
little-endian-summed checksums on native paths but RFC-correct ones on
NAT-rewritten datagrams (proven by pcap folds of exactly `0xFFFF`); either
alone would break half the traffic.  Genuine corruption (valid in neither)
still drops.

## 3. Verification summary (`serial_step73_pass.log`, 1508 lines, exit 0)

Single headless run (QMP `send-key` over PS/2, `-serial file:` capture):

- **7.1 intact**: PCI table, `COMMAND 0x103 -> 0x107`, MAC/RX/TX/link lines,
  `broadcast TX #1/#2 60 B -> DD set -> PASS`.
- **UDP**: `udp 10.0.2.2 19090 hello-lomsourt` -> host listener recorded it;
  `udplisten 9091` + host burst -> all five `knock-knock-N` datagrams logged
  with payloads (one arriving after the window, caught by a later poll).
- **TCP**: `fetch 10.0.2.2 18080` -> `SYN sent` -> `SYN-ACK accepted -
  ESTABLISHED` -> GET -> `+186` / `+166` data bytes (multi-segment
  reassembly) -> `peer FIN` -> our FIN -> `final ACK - CLOSED`; **352-byte
  HTTP body printed with `LOMSOURT-7.3-FETCH-OK`**; `fetch: done`.
- **Regression**: 4.2/4.3/5.2/5.3/7.1/7.2 (boot gateway resolve) all PASS in
  the same run; `shutdown` -> S5 poweroff, no fallback lines.

Bring-up bugs fixed along the way (see step docs): non-volatile DMA
polling, frame built from zeroed MAC, missing bus-master enable (the TX
killer: TDH advanced with no DD), native-word checksum summation, missing
`htons()` on checksum stores (caught by `filter-dump` pcap showing swapped
bytes), and a worker line splitting the shell prompt mid-wire (prompt is
now preemption-atomic via `cli`/`sti`).

## 4. Codebase tree & build directives

New/changed networking sources (flat workspace root, same style as the
kernel - header comment block, section banners, no libc):

```
pci.h / pci.c          Step 7.1  bus scan + 8086:100E latch + cfg write helper
e1000.h / e1000.c      Step 7.1  MMIO, rings, send/poll/rxpoll-hook, debug dump
net.h / net.c          Step 7.2  headers, byte order, checksums, dispatch, init
arp.h / arp.c          Step 7.2  cache, request/reply/resolve/print
icmp.h / icmp.c        Step 7.2  IPv4 input, echo engine, ping sender
udp.h / udp.c          Step 7.3  datagrams, listeners, RX demux
tcp.h / tcp.c          Step 7.3  state machine, timers, fetch primitives
shell.c                + ping / arp / udp / udplisten / fetch / rxpoll
```

Build & run (Windows host; paths pinned in `build.ps1`):

```
powershell -ExecutionPolicy Bypass -File build.ps1   # zero warnings
powershell -ExecutionPolicy Bypass -File run.ps1     # -net nic,model=e1000
                                                     # -net user -serial stdio
```

`build/lomsourt.img` is 180224 bytes (raw floppy image).  Scripted evidence
additionally needs host services - a loopback HTTP server, a UDP listener,
and `hostfwd=udp::19091-:9091` - with QMP-driven typing; see
`docs/step_7_3_tcp_udp.md` for the exact recipe.  Open threads for a future
stage: IP reassembly, TCP options/MSS, concurrent connections, DNS client,
RX checksum-offload awareness.
