#include <stdint.h>
#include "udp.h"
#include "net.h"
#include "arp.h"
#include "e1000.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - UDP : implementation (Step 7.3)
 * ------------------------------------------------------------------------- */

#define UDP_MAX_PAYLOAD  1476u            /* 1518 - eth(14) - ip(20) - udp(8) */
#define UDP_LISTEN_N     8u

static struct {
    uint16_t        port;
    udp_listener_cb cb;
    uint8_t         used;
} s_listeners[UDP_LISTEN_N];

/* RX verdict over the segment WITH its checksum field: valid in either
 * dialect (BE for rewritten/NAT traffic, LE-consistent for SLIRP native). */
static int udp_checksum_ok(uint32_t src, uint32_t dst, const void* udp,
                           uint16_t udp_len)
{
    uint8_t  pseudo[12];
    uint32_t sum;

    pseudo[0] = (uint8_t)(src & 0xFFu);
    pseudo[1] = (uint8_t)((src >> 8) & 0xFFu);
    pseudo[2] = (uint8_t)((src >> 16) & 0xFFu);
    pseudo[3] = (uint8_t)((src >> 24) & 0xFFu);
    pseudo[4] = (uint8_t)(dst & 0xFFu);
    pseudo[5] = (uint8_t)((dst >> 8) & 0xFFu);
    pseudo[6] = (uint8_t)((dst >> 16) & 0xFFu);
    pseudo[7] = (uint8_t)((dst >> 24) & 0xFFu);
    pseudo[8]  = 0;
    pseudo[9]  = 17;
    pseudo[10] = (uint8_t)((udp_len >> 8) & 0xFFu);
    pseudo[11] = (uint8_t)(udp_len & 0xFFu);

    sum = net_csum_add(0, pseudo, 12);
    sum = net_csum_add(sum, udp, udp_len);
    if (net_csum_final(sum) == 0)
        return 1;
    sum = net_csum_add_le(0, pseudo, 12);
    sum = net_csum_add_le(sum, udp, udp_len);
    return net_csum_final(sum) == 0;
}

/* TX checksum value (RFC order) over a header with a zeroed field. */
static uint16_t udp_checksum(uint32_t src, uint32_t dst, const void* udp,
                             uint16_t udp_len)
{
    uint8_t  pseudo[12];
    uint32_t sum;

    pseudo[0] = (uint8_t)(src & 0xFFu);
    pseudo[1] = (uint8_t)((src >> 8) & 0xFFu);
    pseudo[2] = (uint8_t)((src >> 16) & 0xFFu);
    pseudo[3] = (uint8_t)((src >> 24) & 0xFFu);
    pseudo[4] = (uint8_t)(dst & 0xFFu);
    pseudo[5] = (uint8_t)((dst >> 8) & 0xFFu);
    pseudo[6] = (uint8_t)((dst >> 16) & 0xFFu);
    pseudo[7] = (uint8_t)((dst >> 24) & 0xFFu);
    pseudo[8]  = 0;
    pseudo[9]  = 17;
    pseudo[10] = (uint8_t)((udp_len >> 8) & 0xFFu);
    pseudo[11] = (uint8_t)(udp_len & 0xFFu);

    sum = net_csum_add(0, pseudo, 12);
    sum = net_csum_add(sum, udp, udp_len);
    return net_csum_final(sum);
}

int udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
             const void* payload, uint16_t len)
{
    /* Ethernet(14) + IPv4(20) + UDP(8) + payload; static buffer, no 1.5 KiB
     * stack frame (e1000_send_packet copies synchronously, so sharing is
     * safe on this single-tasking TX path). */
    static uint8_t  pkt[14 + 20 + 8 + UDP_MAX_PAYLOAD];
    ethernet_hdr_t* eth = (ethernet_hdr_t*)pkt;
    ipv4_hdr_t*     ip  = (ipv4_hdr_t*)(pkt + 14);
    udp_hdr_t*      uh  = (udp_hdr_t*)(pkt + 14 + 20);
    const uint8_t*  pl  = (const uint8_t*)payload;
    const uint8_t*  dst_mac;
    uint16_t        csum;
    unsigned        i;

    if (!g_e1000_ready || !payload || len > UDP_MAX_PAYLOAD)
        return -1;
    dst_mac = arp_lookup(dst_ip);
    if (!dst_mac)
        return -1;                            /* resolve first via ARP     */

    for (i = 0; i < 6u; i++) {
        eth->dst[i] = dst_mac[i];
        eth->src[i] = g_net_mac[i];
    }
    eth->type = net_htons(ETH_TYPE_IPV4);

    ip->ver_ihl       = 0x45;
    ip->dscp_ecn       = 0;
    ip->total_len      = net_htons((uint16_t)(20 + 8 + len));
    ip->identification = net_htons(net_ip_id_next());
    ip->flags_frag     = 0;
    ip->ttl            = 64;
    ip->protocol       = 17;
    ip->checksum       = 0;
    ip->src_ip         = NET_IP;
    ip->dst_ip         = dst_ip;
    ip->checksum       = net_htons(net_checksum(ip, 20));

    uh->src_port = net_htons(src_port);
    uh->dst_port = net_htons(dst_port);
    uh->length   = net_htons((uint16_t)(8 + len));
    uh->checksum = 0;
    for (i = 0; i < len; i++)
        pkt[14 + 20 + 8 + i] = pl[i];
    csum = udp_checksum(NET_IP, dst_ip, uh, (uint16_t)(8 + len));
    /* A computed 0 transmits as 0xFFFF (0 on the wire means "no checksum"). */
    uh->checksum = (csum == 0) ? 0xFFFFu : net_htons(csum);

    return e1000_send_packet(pkt, (uint16_t)(14 + 20 + 8 + len));
}

void udp_receive(const uint8_t* frame, uint16_t len)
{
    const ipv4_hdr_t* ip  = (const ipv4_hdr_t*)(frame + 14);
    unsigned          ihl = (unsigned)(ip->ver_ihl & 0x0Fu) * 4u;
    const udp_hdr_t*  uh;
    unsigned          ulen;
    unsigned          i;

    if (len < 14u + ihl + sizeof(udp_hdr_t))
        return;
    uh   = (const udp_hdr_t*)(frame + 14 + ihl);
    ulen = net_ntohs(uh->length);
    if (ulen < 8u || len < 14u + ihl + ulen)
        return;

    if (uh->checksum != 0) {
        if (!udp_checksum_ok(ip->src_ip, ip->dst_ip, uh, ulen)) {
            kprintf("UDP: bad checksum from %s - dropped\r\n",
                    net_ip_str(ip->src_ip));
            return;
        }
    }

    for (i = 0; i < UDP_LISTEN_N; i++) {
        if (s_listeners[i].used &&
            s_listeners[i].port == net_ntohs(uh->dst_port)) {
            s_listeners[i].cb(ip->src_ip, net_ntohs(uh->src_port),
                              net_ntohs(uh->dst_port),
                              (const uint8_t*)uh + 8, (uint16_t)(ulen - 8u));
            return;
        }
    }
    kprintf("UDP: %u bytes for unlistened port %u from %s - dropped\r\n",
            (unsigned)(ulen - 8u), (unsigned)net_ntohs(uh->dst_port),
            net_ip_str(ip->src_ip));
}

int udp_listen(uint16_t port, udp_listener_cb cb)
{
    unsigned i;

    if (!cb)
        return -1;
    for (i = 0; i < UDP_LISTEN_N; i++) {
        if (s_listeners[i].used && s_listeners[i].port == port) {
            s_listeners[i].cb = cb;           /* re-arm                      */
            return 0;
        }
    }
    for (i = 0; i < UDP_LISTEN_N; i++) {
        if (!s_listeners[i].used) {
            s_listeners[i].used = 1;
            s_listeners[i].port = port;
            s_listeners[i].cb   = cb;
            return 0;
        }
    }
    return -1;
}

void udp_unlisten(uint16_t port)
{
    unsigned i;

    for (i = 0; i < UDP_LISTEN_N; i++) {
        if (s_listeners[i].used && s_listeners[i].port == port) {
            s_listeners[i].used = 0;
            s_listeners[i].cb   = 0;
        }
    }
}