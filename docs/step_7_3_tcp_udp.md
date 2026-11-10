# Step 7.3 - UDP & TCP Transport Layer

Goal: a real Layer 4.  `udp.c` sends datagrams with correct pseudo-header
checksums and dispatches inbound ones to a listener table; `tcp.c` runs a
single-connection state machine (SYN_SENT -> ESTABLISHED -> FIN exchange ->
CLOSED) with seq/ack tracking, in-order delivery, RST handling and SYN/data
retransmit timers.  The shell gains `udp <ip> <port> <msg>`,
`udplisten <port>` and `fetch <ip> <port>` (TCP `GET / HTTP/1.0`, print the
reply, graceful close).  Evidence (`serial_step73_pass.log`, QEMU exit 0):
guest->host UDP received by a host listener, host->guest UDP logged live,
and a full fetch of a host HTTP server through SLIRP (SYN, +186/+166 byte
segments, peer FIN, our FIN, close, marker in the printed body).

New files:

- `udp.h` / `udp.c` - header struct, TX pseudo-header checksum, `udp_send()`,
  port listener table, `udp_receive()` (length + dual-dialect checksum
  validation, dispatch or log-drop)
- `tcp.h` / `tcp.c` - header struct, `tcp_connect()` (ARP + SYN + retries),
  `tcp_poll()` (timers), `tcp_send()` (single segment, PSH|ACK),
  `tcp_close()` / `tcp_abort()`, `tcp_receive()` (the state machine),
  8 KiB in-order RX buffer
- `docs/step_7_3_tcp_udp.md` - this file

Modified files:

- `net.h` / `net.c` - `net_csum_add` is now big-endian-correct (see below),
  `_le` accumulator variants, shared IP-id allocator, `net_parse_port()`
- `icmp.c` - routes proto 6/17 to TCP/UDP; dual-dialect IP header check
- `tcp.c` / `udp.c` RX paths - dual-dialect checksum verdicts
- every checksum STORE site (`ip/tcp/udp/icmp`) - value now stored with
  `net_htons()` (see below)
- `shell.c` - `udp`, `udplisten`, `fetch` + `help` lines; tokenizer holds
  4 tokens (was 3) for `udp <ip> <port> <msg>`
- `build.ps1` - compiles/links/cleans `udp.o`, `tcp.o`

## TCP design (see tcp.c)

One connection at a time; no socket table.  `snd_una/snd_nxt` bound the send
window (SYN and FIN each consume one number), `rcv_nxt` the receive edge;
retransmit timers (SYN 1 s x4, data 1.5 s x3 with seq rewound to `snd_una`)
live in `tcp_poll()`, which every waiter loop calls next to
`e1000_poll_rx()`.  In-order payloads append to the RX buffer and are ACKed
immediately; out-of-order segments are dropped with a re-ACK (no SACK).
Any RST collapses the connection to CLOSED.  There is no TIME_WAIT - the
final ACK of our FIN closes immediately (documented simplification, fine
behind SLIRP).  Frame assembly uses a static buffer (no 1.5 KiB stack
frames on the shell task).

## Bring-up saga: the checksum dialects

The step's real story is checksums, in three acts:

1. **Native-word summation is wrong.**  The original accumulator summed
   `uint16_t` units natively (little-endian reads).  A Python RFC reference
   on a fixed vector gave `0xBD9E`; the C logic gave `0x6EED` - byte order
   genuinely matters, folklore notwithstanding.  The accumulator was
   rewritten to explicit big-endian words.
2. **Summing right but storing wrong.**  With correct BE sums, guest->host
   traffic *still* died - and a `filter-dump` pcap showed why: wire bytes
   `B3 22` where the reference demands `22 B3`.  The 16-bit value was right;
   it was stored native-endian instead of with `htons()`.  (The old code had
   accidentally produced correct wire bytes: LE-sum + native-store
   coincides for those headers - which is exactly why 7.1/7.2 ever worked.)
   Every checksum store site (`ip/tcp/udp/icmp`) now wraps in `net_htons()`.
