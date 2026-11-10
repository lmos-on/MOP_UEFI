#include <stdint.h>
#include "tcp.h"
#include "net.h"
#include "arp.h"
#include "e1000.h"
#include "pit.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - TCP : implementation (Step 7.3)
 * ------------------------------------------------------------------------- */

static tcp_state_t s_state;
static uint32_t    s_remote_ip;
static uint16_t    s_remote_port;
static uint16_t    s_local_port;
static uint32_t    s_snd_una;
static uint32_t    s_snd_nxt;
static uint32_t    s_rcv_nxt;

static uint8_t  s_rxbuf[TCP_RX_CAP];
static uint16_t s_rxlen;

static uint8_t  s_lastseg[TCP_MAX_SEG];
static uint16_t s_lastlen;

static unsigned  s_syn_retries;
static unsigned  s_data_retries;
static uint64_t  s_last_tx;
static uint32_t  s_iss       = 0x1D720000u;

/* Pseudo-header checksum over an explicit 12-byte header + the segment. */
static uint16_t tcp_checksum(uint32_t src, uint32_t dst, const void* seg,
                             uint16_t seg_len)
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
    pseudo[9]  = 6;
    pseudo[10] = (uint8_t)((seg_len >> 8) & 0xFFu);
    pseudo[11] = (uint8_t)(seg_len & 0xFFu);

    sum = net_csum_add(0, pseudo, 12);
    sum = net_csum_add(sum, seg, seg_len);
    return net_csum_final(sum);
}

/* RX verdict: accept when the segment verifies in EITHER dialect (BE for
 * the wide world, LE-consistent for SLIRP's native paths). */
static int tcp_checksum_ok(uint32_t src, uint32_t dst, const void* seg,
                           uint16_t seg_len)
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
    pseudo[9]  = 6;
    pseudo[10] = (uint8_t)((seg_len >> 8) & 0xFFu);
    pseudo[11] = (uint8_t)(seg_len & 0xFFu);

    sum = net_csum_add(0, pseudo, 12);
    sum = net_csum_add(sum, seg, seg_len);
    if (net_csum_final(sum) == 0)
        return 1;
    sum = net_csum_add_le(0, pseudo, 12);
    sum = net_csum_add_le(sum, seg, seg_len);
    return net_csum_final(sum) == 0;
}

/* Frame assembly lives in a static buffer (no 1.5 KiB stack frames). */
static uint8_t s_txframe[14 + 20 + 20 + TCP_MAX_SEG];

/* flags: TCP_FLAG_*; payload may be NULL iff len == 0.  Uses snd_nxt as the
 * sequence number but does NOT advance it (caller accounts SYN/FIN/data). */
static int tcp_tx(uint8_t flags, const void* payload, uint16_t len)
{
    ethernet_hdr_t* eth = (ethernet_hdr_t*)s_txframe;
    ipv4_hdr_t*     ip  = (ipv4_hdr_t*)(s_txframe + 14);
    tcp_hdr_t*      th  = (tcp_hdr_t*)(s_txframe + 14 + 20);
    const uint8_t*  pl  = (const uint8_t*)payload;
    const uint8_t*  dst_mac;
    unsigned        i;

    if (!g_e1000_ready || len > TCP_MAX_SEG)
        return -1;
    dst_mac = arp_lookup(s_remote_ip);
    if (!dst_mac)
        return -1;

    for (i = 0; i < 6u; i++) {
        eth->dst[i] = dst_mac[i];
        eth->src[i] = g_net_mac[i];
    }
    eth->type = net_htons(ETH_TYPE_IPV4);

    ip->ver_ihl       = 0x45;
    ip->dscp_ecn       = 0;
    ip->total_len      = net_htons((uint16_t)(20 + 20 + len));
    ip->identification = net_htons(net_ip_id_next());
    ip->flags_frag     = net_htons(0x4000u);   /* DF (we never fragment)     */
    ip->ttl            = 64;
    ip->protocol       = 6;
    ip->checksum       = 0;
    ip->src_ip         = NET_IP;
    ip->dst_ip         = s_remote_ip;
    ip->checksum       = net_htons(net_checksum(ip, 20));

    th->src_port = net_htons(s_local_port);
    th->dst_port = net_htons(s_remote_port);
    th->seq      = net_htonl(s_snd_nxt);
    th->ack      = net_htonl(s_rcv_nxt);
    th->doff_rsvd = 0x50u;                     /* 5 words, no options          */
    th->flags    = flags;
    th->window   = net_htons(4096);
    th->checksum = 0;
    th->urgent   = 0;
    for (i = 0; i < len; i++)
        s_txframe[14 + 20 + 20 + i] = pl[i];
    th->checksum = net_htons(tcp_checksum(NET_IP, s_remote_ip, th,
                                          (uint16_t)(20 + len)));

    if (e1000_send_packet(s_txframe, (uint16_t)(14 + 20 + 20 + len)) != 0)
        return -1;
    s_last_tx = timer_ticks;
    return 0;
}

