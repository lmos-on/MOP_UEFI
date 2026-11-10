# Step 7.2 - Ethernet, ARP, IPv4 & ICMP Ping

Goal: turn the Step 7.1 "dumb frame pump" into a real L2/L3 stack.  `net.c`
parses Ethernet frames and dispatches by EtherType; `arp.c` keeps a 16-entry
IP->MAC cache, answers requests for our IP and resolves others; `icmp.c`
validates IPv4 and answers echo requests while tracking echo replies for the
shell.  The shell gains `ping <ip>` (ARP-resolve + 4 echo rounds + loss
summary) and `arp` (cache dump).  Evidence: `serial_step72_pass.log` shows
the gateway resolved at boot, an interactive `ping 10.0.2.2` going 4/4 with
0% loss against QEMU SLIRP, and the cache contents - then a clean S5
poweroff (QEMU exit 0).

New files:

- `net.h` / `net.c` - packed Ethernet/ARP/IPv4/ICMP headers, htons/htonl
  family, ones'-complement `net_checksum()`, dotted-quad format/parse,
  `net_init()` (latches MAC, registers RX handler), `net_receive()`
  dispatcher
- `arp.h` / `arp.c` - cache table, `arp_lookup`/`arp_update`,
  `arp_receive()` (cache sender; unicast-reply requests for us),
  `arp_request()`, blocking `arp_resolve()`, `arp_print_table()`
- `icmp.h` / `icmp.c` - `ip_receive()` (version/IHL/checksum/dest/frag
  validation, proto-1 routing), `icmp_receive()` (echo reply builder +
  reply matcher), `icmp_ping_send()`
- `docs/step_7_2_arp_icmp.md` - this file

Modified files:

- `e1000.h` / `e1000.c` - `e1000_rx_handler_t` + `e1000_set_rx_handler()`;
  `e1000_poll_rx()` hands each arrived frame to the handler (synchronously,
  before the descriptor is recycled) as well as logging it
- `shell.c` - `ping <ip>` and `arp` commands + `help` lines
- `kernel.c` - Step 7.2 block: `net_init()` + proactive gateway resolve
  (advisory: a miss prints "try `ping 10.0.2.2`" instead of failing boot)
- `build.ps1` - compiles/links/cleans `net.o`, `arp.o`, `icmp.o`

## Addressing & wire discipline

Address plan follows QEMU user-net defaults: us `10.0.2.15/24`, gateway
`10.0.2.2`, MAC taken live from the card (`52:54:0:12:34:56` here).  IPs are
`uint32_t` in host order with byte 0 = first octet (`IPV4(a,b,c,d)`), so a
memcpy lands octets on the wire in order; every multi-byte header field is
built with `net_htons/net_htonl` and parsed with the `ntoh` twins.  Frames
are small stack buffers (ARP 42 B, echo 74 B); checksums cover header-with-
zero-field per RFC 1071 (odd tail byte counts as the high byte).

RX path: `e1000_poll_rx()` -> `net_receive()` -> EtherType demux ->
`arp_receive()` / `ip_receive()` -> `icmp_receive()`.  Replies reuse the
request's addresses (MACs + IPs swapped, fresh checksums, new IP id);
a reply is only sent when the peer's MAC is already cached (requests cache
their sender first, so this holds whenever the peer ARP'd us first - the
normal SLIRP flow).

`ping` resolves the MAC per round (`arp_resolve`: broadcast + poll RX up to
2 x 1.5 s), sends echo id `0x1D72` seq 1..4 with a 32-byte `A..Z` payload,
and polls RX up to 2 s per round for the matching reply before printing
`reply from ...: seq=N` and the `transmitted/received/loss` summary.

## Bring-up note: the split prompt

The evidence harness keys off the `lomsourt:# ` prompt - and one run never
matched it although the machine was healthy and fast: a worker line had
landed *inside* the prompt (`lomsourt:` ... `# `), because the prompt was
three separate writes and a 100 Hz tick can strike between any two.  The fix
is in `sh_prompt()`: one single `serial_puts("lomsourt:# ")` for the wire
(the VGA half keeps its colors) wrapped in `cli`/`sti`, so the prompt is
atomic against preemption.  The harness additionally matches on the
`lomsourt:` prefix now.

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
```

`build/lomsourt.img` is 169472 bytes.  Evidence (`serial_step72_pass.log`,
878 lines) boots headless (`-serial file:`, QMP) and types `ping 10.0.2.2`,
`arp`, `shutdown` via QMP `send-key` (PS/2 path - see the 6.1 doc for why
stdio stdin can't be used).

## Expected serial excerpt (elided; workers "-snip-")

```
===== Step 7.2 : Ethernet + ARP + IPv4/ICMP =====
NET: stack online - IP 10.0.2.15/24 gw 10.0.2.2 MAC 52:54:0:12:34:56
ARP: request who-has 10.0.2.2
ARP: reply cached 10.0.2.2 at 52:55:a:0:2:2
Step 7.2: gateway 10.0.2.2 resolved and cached (see `arp`)

===== Step 5.1 : Kernel Shell & CLI =====
lomsourt:# -snip- (ping 10.0.2.2 typed) -snip-
PING 10.0.2.2: 40 data bytes
ARP: reply cached 10.0.2.2 at 52:55:a:0:2:2
ICMP: echo reply from 10.0.2.2 (seq=1)
reply from 10.0.2.2: seq=1
ICMP: echo reply from 10.0.2.2 (seq=2)
reply from 10.0.2.2: seq=2
ICMP: echo reply from 10.0.2.2 (seq=3)
reply from 10.0.2.2: seq=3
ICMP: echo reply from 10.0.2.2 (seq=4)
reply from 10.0.2.2: seq=4
PING 10.0.2.2: 4 transmitted, 4 received, 0% loss
lomsourt:# -snip- (arp typed) -snip-
ARP cache (ours 10.0.2.15):
  10.0.2.2 at 52:55:a:0:2:2
lomsourt:# -snip- (shutdown typed) -snip-

ACPI: sys_shutdown() - latching soft-off S5 on PM1a_CNT (port 0x604)
ACPI: powerdown requested - fans off, lights out...
(end of log - machine off, QEMU exit code 0)
```

Each reply appears twice by design: once from the stack (`ICMP:`) and once
from the waiter (`reply from`).  Steps 4.2, 4.3, 5.2, 5.3 and 7.1 all still
PASS in the same run (no regression).

## Notes

- SLIRP specifics the stack relies on: the gateway answers ARP for
  10.0.2.2 (MAC `52:55:0a:00:02:02`) and answers ICMP echo to its own
  addresses - the standard QEMU user-net behavior that makes the gateway
  the pingable peer.  Unsolicited inbound traffic is otherwise silent, so
  an idle `rxpoll` correctly reports no frames.
- Fragments (MF set / nonzero offset), IHL > 5, IP options, non-ICMP
  protocols and non-local destinations are dropped with a one-line log -
  deliberate scope control, not oversights.
- `ATA LBA 100 Write/Read Verification: FAIL` remains the known floppy-only
  environment artifact (Step 3.3 needs `-drive file=ata_disk.img,format=raw,
  if=ide`).
- Latent (dead-code) caveat in `vmm_resolve`: its 1 GiB huge-leaf branch masks
  with `~0x40000000` instead of `~0x3FFFFFFF`; the bootstrap pml4 uses only
  2 MiB PD leaves, so no current path hits it.
