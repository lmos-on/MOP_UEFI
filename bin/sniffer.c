
#include <stdio.h>
#include <string.h>
#include <syscall.h>
#include "socket.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - /bin/sniffer : Ring-3 packet sniffer (Step 8.2)
 *
 *  Spawned by the shell `sniffer` command THROUGH THE RAW SOCKET SYSCALLS
 *  (socket AF_PACKET/SOCK_RAW + recv) - every frame below arrives via Ring-3
 *  syscalls, so a PASS here proves raw capture end to end.  Arguments arrive
 *  via the fixed-VA spawn-args block (same VA/size as the scan ABI, see
 *  process.h SCAN_ARG_VA - the `ip` field carries the frame count); without
 *  a valid block the sniffer falls back to a small default instead of
 *  faulting.
 *
 *  For each captured Ethernet frame: MAC header, ethertype demux
 *  (ARP / IPv4, else "unknown"), IP header, L4 header (ICMP/TCP/UDP), and a
 *  hex/ASCII dump of the first 64 payload bytes.  No sleep syscall exists,
 *  so waits are bounded busy-poll loops - a quiet wire can never wedge us.
 * ------------------------------------------------------------------------- */

#define SCAN_ARG_VA     0x00B00F00u
#define SNIFF_ARG_MAGIC 0x534E4946u   /* "SNIF" */

typedef struct sniff_args {
    unsigned int   magic;
    unsigned int   count;               /* frames to capture (in `ip` slot) */
    unsigned short pad[2];
} sniff_args_t;

static volatile const sniff_args_t* const SNIFF_ARGS =
    (const sniff_args_t*)SCAN_ARG_VA;

/* File-scope: the user stack is a single 4 KiB page, so a 1600 B frame
 * buffer must not live on it next to printf's own 512 B buffer. */
static unsigned char s_frame[1600];

static const char HEXD[] = "0123456789abcdef";

static void print_hexb(unsigned char b)
{
    char s[3];

    s[0] = HEXD[(b >> 4) & 0xFu];
    s[1] = HEXD[b & 0xFu];
    s[2] = '\0';
    printf("%s", s);
}

static void print_mac(const unsigned char* m)
{
    unsigned i;

    for (i = 0; i < 6; i++) {
        print_hexb(m[i]);
        if (i < 5)
            printf(":");
    }
}

