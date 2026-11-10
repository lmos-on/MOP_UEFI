#include <stdint.h>
#include "icmp.h"
#include "net.h"
#include "arp.h"
#include "tcp.h"
#include "udp.h"
#include "e1000.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - IPv4 + ICMP : implementation (Step 7.2)
 * ------------------------------------------------------------------------- */

static uint16_t s_ip_id;
static volatile uint16_t s_ping_id;
static volatile uint16_t s_ping_seq;
static volatile int      s_ping_got;

void icmp_ping_begin(uint16_t id, uint16_t seq)
{
    s_ping_id  = id;
    s_ping_seq = seq;
    s_ping_got = 0;
}

int icmp_ping_got(void)
{
    return s_ping_got;
}

void ip_receive(const uint8_t* frame, uint16_t len)
{
    const ipv4_hdr_t* ip;
    unsigned          ihl;

    if (len < 14u + sizeof(ipv4_hdr_t))
        return;
    ip  = (const ipv4_hdr_t*)(frame + 14);
    ihl = (unsigned)(ip->ver_ihl & 0x0Fu) * 4u;

    if ((ip->ver_ihl >> 4) != 4 || ihl < 20u || len < 14u + ihl)
        return;                                   /* not v4 / no options   */
    /* Dual-dialect checksum: RFC (BE) for the wide world, LE-consistent for
     * QEMU SLIRP's native paths (see the Step 7.3 doc).  Either verifies. */
    if (net_checksum(ip, (uint16_t)ihl) != 0 &&
        net_checksum_le(ip, (uint16_t)ihl) != 0) {
        kprintf("IP: bad header checksum from %s - dropped\r\n",
                net_ip_str(ip->src_ip));
        return;
    }
    if (ip->dst_ip != NET_IP)
        return;                                   /* not for us            */
    if ((net_ntohs(ip->flags_frag) & 0x3FFFu) != 0)
        return;                                   /* no fragment support   */

    if (ip->protocol == IP_PROTO_ICMP)
        icmp_receive(frame, len);
    else if (ip->protocol == 6)
        tcp_receive(frame, len);
    else if (ip->protocol == 17)
        udp_receive(frame, len);
    else
        kprintf("IP: proto %u from %s ignored\r\n",
                (unsigned)ip->protocol, net_ip_str(ip->src_ip));
}

void icmp_receive(const uint8_t* frame, uint16_t len)
{
    const ipv4_hdr_t* ip  = (const ipv4_hdr_t*)(frame + 14);
    const icmp_hdr_t* ic;
    unsigned          ihl = (unsigned)(ip->ver_ihl & 0x0Fu) * 4u;
    unsigned          icmp_len;

    if (len < 14u + ihl + sizeof(icmp_hdr_t))
        return;
    ic = (const icmp_hdr_t*)(frame + 14 + ihl);
    icmp_len = len - 14u - ihl;

    /* Validate ICMP checksum before accepting either type. */
    if (net_checksum(ic, (uint16_t)icmp_len) != 0 &&
        net_checksum_le(ic, (uint16_t)icmp_len) != 0) {
        kprintf("ICMP: bad checksum from %s - dropped\r\n",
                net_ip_str(ip->src_ip));
        return;
    }

    if (ic->type == 8) {
        /* Echo request for us: swap MACs + IPs, type 0, fresh checksums. */
        uint8_t         pkt[14 + 20 + 8 + ICMP_ECHO_PAYLOAD];
        ethernet_hdr_t* eth = (ethernet_hdr_t*)pkt;
        ipv4_hdr_t*     rip = (ipv4_hdr_t*)(pkt + 14);
        icmp_hdr_t*     ric = (icmp_hdr_t*)(pkt + 14 + 20);
        const uint8_t*  pl  = frame + 14 + ihl + 8;
        unsigned        pl_copy = icmp_len - 8u;
        const uint8_t*  dst_mac;
        unsigned        i;

        if (pl_copy > ICMP_ECHO_PAYLOAD)
            pl_copy = ICMP_ECHO_PAYLOAD;
        dst_mac = arp_lookup(ip->src_ip);
        if (!dst_mac) {
            kprintf("ICMP: echo request from %s but no ARP entry - dropped\r\n",
                    net_ip_str(ip->src_ip));
            return;
        }
        for (i = 0; i < 6u; i++) {
            eth->dst[i] = dst_mac[i];
            eth->src[i] = g_net_mac[i];
        }
        eth->type = net_htons(ETH_TYPE_IPV4);

        rip->ver_ihl      = 0x45;
        rip->dscp_ecn      = 0;
        rip->total_len     = net_htons((uint16_t)(20 + 8 + pl_copy));
        rip->identification = net_htons(s_ip_id++);
        rip->flags_frag    = 0;
        rip->ttl           = 64;
        rip->protocol      = IP_PROTO_ICMP;
        rip->checksum      = 0;
        rip->src_ip        = NET_IP;
        rip->dst_ip        = ip->src_ip;
        rip->checksum      = net_htons(net_checksum(rip, 20));

        ric->type     = 0;
        ric->code     = 0;
        ric->checksum = 0;
        ric->id       = ic->id;
        ric->seq      = ic->seq;
        for (i = 0; i < pl_copy; i++)
            pkt[14 + 20 + 8 + i] = pl[i];
        ric->checksum = net_htons(net_checksum(ric, (uint16_t)(8 + pl_copy)));

        kprintf("ICMP: echo request from %s (seq=%u) -> reply sent\r\n",
                net_ip_str(ip->src_ip), (unsigned)net_ntohs(ic->seq));
        e1000_send_packet(pkt, (uint16_t)(14 + 20 + 8 + pl_copy));
    } else if (ic->type == 0) {
        if (net_ntohs(ic->id) == s_ping_id &&
            net_ntohs(ic->seq) == s_ping_seq) {
            s_ping_got = 1;
            kprintf("ICMP: echo reply from %s (seq=%u)\r\n",
                    net_ip_str(ip->src_ip), (unsigned)net_ntohs(ic->seq));
        }
    }
}