static int send_syn(void)
{
    /* SYN always carries the base sequence (snd_una); snd_nxt already points
     * past it, so pin it down for the transmit and restore after. */
    uint32_t keep = s_snd_nxt;
    int      rc;

    s_snd_nxt = s_snd_una;
    rc        = tcp_tx(TCP_FLAG_SYN, 0, 0);
    s_snd_nxt = keep;
    return rc;
}

int tcp_connect(uint32_t dst_ip, uint16_t dst_port)
{
    uint64_t t0;

    s_state       = TCP_CLOSED;
    s_rxlen       = 0;
    s_lastlen     = 0;
    s_remote_ip   = dst_ip;
    s_remote_port = dst_port;
    s_local_port  = s_next_port++;
    if (s_next_port < 49152u)
        s_next_port = 49152u;
    s_iss    += 0x10000u;
    s_snd_una = s_snd_nxt = s_iss;
    s_rcv_nxt = 0;

    if (!g_e1000_ready) {
        kprintf("TCP: e1000 not ready\r\n");
        return -1;
    }
    if (!arp_lookup(dst_ip) && !arp_resolve(dst_ip, 2, 1500)) {
        kprintf("TCP: no ARP reply from %s - host unreachable\r\n",
                net_ip_str(dst_ip));
        return -1;
    }
    if (send_syn() != 0) {
        kprintf("TCP: SYN transmit failed\r\n");
        return -1;
    }
    s_snd_nxt++;                              /* SYN consumes one             */
    s_state = TCP_SYN_SENT;
    s_syn_retries = 0;
    kprintf("TCP: SYN sent to %s:%u (seq=%u) - waiting for SYN-ACK\r\n",
            net_ip_str(dst_ip), (unsigned)dst_port, (unsigned)s_iss);

    t0 = timer_ticks;
    while (s_state == TCP_SYN_SENT && timer_ticks - t0 < 600u) {
        e1000_poll_rx();
        tcp_poll();
        sleep_ms(10);
    }
    if (s_state != TCP_ESTABLISHED) {
        kprintf("TCP: connect to %s:%u timed out\r\n",
                net_ip_str(dst_ip), (unsigned)dst_port);
        s_state = TCP_CLOSED;
        return -1;
    }
    return 0;
}

