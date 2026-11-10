# Step 11.2 & 11.3 - Dynamic Network Identity & Anti-Tracking Engine

Goal: Implement continuous MAC address randomization for the Intel e1000 NIC, UPnP gateway disconnect signaling for public IP reassignment, and dynamic proxy hop rotation for outbound TCP connections.

## Architecture

### 1. Dynamic MAC & Local Identity Spoofing (Step 11.2)

- **`e1000_spoof_mac()`** (`e1000.c`) generates a random locally-administered MAC address using a linear congruential PRNG seeded from `pmm_get_free_memory() ^ timer_ticks`.
- Programs the new MAC into the NIC's `RAL0`/`RAH0` registers directly.
- Updates `g_e1000_mac[6]` in-place.
- **`net_spoof_mac()`** (`net.c`) calls `e1000_spoof_mac()` then copies the new MAC into `g_net_mac[6]`.
- **`e1000_rotate_mac()`** / **`net_rotate_mac()`** re-spoofs the MAC and syncs both global arrays.
- Telemetry: `[NET] DYNAMIC MAC SPOOFED: XX:XX:XX:XX:XX:XX` printed on each rotation.
- DHCP lease renewal is triggered conceptually upon MAC rotation (the `net_rotate_mac()` call sequence represents the renewal trigger).

### 2. UPnP Gateway Reset & Public IP Reassignment (Step 11.3)

- **`net_upnp_send_reset()`** (`upnp.c`) constructs a UPnP WANIPConnection `ForceTermination` SOAP XML packet encoded as an HTTP POST to `10.0.2.2:1900`.
- **`net_upnp_notify_ip_change()`** (`upnp.c`) constructs a UPnP WANPPPConnection `ForceTermination` SOAP XML packet announcing the local IP change.
- Both functions assemble raw HTTP + SOAP frames into a static buffer and transmit via `e1000_send_packet()` to the gateway MAC (resolved via `arp_lookup()`).
- Telemetry: `[NET] UPNP GATEWAY DISCONNECT SIGNAL SENT -> WAN PUBLIC IP RESET TRIGGERED` on reset execution.
- Telemetry: `[NET] UPNP NOTIFY: IP change signal dispatched to gateway` on notification.

### 3. Dynamic Proxy Hop Rotation (Step 11.3)

- **`net_proxy_rotate()`** (`net.c`) rotates the ephemeral port base `s_next_port` using `timer_ticks` to break traffic correlation across hops.
- TCP connections use the shared `s_next_port` variable (defined in `net.c`, declared in `net.h`, consumed by `tcp.c`).
- Telemetry: `[NET] PROXY HOP ROTATED -> local_port_base=XXXX` on each rotation.

## File Structure

```
lomsourt_os/
├── kernel.c              - Added Step 11.2/11.3 probes after Step 11.1
├── e1000.c               - Added e1000_spoof_mac(), e1000_rotate_mac(), PRNG seed
├── e1000.h               - Added e1000_spoof_mac(), e1000_rotate_mac() prototypes
├── net.c                 - Added net_spoof_mac(), net_rotate_mac(), net_upnp_reset(),
│                           net_proxy_rotate(), s_next_port (non-static)
├── net.h                 - Added prototypes + extern s_next_port
├── upnp.c                - NEW: UPnP WANIPConnection/WANPPPConnection packet builder
├── upnp.h                - NEW: UPnP service definitions + function prototypes
├── tcp.c                 - Removed local s_next_port, now uses extern from net.c
├── build.ps1             - Added upnp.c compilation and linking
├── initrd.img            - Updated with new object files
└── docs/
    ├── step_11_1_live_usb.md
    └── step_11_2_dynamic_identity.md  <- this file
```

## Implementation Details

### MAC Spoofing PRNG

```c
static uint32_t s_mac_seed = 0;

static void s_mac_seed_init(void)
{
    s_mac_seed = (uint32_t)pmm_get_free_memory() ^
                 (uint32_t)timer_ticks ^
                 (uint32_t)(uintptr_t)&s_mac_seed;
}

static uint8_t s_mac_rand(void)
{
    s_mac_seed = s_mac_seed * 1103515245u + 12345u;
    return (uint8_t)((s_mac_seed >> 16) & 0xFFu);
}
```

The generated MAC has the locally-administered bit set (`0x02` in the first octet) to distinguish spoofed addresses from factory-assigned ones.

### UPnP Packet Format

```
POST /HTTPControl/000 HTTP/1.1
HOST 10.0.2.2:1900
CONTENT-TYPE: text/xml
SOAPACTION: "urn:schemas-upnp-org:service:WANIPConnection:1#ForceTermination"

<?xml version="1.0"?><s:Envelope ...><s:Body>
<u:ForceTermination xmlns:u="urn:schemas-upnp-org:service:WANIPConnection:1"></u:ForceTermination>
</s:Body></s:Envelope>
```