int icmp_ping_send(uint32_t dst_ip, uint16_t id, uint16_t seq)
{
    /* Ethernet(14) + IPv4(20) + ICMP(8) + payload(32). */
    uint8_t         pkt[14 + 20 + 8 + ICMP_ECHO_PAYLOAD];
    ethernet_hdr_t* eth = (ethernet_hdr_t*)pkt;
    ipv4_hdr_t*     ip  = (ipv4_hdr_t*)(pkt + 14);
    icmp_hdr_t*     ic  = (icmp_hdr_t*)(pkt + 14 + 20);
    const uint8_t*  dst_mac;
    unsigned        i;

    if (!g_e1000_ready)
        return -1;
    dst_mac = arp_lookup(dst_ip);
    if (!dst_mac && (dst_ip & NET_MASK) != (NET_IP & NET_MASK))
        dst_mac = arp_lookup(NET_GW);  /* off-subnet: egress via the gateway */
    if (!dst_mac)
        return -1;                            /* resolve first via ARP     */

    for (i = 0; i < 6u; i++) {
        eth->dst[i] = dst_mac[i];
        eth->src[i] = g_net_mac[i];
    }
    eth->type = net_htons(ETH_TYPE_IPV4);

    ip->ver_ihl       = 0x45;
    ip->dscp_ecn       = 0;
    ip->total_len      = net_htons((uint16_t)(20 + 8 + ICMP_ECHO_PAYLOAD));
    ip->identification = net_htons(s_ip_id++);
    ip->flags_frag     = 0;
    ip->ttl            = 64;
    ip->protocol       = IP_PROTO_ICMP;
    ip->checksum       = 0;
    ip->src_ip         = NET_IP;
    ip->dst_ip         = dst_ip;
    ip->checksum       = net_htons(net_checksum(ip, 20));

    ic->type     = 8;
    ic->code     = 0;
    ic->checksum = 0;
    ic->id       = net_htons(id);
    ic->seq      = net_htons(seq);
    for (i = 0; i < ICMP_ECHO_PAYLOAD; i++)
        pkt[14 + 20 + 8 + i] = (uint8_t)('A' + (i % 26));
    ic->checksum = net_htons(net_checksum(ic, (uint16_t)(8 + ICMP_ECHO_PAYLOAD)));

    return e1000_send_packet(pkt, sizeof(pkt));
}