void tcp_poll(void)
{
    uint64_t now = timer_ticks;

    if (s_state == TCP_SYN_SENT && now - s_last_tx > 100u &&
        s_syn_retries < 4u) {
        s_syn_retries++;
        kprintf("TCP: SYN retry %u\r\n", s_syn_retries);
        send_syn();
    }
    if (s_state == TCP_ESTABLISHED && s_lastlen > 0 &&
        s_snd_una < s_snd_nxt && now - s_last_tx > 150u &&
        s_data_retries < 3u) {
        /* Resend the unacked segment verbatim (seq rewinds to snd_una). */
        uint32_t keep = s_snd_nxt;
        unsigned i;

        s_data_retries++;
        s_snd_nxt = s_snd_una;
        for (i = 0; i < s_lastlen; i++)
            s_txframe[14 + 20 + 20 + i] = s_lastseg[i];
        kprintf("TCP: data retry %u (%u bytes)\r\n",
                s_data_retries, (unsigned)s_lastlen);
        {
            ethernet_hdr_t* eth = (ethernet_hdr_t*)s_txframe;
            ipv4_hdr_t*     ip  = (ipv4_hdr_t*)(s_txframe + 14);
            tcp_hdr_t*      th  = (tcp_hdr_t*)(s_txframe + 14 + 20);
            const uint8_t*  dst_mac = arp_lookup(s_remote_ip);

            if (dst_mac) {
                for (i = 0; i < 6u; i++) {
                    eth->dst[i] = dst_mac[i];
                    eth->src[i] = g_net_mac[i];
                }
                eth->type = net_htons(ETH_TYPE_IPV4);
                ip->src_ip = NET_IP;
                ip->dst_ip = s_remote_ip;
                th->seq = net_htonl(s_snd_nxt);
                th->ack = net_htonl(s_rcv_nxt);
                th->checksum = 0;
                th->checksum = net_htons(tcp_checksum(NET_IP, s_remote_ip, th,
                                                      (uint16_t)(20 + s_lastlen)));
                e1000_send_packet(s_txframe,
                                  (uint16_t)(14 + 20 + 20 + s_lastlen));
                s_last_tx = now;
            }
        }
        s_snd_nxt = keep;
    }
}

int tcp_send(const void* data, uint16_t len)
{
    const uint8_t* pl = (const uint8_t*)data;
    unsigned       i;

    if (s_state != TCP_ESTABLISHED || !data || len == 0 || len > TCP_MAX_SEG)
        return -1;
    if (tcp_tx((uint8_t)(TCP_FLAG_PSH | TCP_FLAG_ACK), data, len) != 0)
        return -1;
    for (i = 0; i < len; i++)
        s_lastseg[i] = pl[i];
    s_lastlen      = len;
    s_data_retries = 0;
    s_snd_nxt     += len;
    return 0;
}

int tcp_close(void)
{
    if (s_state != TCP_ESTABLISHED)
        return -1;
    if (tcp_tx((uint8_t)(TCP_FLAG_FIN | TCP_FLAG_ACK), 0, 0) != 0)
        return -1;
    s_snd_nxt++;
    s_state = TCP_FIN_WAIT_1;
    kprintf("TCP: FIN sent - FIN_WAIT_1\r\n");
    return 0;
}

void tcp_abort(void)
{
    if (s_state != TCP_CLOSED) {
        tcp_tx(TCP_FLAG_RST, 0, 0);
        s_state = TCP_CLOSED;
        kprintf("TCP: aborted (RST) - CLOSED\r\n");
    }
}

tcp_state_t tcp_state(void)
{
    return s_state;
}

uint16_t tcp_rx_len(void)
{
    return s_rxlen;
}

const uint8_t* tcp_rx_data(void)
{
    return s_rxbuf;
}

