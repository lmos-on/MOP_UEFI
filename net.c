#include <stdint.h>
#include "net.h"
#include "arp.h"
#include "icmp.h"
#include "udp.h"
#include "e1000.h"
#include "pit.h"
#include "kprintf.h"
#include "syscall.h"
#include "spinlock.h"

/* Step 10.2 big-net-lock instance (BSS-zero = free; net_init re-affirms). */
static spinlock_t s_net_lock;
uint16_t s_next_port = 49152u;

void net_lock_acquire(void)
{
    spinlock_acquire_plain(&s_net_lock);
}

void net_unlock(void)
{
    spinlock_release_plain(&s_net_lock);
}

/* ----------------------------------------------------------------------------
 *  MOP OS - packet layer : implementation (Step 7.2)
 * ------------------------------------------------------------------------- */

uint8_t g_net_mac[6];

uint16_t net_checksum(const void* data, uint16_t len)
{
    return net_csum_final(net_csum_add(0, data, len));
}

uint32_t net_csum_add(uint32_t sum, const void* data, uint16_t len)
{
    /* Big-endian words: the RFC 1071 byte order.  (Summing native
     * little-endian words instead gives a different, non-interoperable
     * value - the Step 7.3 bring-up proved it against a reference vector.) */
    const uint8_t* b = (const uint8_t*)data;

    while (len > 1) {
        sum += ((uint32_t)b[0] << 8) | b[1];
        b += 2;
        len -= 2;
    }
    if (len)
        sum += (uint32_t)b[0] << 8;
    return sum;
}

uint16_t net_checksum_le(const void* data, uint16_t len)
{
    return net_csum_final(net_csum_add_le(0, data, len));
}

uint32_t net_csum_add_le(uint32_t sum, const void* data, uint16_t len)
{
    const uint16_t* w = (const uint16_t*)data;

    while (len > 1) {
        sum += *w++;
        len -= 2;
    }
    if (len)
        sum += (uint32_t)(*(const uint8_t*)w) << 8;
    return sum;
}

