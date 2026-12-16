#include <stdint.h>
#include "arp.h"
#include "net.h"
#include "e1000.h"
#include "pit.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - ARP : implementation (Step 7.2)
 * ------------------------------------------------------------------------- */

static struct {
    uint32_t ip;
    uint8_t  mac[6];
    uint8_t  valid;
} s_tab[ARP_TABLE_N];

static unsigned s_next;

const uint8_t* arp_lookup(uint32_t ip)
{
    unsigned i;

    for (i = 0; i < ARP_TABLE_N; i++) {
        if (s_tab[i].valid && s_tab[i].ip == ip)
            return s_tab[i].mac;
    }
    return 0;
}

void arp_update(uint32_t ip, const uint8_t* mac)
{
    unsigned i, k;

    for (i = 0; i < ARP_TABLE_N; i++) {
        if (s_tab[i].valid && s_tab[i].ip == ip) {
            for (k = 0; k < 6u; k++)
                s_tab[i].mac[k] = mac[k];
            return;
        }
    }
    i = s_next++ % ARP_TABLE_N;           /* first free, else round-robin   */
    s_tab[i].ip = ip;
    for (k = 0; k < 6u; k++)
        s_tab[i].mac[k] = mac[k];
    s_tab[i].valid = 1;
}

void arp_flush(void)
{
    unsigned i;

    for (i = 0; i < ARP_TABLE_N; i++)
        s_tab[i].valid = 0;
}

static void arp_log_mac(const uint8_t* mac)
{
    kprintf("%x:%x:%x:%x:%x:%x",
            (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
            (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
}

void arp_request(uint32_t target_ip)
{
    /* Ethernet(14) + ARP(28): broadcast, opcode 1, target MAC zeroed. */
    uint8_t         pkt[14 + 28];
    ethernet_hdr_t* eth = (ethernet_hdr_t*)pkt;
    arp_hdr_t*      arp = (arp_hdr_t*)(pkt + 14);
    unsigned        i;

    if (!g_e1000_ready)
        return;
    for (i = 0; i < 6u; i++) {
        eth->dst[i] = 0xFFu;
        eth->src[i] = g_net_mac[i];
        arp->sender_mac[i] = g_net_mac[i];
        arp->target_mac[i] = 0;
    }
    eth->type       = net_htons(ETH_TYPE_ARP);
    arp->hw_type    = net_htons(1);
    arp->proto_type = net_htons(ETH_TYPE_IPV4);
    arp->hw_len     = 6;
    arp->proto_len  = 4;
    arp->opcode     = net_htons(1);
    arp->sender_ip  = NET_IP;
    arp->target_ip  = target_ip;

    kprintf("ARP: request who-has %s\r\n", net_ip_str(target_ip));
    e1000_send_packet(pkt, sizeof(pkt));
}

void arp_receive(const uint8_t* frame, uint16_t len)
{
    const arp_hdr_t* arp;
    uint16_t         opcode;

    if (len < 14u + sizeof(arp_hdr_t))
        return;
    arp = (const arp_hdr_t*)(frame + 14);

    if (net_ntohs(arp->hw_type) != 1 || net_ntohs(arp->proto_type) != 0x0800 ||
        arp->hw_len != 6 || arp->proto_len != 4)
        return;                                   /* not Ethernet/IPv4 ARP   */

    opcode = net_ntohs(arp->opcode);
    arp_update(arp->sender_ip, arp->sender_mac);  /* hear-and-cache          */

    if (opcode == 1) {
        if (arp->target_ip != NET_IP)
            return;                               /* not for us              */
        /* Unicast reply: opcode 2, we are the sender now. */
        {
            uint8_t         pkt[14 + 28];
            ethernet_hdr_t* eth = (ethernet_hdr_t*)pkt;
            arp_hdr_t*      rep = (arp_hdr_t*)(pkt + 14);
            unsigned        i;

            for (i = 0; i < 6u; i++) {
                eth->dst[i]       = arp->sender_mac[i];
                eth->src[i]       = g_net_mac[i];
                rep->sender_mac[i] = g_net_mac[i];
                rep->target_mac[i] = arp->sender_mac[i];
            }
            eth->type       = net_htons(ETH_TYPE_ARP);
            rep->hw_type    = net_htons(1);
            rep->proto_type = net_htons(ETH_TYPE_IPV4);
            rep->hw_len     = 6;
            rep->proto_len  = 4;
            rep->opcode     = net_htons(2);
            rep->sender_ip  = NET_IP;
            rep->target_ip  = arp->sender_ip;

            kprintf("ARP: request for us from %s (",
                    net_ip_str(arp->sender_ip));
            arp_log_mac(arp->sender_mac);
            kprintf(") -> reply sent\r\n");
            e1000_send_packet(pkt, sizeof(pkt));
        }
    } else if (opcode == 2) {
        kprintf("ARP: reply cached %s at ", net_ip_str(arp->sender_ip));
        arp_log_mac(arp->sender_mac);
        kprintf("\r\n");
    }
}

int arp_resolve(uint32_t ip, unsigned tries, unsigned wait_ms)
{
    unsigned t;

    for (t = 0; t < tries; t++) {
        unsigned waited;

        if (arp_lookup(ip))
            return 1;
        arp_request(ip);
        for (waited = 0; waited < wait_ms; waited += 10u) {
            e1000_poll_rx();                  /* the reply lands here      */
            if (arp_lookup(ip))
                return 1;
            sleep_ms(10);
        }
    }
    return arp_lookup(ip) != 0;
}

void arp_print_table(void)
{
    unsigned i;
    unsigned n = 0;

    kprintf("ARP cache (ours %s):\r\n", net_ip_str(NET_IP));
    for (i = 0; i < ARP_TABLE_N; i++) {
        if (!s_tab[i].valid)
            continue;
        kprintf("  %s at ", net_ip_str(s_tab[i].ip));
        arp_log_mac(s_tab[i].mac);
        kprintf("\r\n");
        n++;
    }
    if (!n)
        kprintf("  <empty> - try 'ping 10.0.2.2'\r\n");
}