void tcp_receive(const uint8_t* frame, uint16_t len)
{
    const ipv4_hdr_t* ip  = (const ipv4_hdr_t*)(frame + 14);
    unsigned          ihl = (unsigned)(ip->ver_ihl & 0x0Fu) * 4u;
    const tcp_hdr_t*  th;
    unsigned          hdrlen;
    unsigned          seglen;
    uint32_t          seq, ack;
    uint8_t           flags;
    const uint8_t*    payload;
    uint16_t          plen;

    if (len < 14u + ihl + sizeof(tcp_hdr_t))
        return;
    th     = (const tcp_hdr_t*)(frame + 14 + ihl);
    hdrlen = ((unsigned)th->doff_rsvd >> 4) * 4u;
    seglen = (unsigned)net_ntohs(ip->total_len) - ihl;
    if (hdrlen < 20u || seglen < hdrlen || len < 14u + ihl + seglen)
        return;
    if (!tcp_checksum_ok(ip->src_ip, ip->dst_ip, th, (uint16_t)seglen)) {
        kprintf("TCP: bad checksum from %s - dropped\r\n",
                net_ip_str(ip->src_ip));
        return;
    }

    seq     = net_ntohl(th->seq);
    ack     = net_ntohl(th->ack);
    flags   = th->flags;
    payload = (const uint8_t*)th + hdrlen;
    plen    = (uint16_t)(seglen - hdrlen);

    if (s_state == TCP_CLOSED)
        return;

    if (flags & TCP_FLAG_RST) {
        kprintf("TCP: RST received - CLOSED\r\n");
        s_state = TCP_CLOSED;
        return;
    }

    if (s_state == TCP_SYN_SENT) {
        if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) ==
            (TCP_FLAG_SYN | TCP_FLAG_ACK) && ack >= s_snd_nxt) {
            s_rcv_nxt = seq + 1u;
            s_snd_una = ack;
            tcp_tx(TCP_FLAG_ACK, 0, 0);
            s_state = TCP_ESTABLISHED;
            kprintf("TCP: SYN-ACK accepted - ESTABLISHED (peer seq=%u)\r\n",
                    (unsigned)seq);
        }
        return;
    }

    /* Connected states: track our ACKs first (also advances FIN states). */
    if ((flags & TCP_FLAG_ACK) && ack > s_snd_una && ack <= s_snd_nxt) {
        s_snd_una   = ack;
        s_last_tx   = timer_ticks;
        s_lastlen   = (s_snd_una == s_snd_nxt) ? 0 : s_lastlen;
        if (s_state == TCP_FIN_WAIT_1 && ack >= s_snd_nxt) {
            s_state = TCP_FIN_WAIT_2;
            kprintf("TCP: our FIN acked - FIN_WAIT_2\r\n");
        } else if (s_state == TCP_LAST_ACK && ack >= s_snd_nxt) {
            s_state = TCP_CLOSED;
            kprintf("TCP: final ACK - CLOSED\r\n");
        }
    }

    /* Payload: in-order only, everyone else gets a re-ACK. */
    if (plen > 0 && (s_state == TCP_ESTABLISHED ||
                     s_state == TCP_FIN_WAIT_1 ||
                     s_state == TCP_FIN_WAIT_2)) {
        if (seq == s_rcv_nxt) {
            unsigned take = plen;
            unsigned i;

            if (s_rxlen + take > TCP_RX_CAP) {
                kprintf("TCP: RX overflow (%u + %u) - segment dropped\r\n",
                        (unsigned)s_rxlen, (unsigned)take);
            } else {
                for (i = 0; i < take; i++)
                    s_rxbuf[s_rxlen + i] = payload[i];
                s_rxlen  += (uint16_t)take;
                s_rcv_nxt += take;
                kprintf("TCP: +%u data bytes (total %u)\r\n",
                        (unsigned)take, (unsigned)s_rxlen);
            }
            tcp_tx(TCP_FLAG_ACK, 0, 0);
        } else {
            tcp_tx(TCP_FLAG_ACK, 0, 0);       /* duplicate/out-of-order    */
        }
    }

    /* FIN consumes one sequence number after any data in the segment. */
    if ((flags & TCP_FLAG_FIN) && seq == s_rcv_nxt) {
        s_rcv_nxt++;
        if (s_state == TCP_ESTABLISHED) {
            tcp_tx(TCP_FLAG_ACK, 0, 0);
            kprintf("TCP: peer FIN (ESTABLISHED) - ACK + our FIN\r\n");
            if (tcp_tx((uint8_t)(TCP_FLAG_FIN | TCP_FLAG_ACK), 0, 0) == 0) {
                s_snd_nxt++;
                s_state = TCP_LAST_ACK;
            }
        } else if (s_state == TCP_FIN_WAIT_1) {
            tcp_tx(TCP_FLAG_ACK, 0, 0);
            s_state = TCP_FIN_WAIT_2;
            kprintf("TCP: peer FIN (FIN_WAIT_1) - FIN_WAIT_2\r\n");
        } else if (s_state == TCP_FIN_WAIT_2) {
            tcp_tx(TCP_FLAG_ACK, 0, 0);
            s_state = TCP_CLOSED;
            kprintf("TCP: peer FIN (FIN_WAIT_2) - CLOSED\r\n");
        } else if (s_state == TCP_LAST_ACK) {
            tcp_tx(TCP_FLAG_ACK, 0, 0);       /* retransmitted FIN         */
        }
    } else if ((flags & TCP_FLAG_FIN) && seq != s_rcv_nxt) {
        tcp_tx(TCP_FLAG_ACK, 0, 0);           /* early FIN - re-ACK        */
    }
}