3. **SLIRP speaks two dialects.**  With correct TX, host->guest UDP *still*
   dropped - but a pcap of the delivered datagram folded to exactly `0xFFFF`
   (RFC-valid!), while the guest rejected it.  Cross-checking both
   conventions against the same bytes settled it: SLIRP emits
   little-endian-summed checksums on its native paths (ping replies, TCP -
   matched only by the LE rule) and RFC-correct ones on NAT-rewritten
   datagrams (matched only by the BE rule).  So transmit is strictly BE,
   while receive accepts a packet verifying under *either* dialect
   (`*_checksum_ok` helpers) - genuine corruption (valid in neither) still
   drops.  The old code had been "right" only inside SLIRP's LE dialect.

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
```

`build/lomsourt.img` is 180224 bytes.  The scripted evidence needs two host
services (SLIRP relays guest->10.0.2.2 to host loopback):

```
python -m http.server 18080 --bind 127.0.0.1 --directory <dir-with-index.html>
python udp_listener.py        # records guest datagrams on 127.0.0.1:19090
& $QEMU -drive format=raw,file=build/lomsourt.img,if=floppy ^
  -netdev user,id=n0,hostfwd=udp::19091-:9091 -device e1000,netdev=n0 ^
  -serial file:serial_step73_pass.log -qmp tcp:127.0.0.1:43222,server=on,wait=off ^
  -monitor null -display none -no-reboot -m 128
```

then type `udp 10.0.2.2 19090 hello-lomsourt`, `udplisten 9091` (send the
host datagrams inside its 6 s window), `fetch 10.0.2.2 18080`, `shutdown`
(QMP `send-key` over the PS/2 path, per the 6.1 doc).  `run.ps1` keeps the
plain interactive rule (`-net nic,model=e1000 -net user -serial stdio`).

## Expected serial excerpt (elided)

```
UDP: 14 bytes -> 10.0.2.2:19090
UDP: listening on port 9091 for 6s - arrivals will be logged
UDP: datagram from 10.0.2.2:54035 (13 bytes): knock-knock-0
... (knock-knock-1..4, one may arrive after the window and still log) ...
UDP: listen window done
FETCH http://10.0.2.2:18080/ ...
TCP: SYN sent to 10.0.2.2:18080 (seq=494075904) - waiting for SYN-ACK
TCP: SYN-ACK accepted - ESTABLISHED (peer seq=1536001)
TCP: connected - sending GET
TCP: +186 data bytes (total 186)
TCP: +166 data bytes (total 352)
TCP: peer FIN (ESTABLISHED) - ACK + our FIN
TCP: final ACK - CLOSED
FETCH: 352 bytes received:
HTTP/1.0 200 OK
Server: SimpleHTTP/0.6 Python/3.14.7
...
<h1>LOMSOURT-7.3-FETCH-OK</h1>
...
fetch: done
```

Steps 4.2, 4.3, 5.2, 5.3, 7.1 and 7.2 (gateway resolve at boot) all still
PASS in the same run (no regression); the ACPI S5 `shutdown` path is
unchanged (QEMU exit code 0).

## Notes

- The multi-segment reply (+186/+166) exercises in-order reassembly across
  segments; the late fifth knock-knock exercises the still-armed listener
  during a later poll loop.  RX silence otherwise is expected - SLIRP only
  speaks when spoken to.
- Out-of-scope by design: IP fragmentation/reassembly, TCP options (MSS
  parsing - our 2 KiB RX buffers bound segments anyway), window scaling,
  keepalive, TIME_WAIT, multiple concurrent connections.
- `ATA LBA 100 Write/Read Verification: FAIL` remains the known floppy-only
  environment artifact (Step 3.3 needs `-drive file=ata_disk.img,format=raw,
  if=ide`).
- Latent (dead-code) caveat in `vmm_resolve`: its 1 GiB huge-leaf branch masks
  with `~0x40000000` instead of `~0x3FFFFFFF`; the bootstrap pml4 uses only
  2 MiB PD leaves, so no current path hits it.
