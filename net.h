#ifndef MOP_NET_H
#define MOP_NET_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Ethernet / IPv4 / ICMP packet layer (Step 7.2)
 *
 *  Wire layout cheatsheet (all multi-byte fields are big-endian on the wire;
 *  this x86 host is little-endian, so build with htons/htonl and parse with
 *  ntohs/ntohl):
 *
 *    Ethernet  dst[6] src[6] type(0x0806 ARP / 0x0800 IPv4)      = 14 bytes
 *    ARP       htype=1 ptype=0x0800 hlen=6 plen=4 opcode(1/2)      = 28 bytes
 *              sender{mac,ip} target{mac,ip}
 *    IPv4      ver/IHL=0x45, total_len, id, flags/frag, ttl=64,
 *              proto=1 (ICMP), checksum, src, dst                 = 20 bytes
 *    ICMP      type(8 req / 0 reply) code=0 checksum id seq        = 8 bytes
 *
 *  Our address plan matches QEMU user-net defaults: IP 10.0.2.15/24,
 *  gateway 10.0.2.2.  net_receive() is the RX dispatcher the e1000 driver
 *  calls per frame (registered by net_init); ip_receive() lives in icmp.c.
 * ------------------------------------------------------------------------- */

#define ETH_TYPE_ARP   0x0806u
#define ETH_TYPE_IPV4  0x0800u

#define IP_PROTO_ICMP  1u

#define IPV4(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
     ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

#define NET_IP    IPV4(10, 0, 2, 15)      /* this kernel under QEMU user-net  */
#define NET_GW    IPV4(10, 0, 2, 2)       /* SLIRP gateway (pingable)          */
#define NET_MASK  IPV4(255, 255, 255, 0)

typedef struct __attribute__((packed)) ethernet_hdr {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;
} ethernet_hdr_t;

typedef struct __attribute__((packed)) arp_hdr {
    uint16_t hw_type;                     /* 1 = Ethernet                      */
    uint16_t proto_type;                  /* 0x0800 = IPv4                     */
    uint8_t  hw_len;                      /* 6                                 */
    uint8_t  proto_len;                   /* 4                                 */
    uint16_t opcode;                      /* 1 = request, 2 = reply            */
    uint8_t  sender_mac[6];
    uint32_t sender_ip;
    uint8_t  target_mac[6];
    uint32_t target_ip;
} arp_hdr_t;

typedef struct __attribute__((packed)) ipv4_hdr {
    uint8_t  ver_ihl;                     /* 0x45 = v4, 5 words, no options    */
    uint8_t  dscp_ecn;
    uint16_t total_len;
    uint16_t identification;
    uint16_t flags_frag;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
} ipv4_hdr_t;

typedef struct __attribute__((packed)) icmp_hdr {
    uint8_t  type;                        /* 8 = echo request, 0 = echo reply  */
    uint8_t  code;                        /* 0                                 */
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} icmp_hdr_t;

static inline uint16_t net_htons(uint16_t v)
{
    return (uint16_t)((v << 8) | (v >> 8));
}

static inline uint16_t net_ntohs(uint16_t v)
{
    return net_htons(v);
}

static inline uint32_t net_htonl(uint32_t v)
{
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) |
           ((v & 0xFF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}

static inline uint32_t net_ntohl(uint32_t v)
{
    return net_htonl(v);
}

/* Standard 16-bit ones'-complement checksum (IPv4 header, ICMP message).
 * A correct received header sums to 0 when the checksum field is included. */
uint16_t net_checksum(const void* data, uint16_t len);

/* Incremental form for pseudo-headers: feed raw wire bytes in pieces, then
 * fold+complement once at the end.  _le variants use native (little-endian)
 * word order - see the Step 7.3 doc ("checksum dialects"): QEMU SLIRP emits
 * LE-summed checksums on its native paths, while NAT-rewritten datagrams
 * carry RFC-correct (BE) ones.  Transmit always uses BE; receive accepts a
 * packet when EITHER dialect verifies, so both SLIRP flavors pass while
 * genuine corruption (valid in neither) still drops. */
uint32_t net_csum_add(uint32_t sum, const void* data, uint16_t len);
uint16_t net_csum_final(uint32_t sum);
uint32_t net_csum_add_le(uint32_t sum, const void* data, uint16_t len);
uint16_t net_checksum_le(const void* data, uint16_t len);

/* Per-packet IPv4 identification allocator shared by UDP/TCP. */
uint16_t net_ip_id_next(void);

/* Dotted-quad formatting (two rotating static buffers, so src+dst fit one
 * kprintf line) and strict dotted-quad parsing (1 = ok). */
const char* net_ip_str(uint32_t ip);
int         net_parse_ip(const char* s, uint32_t* out);
int         net_parse_port(const char* s, uint16_t* out);

/* Mini DNS Client: sends a UDP A-record query to the QEMU SLIRP DNS server
 * (10.0.2.3:53), polls for the reply, and returns the first IPv4 answer or 0
 * on failure.  Uses kprintf diagnostics ([DNS] ...) on COM1/VGA. */
uint32_t dns_resolve(const char* domain_name);

/* Latch our MAC, register net_receive with the e1000 RX path, log config. */
void net_init(void);

/* Step 11.2: Dynamic MAC spoofing and rotation. */
void net_spoof_mac(void);
const uint8_t* net_rotate_mac(void);

/* Step 13.4: the interface address pair the stack is really using.  The
 * GUI's network menu reads them through these accessors, so the menu always
 * shows the live address instead of a hard-coded constant. */
uint32_t net_get_ip(void);
uint32_t net_get_gateway(void);

/* Renew the interface lease: rotate the MAC (the kernel's DHCP-renewal
 * trigger, see Step 11.2), drop the stale ARP entries and re-resolve the
 * gateway.  Returns 1 when the gateway answered, 0 on timeout. */
int net_dhcp_renew(void);

/* Step 11.3: UPnP gateway reset trigger. */
void net_upnp_reset(void);

/* Step 11.3: Proxy hop rotation layer. */
void net_proxy_rotate(void);

/* Step 10.2 big-net-lock: one PLAIN spinlock serializing the ENTIRE net
 * path (e1000 rings, ARP/ICMP/UDP/TCP engine globals, socket tables, RAW
 * ring, udp TX scratch). Plain = IRQs untouched, because paths below SLEEP
 * (ARP miss, TCP FIN wait need PIT ticks; an irqsave lock would freeze the
 * holder's CPU and wedge sleep_ms). Safe exactly because NO IRQ handler on
 * any CPU takes this lock (PIT/keyboard/LAPIC handlers never touch net):
 * spinners keep IF=1, stay preemptible, always progress. Inner drivers stay
 * lock-free; ALL entry points (socket syscalls, shell net commands, pumps)
 * hold it across the call. Lock order: net_lock -> print_lock only. */
void net_lock_acquire(void);
void net_unlock(void);

/* RX dispatcher: ethertype demux into arp_receive / ip_receive. */
void net_receive(const uint8_t* frame, uint16_t len);

extern uint8_t g_net_mac[6];
extern uint16_t s_next_port;

#endif /* MOP_NET_H */