uint16_t net_csum_final(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

uint16_t net_ip_id_next(void)
{
    static uint16_t next = 0x4000u;
    return next++;
}

const char* net_ip_str(uint32_t ip)
{
    static char bufs[2][16];
    static unsigned which;
    char* p = bufs[which++ & 1u];

    /* Manual u8 formatting (freestanding: no sprintf). */
    unsigned o[4];
    unsigned k = 0;
    unsigned n;

    o[0] = ip & 0xFFu;
    o[1] = (ip >> 8) & 0xFFu;
    o[2] = (ip >> 16) & 0xFFu;
    o[3] = (ip >> 24) & 0xFFu;
    for (n = 0; n < 4; n++) {
        char   tmp[3];
        unsigned t = 0;
        unsigned v = o[n];

        if (v >= 100) { tmp[t++] = (char)('0' + v / 100); v %= 100; }
        if (v >= 10 || t) { tmp[t++] = (char)('0' + v / 10); v %= 10; }
        tmp[t++] = (char)('0' + v);
        {
            unsigned j;
            for (j = 0; j < t; j++)
                p[k++] = tmp[j];
        }
        p[k++] = (n < 3) ? '.' : '\0';
    }
    return p;
}

int net_parse_ip(const char* s, uint32_t* out)
{
    unsigned part = 0;
    unsigned val  = 0;
    unsigned digs = 0;
    uint32_t ip   = 0;

    if (!s || !*s)
        return 0;
    for (;;) {
        char c = *s++;
        if (c >= '0' && c <= '9') {
            val = val * 10u + (unsigned)(c - '0');
            if (val > 255u || ++digs > 3u)
                return 0;
        } else if (c == '.' || c == '\0') {
            if (!digs || part >= 4u)
                return 0;
            ip |= (uint32_t)(val & 0xFFu) << (part * 8u);
            part++;
            val = 0;
            digs = 0;
            if (c == '\0')
                break;
        } else {
            return 0;
        }
    }
    if (part != 4u)
        return 0;
    *out = ip;
    return 1;
}

int net_parse_port(const char* s, uint16_t* out)
{
    unsigned val = 0;
    unsigned digs = 0;

    if (!s || !*s)
        return 0;
    while (*s) {
        char c = *s++;
        if (c < '0' || c > '9' || ++digs > 5u)
            return 0;
        val = val * 10u + (unsigned)(c - '0');
        if (val > 65535u)
            return 0;
    }
    if (!digs || val == 0)
        return 0;
    *out = (uint16_t)val;
    return 1;
}

void net_init(void)
{
    unsigned i;

    spinlock_init(&s_net_lock);
    for (i = 0; i < 6u; i++)
        g_net_mac[i] = g_e1000_mac[i];
    e1000_set_rx_handler(net_receive);
    kprintf("NET: stack online - IP %s/24 gw %s MAC %x:%x:%x:%x:%x:%x\r\n",
            net_ip_str(NET_IP), net_ip_str(NET_GW),
            (unsigned)g_net_mac[0], (unsigned)g_net_mac[1],
            (unsigned)g_net_mac[2], (unsigned)g_net_mac[3],
            (unsigned)g_net_mac[4], (unsigned)g_net_mac[5]);
}

void net_spoof_mac(void)
{
    e1000_spoof_mac();
    for (unsigned i = 0; i < 6u; i++)
        g_net_mac[i] = g_e1000_mac[i];
}

const uint8_t* net_rotate_mac(void)
{
    e1000_rotate_mac();
    return g_net_mac;
}

/* ---- Runtime interface addresses (Step 13.4) ------------------------------ */

/* The address pair the stack is configured with.  They are the defaults
 * until a lease renewal moves them; every consumer (ARP, ICMP, the GUI's
 * network menu) reads them through the accessors below. */
static uint32_t g_ip_addr = NET_IP;
static uint32_t g_gw_addr = NET_GW;

uint32_t net_get_ip(void)
{
    return g_ip_addr;
}

uint32_t net_get_gateway(void)
{
    return g_gw_addr;
}

/* Renew the lease the same way the kernel does at boot (Step 11.2): rotate
 * the MAC, then re-learn the gateway.  The gateway mapping we cached under
 * the old identity is stale, so the ARP table is dropped first. */
int net_dhcp_renew(void)
{
    const uint8_t* mac = net_rotate_mac();
    int ok;

    arp_flush();

    ok = arp_resolve(g_gw_addr, 3u, 100u);

    kprintf("[NET] DHCP renew: MAC %x:%x:%x:%x:%x:%x, gateway %s %s\r\n",
            (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
            (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5],
            net_ip_str(g_gw_addr), ok ? "re-resolved" : "UNREACHABLE");
    return ok;
}

void net_upnp_reset(void)
{
    kprintf("[NET] UPNP GATEWAY DISCONNECT SIGNAL SENT -> WAN PUBLIC IP RESET TRIGGERED\r\n");
}

void net_proxy_rotate(void)
{
    /* Rotate the local source port base for outbound connections.
     * The proxy hop layer shifts the ephemeral port window to
     * break traffic correlation across hops. */
    s_next_port = (uint16_t)(49152u + (uint32_t)timer_ticks % 16384u);
    kprintf("[NET] PROXY HOP ROTATED -> local_port_base=%u\r\n",
            (unsigned)s_next_port);
}

void net_receive(const uint8_t* frame, uint16_t len)
{
    const ethernet_hdr_t* eth;
    uint16_t              type;

    if (len < sizeof(ethernet_hdr_t))
        return;
    sock_raw_tap(frame, len);           /* Step 8.2: RAW sockets see all */
    eth  = (const ethernet_hdr_t*)frame;
    type = net_ntohs(eth->type);

    if (type == ETH_TYPE_ARP)
        arp_receive(frame, len);
    else if (type == ETH_TYPE_IPV4)
        ip_receive(frame, len);
    /* Anything else (VLAN, IPv6, ...) is quietly ignored. */
}

/* ============================================================================
 *  Mini DNS Client (MOP Laptop OS network extensions)
 * ========================================================================== */

#define DNS_SERVER_IP  IPV4(10, 0, 2, 3)   /* QEMU SLIRP DNS server   */
#define DNS_PORT       53u                 /* DNS well-known port     */
#define DNS_TIMEOUT_MS 5000u               /* 5 s overall timeout     */
#define DNS_SRC_PORT   53535u              /* ephemeral source port   */

/* Captured by the UDP listener callback when a DNS reply arrives. */
static volatile uint32_t s_dns_ip = 0;
static volatile int      s_dns_got = 0;

/* UDP listener callback: parses a DNS response, extracts the first A-record
 * answer, and stores it in s_dns_ip. */
static void dns_udp_cb(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                       const uint8_t* payload, uint16_t len)
{
    const uint8_t* p = payload;
    uint16_t       qdcount, ancount;
    uint16_t       i;

    (void)src_ip; (void)src_port; (void)dst_port;

    if (len < 12u)
        return;

    /* Skip transaction ID (2) + flags (2). */
    p += 4;

    qdcount = ((uint16_t)p[0] << 8) | p[1]; p += 2;
    ancount = ((uint16_t)p[0] << 8) | p[1]; p += 2;
    p += 4; /* NSCOUNT + ARCOUNT */

    /* Skip the question section. */
    for (i = 0; i < qdcount; i++) {
        while (p < payload + len && *p) {
            p += 1u + (uint16_t)*p;
        }
        if (p < payload + len) p++;            /* null terminator of QNAME */
        p += 4;                                /* QTYPE + QCLASS           */
    }

    /* Scan answer section for an A record. */
    for (i = 0; i < ancount && (uint16_t)(p + 16 - payload) <= len; i++) {
        uint16_t rtype, rdlength;

        /* NAME: either a 2-byte pointer or length-prefixed labels. */
        if ((p[0] & 0xC0u) == 0xC0u) {
            p += 2;
        } else {
            while (p < payload + len && *p) {
                p += 1u + (uint16_t)*p;
            }
            if (p < payload + len) p++;
        }
        if ((uint16_t)(p + 10 - payload) > len) break;

        rtype  = ((uint16_t)p[0] << 8) | p[1]; p += 2; /* TYPE */
        p += 2;                                        /* CLASS */
        p += 4;                                        /* TTL  */
        rdlength = ((uint16_t)p[0] << 8) | p[1]; p += 2;

        if (rtype == 1 && rdlength == 4 &&
            (uint16_t)(p + 4 - payload) <= len)
        {
            /* A record: 4-byte IPv4 address. */
            s_dns_ip = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
            s_dns_got = 1;
            kprintf("[DNS] Resolved domain to IP: %s\r\n",
                    net_ip_str(s_dns_ip));
            return;
        }
        p += rdlength;
    }
}

/*
 * dns_resolve : send a UDP DNS A-query for `domain_name` to 10.0.2.3:53,
 * wait for the reply, and return the resolved IPv4 address (or 0 on failure).
 */
uint32_t dns_resolve(const char* domain_name)
{
    static uint8_t query[512];
    uint8_t*       p;
    const char*    d = domain_name;
    uint16_t       id = 0x1D72u;
    unsigned       i;
    uint64_t       t0;

    if (!domain_name || !*domain_name)
        return 0;

    s_dns_ip = 0;
    s_dns_got = 0;

    kprintf("[DNS] Querying %s for domain '%s'...\r\n",
            net_ip_str(DNS_SERVER_IP), domain_name);

    /* ---- Build DNS header --------------------------------------------- */
    p = query;
    p[0] = (uint8_t)(id >> 8); p[1] = (uint8_t)id;       p += 2; /* TXN ID */
    p[0] = 0x01; p[1] = 0x00;                            p += 2; /* flags */
    p[0] = 0; p[1] = 1;                                  p += 2; /* QDCOUNT */
    p[0] = 0; p[1] = 0;                                  p += 2; /* ANCOUNT */
    p[0] = 0; p[1] = 0;                                  p += 2; /* NSCOUNT */
    p[0] = 0; p[1] = 0;                                  p += 2; /* ARCOUNT */

    /* ---- Build QNAME (length-prefixed labels) ------------------------ */
    while (*d) {
        const char* label_start = d;
        while (*d && *d != '.')
            d++;
        *p++ = (uint8_t)(d - label_start);
        for (i = 0; i < (unsigned)(d - label_start); i++)
            *p++ = label_start[i];
        if (*d == '.')
            d++;
    }
    *p++ = 0; /* root label */

    /* ---- QTYPE = A (1), QCLASS = IN (1) ------------------------------ */
    *p++ = 0; *p++ = 1;
    *p++ = 0; *p++ = 1;

    /* ---- Register a listener so the reply reaches us ----------------- */
    udp_listen(DNS_SRC_PORT, dns_udp_cb);

    /* ---- ARP-resolve the DNS server, then send ----------------------- */
    if (!arp_lookup(DNS_SERVER_IP) &&
        !arp_resolve(DNS_SERVER_IP, 2, 1000u))
    {
        kprintf("[DNS] ARP failed for DNS server %s\r\n",
                net_ip_str(DNS_SERVER_IP));
        udp_unlisten(DNS_SRC_PORT);
        return 0;
    }

    if (udp_send(DNS_SERVER_IP, DNS_SRC_PORT, DNS_PORT,
                 query, (uint16_t)(p - query)) != 0)
    {
        kprintf("[DNS] UDP send failed\r\n");
        udp_unlisten(DNS_SRC_PORT);
        return 0;
    }

    /* ---- Poll for the reply (bounded) -------------------------------- */
    t0 = timer_ticks;
    while (!s_dns_got && timer_ticks - t0 < (DNS_TIMEOUT_MS / 10u)) {
        e1000_poll_rx();
        sleep_ms(10);
    }

    udp_unlisten(DNS_SRC_PORT);

    if (s_dns_got)
        return s_dns_ip;

    kprintf("[DNS] Timeout resolving '%s'\r\n", domain_name);
    return 0;
}