static void print_ip(unsigned int ip)
{
    printf("%u.%u.%u.%u", ip & 0xFFu, (ip >> 8) & 0xFFu,
           (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
}

static unsigned be16(const unsigned char* p)
{
    return ((unsigned)p[0] << 8) | p[1];
}

static unsigned long be32(const unsigned char* p)
{
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) |
           ((unsigned long)p[2] << 8) | p[3];
}

/* Hex/ASCII dump of up to `cap` bytes (16 per row, tcpdump-style). */
static void dump_payload(const unsigned char* b, unsigned len)
{
    unsigned off;

    for (off = 0; off < len; off += 16) {
        unsigned i;

        printf("  ");
        print_hexb((unsigned char)(off >> 8));
        print_hexb((unsigned char)(off & 0xFFu));
        printf(": ");
        for (i = 0; i < 16; i++) {
            if (off + i < len)
                print_hexb(b[off + i]);
            else
                printf("  ");
            printf((i == 7) ? "  " : " ");
        }
        printf(" |");
        for (i = 0; i < 16 && off + i < len; i++) {
            unsigned char c = b[off + i];
            printf("%c", (c >= 0x20 && c <= 0x7E) ? (char)c : '.');
        }
        printf("|\r\n");
    }
}

/* Bounded busy-poll recv: bytes on data, -1 on timeout/empty-after-budget. */
static long recv_wait(int fd, char* buf, unsigned cap, unsigned rounds)
{
    unsigned w;

    for (w = 0; w < rounds; w++) {
        volatile unsigned spin;
        long              n;

        for (spin = 0; spin < 0x3000u; spin++) {
        }
        n = recv(fd, buf, cap, 0);
        if (n != -1)
            return n;
    }
    return -1;
}

static void dissect(const unsigned char* f, unsigned len)
{
    unsigned etype;

    if (len < 14) {
        printf("  runt (%u bytes)\r\n", len);
        return;
    }
    printf("  eth dst=");
    print_mac(f);
    printf(" src=");
    print_mac(f + 6);
    etype = be16(f + 12);
    printf(" type=0x");
    print_hexb((unsigned char)(etype >> 8));
    print_hexb((unsigned char)(etype & 0xFFu));
    printf("\r\n");

    if (etype == 0x0806u) {                     /* ARP */
        unsigned op;

        if (len < 14 + 28) {
            printf("  arp: truncated\r\n");
            return;
        }
        op = be16(f + 20);
        printf("  arp %s ", op == 1 ? "request" : op == 2 ? "reply" : "op?");
        print_ip((unsigned)f[28] | ((unsigned)f[29] << 8) |
                 ((unsigned)f[30] << 16) | ((unsigned)f[31] << 24));
        printf(" -> ");
        print_ip((unsigned)f[38] | ((unsigned)f[39] << 8) |
                 ((unsigned)f[40] << 16) | ((unsigned)f[41] << 24));
        printf("\r\n");
        return;
    }
    if (etype != 0x0800u) {
        printf("  non-IP ethertype, no further decode\r\n");
        return;
    }
    if (len < 14 + 20) {
        printf("  ip: truncated\r\n");
        return;
    }
    {
        unsigned ihl   = (f[14] & 0x0Fu) * 4u;
        unsigned tot   = be16(f + 16);
        unsigned proto = f[23];
        unsigned src   = (unsigned)f[26] | ((unsigned)f[27] << 8) |
                         ((unsigned)f[28] << 16) | ((unsigned)f[29] << 24);
        unsigned dst   = (unsigned)f[30] | ((unsigned)f[31] << 8) |
                         ((unsigned)f[32] << 16) | ((unsigned)f[33] << 24);
        const unsigned char* l4;
        unsigned l4len;

        printf("  ip ");
        print_ip(src);
        printf(" -> ");
        print_ip(dst);
        printf(" proto=%u len=%u\r\n", proto, tot);
        if (ihl < 20 || 14 + ihl > len) {
            printf("  ip: bad header length\r\n");
            return;
        }
        l4    = f + 14 + ihl;
        l4len = len - (14 + ihl);
        if (proto == 1u) {                      /* ICMP */
            if (l4len < 8) {
                printf("  icmp: truncated\r\n");
                return;
            }
            printf("  icmp type=%u code=%u id=%u seq=%u\r\n",
                   (unsigned)l4[0], (unsigned)l4[1],
                   be16(l4 + 4), be16(l4 + 6));
            if (l4len > 8)
                dump_payload(l4 + 8, l4len - 8 > 64u ? 64u : l4len - 8);
        } else if (proto == 6u) {               /* TCP */
            unsigned flags;

            if (l4len < 20) {
                printf("  tcp: truncated\r\n");
                return;
            }
            flags = l4[13];
            printf("  tcp %u -> %u seq=%lu ack=%lu flags=%s%s%s%s%s%s win=%u\r\n",
                   be16(l4), be16(l4 + 2), be32(l4 + 4), be32(l4 + 8),
                   (flags & 0x02) ? "S" : "", (flags & 0x10) ? "A" : "",
                   (flags & 0x08) ? "P" : "", (flags & 0x01) ? "F" : "",
                   (flags & 0x04) ? "R" : "",
                   (flags == 0) ? "0" : "", be16(l4 + 14));
            {
                unsigned hlen = ((l4[12] >> 4) & 0xFu) * 4u;
                if (hlen < 20)
                    hlen = 20;
                if (l4len > hlen)
                    dump_payload(l4 + hlen,
                                 l4len - hlen > 64u ? 64u : l4len - hlen);
            }
        } else if (proto == 17u) {              /* UDP */
            if (l4len < 8) {
                printf("  udp: truncated\r\n");
                return;
            }
            printf("  udp %u -> %u len=%u\r\n",
                   be16(l4), be16(l4 + 2), be16(l4 + 4));
            if (l4len > 8)
                dump_payload(l4 + 8, l4len - 8 > 64u ? 64u : l4len - 8);
        } else {
            printf("  l4 proto %u: no decoder, raw:\r\n", proto);
            dump_payload(l4, l4len > 64u ? 64u : l4len);
        }
    }
}

int main(void)
{
    unsigned count = 5;
    unsigned got   = 0;
    int      fd;

    if (SNIFF_ARGS->magic == SNIFF_ARG_MAGIC && SNIFF_ARGS->count != 0) {
        count = SNIFF_ARGS->count;
        if (count > 32u) {
            printf("sniffer: clamping count to 32\r\n");
            count = 32u;
        }
    }
    printf("sniffer: Ring-3 capture of %u frame(s)\r\n", count);

    fd = socket(AF_PACKET, SOCK_RAW, 0);
    if (fd < 0) {
        printf("sniffer: raw socket failed\r\n");
        syscall4(SYS_EXIT, 1, 0, 0);
        for (;;) {
        }
    }
    for (got = 0; got < count; got++) {
        long n = recv_wait(fd, (char*)s_frame, sizeof(s_frame),
                           60u * 150u);   /* bounded, generous budget */

        if (n <= 0) {
            printf("sniffer: timeout waiting for frame %u\r\n", got + 1);
            close(fd);
            syscall4(SYS_EXIT, 1, 0, 0);
            for (;;) {
            }
        }
        printf("frame %u: %u bytes\r\n", got + 1, (unsigned)n);
        dissect(s_frame, (unsigned)n);
    }
    close(fd);
    printf("sniffer: done - captured %u frame(s)\r\n", got);
    /* NEVER return from a MOP main(): no libc _start trampoline and no
     * return address was ever pushed (the kernel iretq'd here), so a bare
     * `return` pops garbage into RIP and triple-faults the machine. */
    syscall4(SYS_EXIT, 0, 0, 0);
    for (;;) {
    }
}