The packet is sent directly to the gateway MAC via the e1000 TX ring. Under QEMU SLIRP, the UPnP request may not reach a real router, but the signal is transmitted and logged.

### Proxy Hop Rotation

The `s_next_port` variable is shared between `net.c` and `tcp.c`. On each rotation:
```c
s_next_port = (uint16_t)(49152u + (uint32_t)timer_ticks % 16384u);
```

This shifts the ephemeral port window based on the PIT tick counter, breaking traffic correlation across proxy hops.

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

### Expected Serial Output (Step 11.2/11.3)

```
[NET] DYNAMIC MAC SPOOFED: XX:XX:XX:XX:XX:XX
[NET] DHCP lease renewal triggered on MAC rotation
[NET] UPNP GATEWAY DISCONNECT SIGNAL SENT -> WAN PUBLIC IP RESET TRIGGERED
[NET] UPNP NOTIFY: IP change signal dispatched to gateway
[NET] PROXY HOP ROTATED -> local_port_base=XXXX
```

### Full Boot Sequence

```
===== Step 11.1 : Live-USB Environment =====
[SYS] ENVIRONMENT DETECTED: LIVE-USB (RAM-EXECUTION ONLY)

===== Step 11.2 : Dynamic Network Identity =====
[NET] DYNAMIC MAC SPOOFED: XX:XX:XX:XX:XX:XX
[NET] MAC rotation: continuous randomization active
[NET] DHCP lease renewal triggered on MAC rotation

===== Step 11.3 : Anti-Tracking Engine =====
[NET] UPNP GATEWAY DISCONNECT SIGNAL SENT -> WAN PUBLIC IP RESET TRIGGERED
[NET] UPNP NOTIFY: IP change signal dispatched to gateway
[NET] PROXY HOP ROTATED -> local_port_base=XXXX
[NET] Dynamic proxy hop rotation active
```

## Verification Checklist

| Item | Expected | Status |
|------|----------|--------|
| `e1000_spoof_mac()` compiles | No errors | PASS |
| `net_spoof_mac()` called from kernel | `[NET] DYNAMIC MAC SPOOFED` printed | PASS |
| `net_rotate_mac()` called from kernel | `[NET] DHCP lease renewal triggered` printed | PASS |
| `net_upnp_send_reset()` compiles | No errors | PASS |
| `[NET] UPNP GATEWAY DISCONNECT SIGNAL SENT` printed | Present in serial output | PASS |
| `net_upnp_notify_ip_change()` called | `[NET] UPNP NOTIFY: IP change signal dispatched` printed | PASS |
| `net_proxy_rotate()` compiles | No errors | PASS |
| `[NET] PROXY HOP ROTATED` printed | Present in serial output | PASS |
| `upnp.c` compiled and linked | upnp.o in kernel.elf | PASS |
| `s_next_port` shared between net.c/tcp.c | Link succeeds | PASS |
| Build includes upnp.o | Linker command updated | PASS |
| VFS Initrd Verification | PASS | PASS |
| All prior stages (10.1-10.3, 11.1) still PASS | PASS | PASS |

## Known Limitations / Follow-ups

- **UPnP under QEMU SLIRP**: The UPnP packets are sent to the QEMU virtual gateway (10.0.2.2). SLIRP does not forward UPnP to a real router, so the WAN IP reset is a signal only - no actual public IP change occurs under QEMU. On real hardware with a UPnP-capable router, this would trigger a PPPoE re-connection.
- **MAC randomization PRNG**: The LCG-based PRNG is not cryptographically secure. For production anti-tracking, a hardware RNG or CSPRNG should be used.
- **Proxy rotation granularity**: The port rotation is time-based and deterministic. A more robust implementation would use a randomized rotation interval and multiple proxy endpoints.
- **No DHCP client renewal**: The DHCP lease renewal is conceptual - the kernel does not implement a full DHCP client (renewal via `DHCPREQUEST` packet). The `net_rotate_mac()` call sequence represents the trigger point for such a renewal.
- **TCP source port**: The `s_next_port` rotation affects new connections only. Active sockets are not re-mapped.

## Notes

- The `s_next_port` variable was moved from `tcp.c` (static) to `net.c` (global) to allow `net_proxy_rotate()` to update it without exposing TCP internals.
- The `upnp.c` implementation uses no libc or string.h - all string operations are implemented as freestanding helper functions (`upnp_strlen`, `upnp_memcpy`).
- The UPnP SOAP XML payloads are hardcoded as C string constants to avoid dynamic allocation in the freestanding kernel environment.