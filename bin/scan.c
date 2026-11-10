
#include <stdio.h>
#include <string.h>
#include <syscall.h>
#include "socket.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - /bin/scan : Ring-3 TCP/UDP port scanner (Step 8.1)
 *
 *  Spawned by the shell `portscan` command THROUGH THE SOCKET SYSCALLS
 *  (20..24) - every probe below is a userspace socket call, so a PASS here
 *  proves Ring-3 networking end to end.  Arguments arrive via the fixed-VA
 *  spawn-args block (see process.h SCAN_ARG_VA - layout + VA + magic must
 *  match that side exactly); without a valid block the scanner falls back to
 *  a tiny safe default range instead of faulting.
 *
 *  Sweep: one UDP socket FIRST (socket-table slot 0 -> local port 50000, so
 *  the harness can pre-forward replies to it), one datagram per UDP port
 *  ("sent" = open|filtered, honest - without ICMP errors UDP openness is
 *  undecidable); then one TCP socket per port (OPEN on connect, CLOSED on
 *  refusal), with an HTTP marker check on the first open port; then a
 *  bounded recv window for host->guest UDP replies; summary; exit 0.
 *  No sleep syscall exists, so waits are bounded busy-poll loops.
 * ------------------------------------------------------------------------- */

#define SCAN_ARG_VA     0x00B00F00u
#define SCAN_ARG_MAGIC  0x5343414Eu

typedef struct scan_args {
    unsigned int   magic;
    unsigned int   ip;
    unsigned short start_port, end_port;
} scan_args_t;

static volatile const scan_args_t* const SCAN_ARGS =
    (const scan_args_t*)SCAN_ARG_VA;

static int contains(const char* hay, unsigned hlen, const char* needle)
{
    unsigned nlen = strlen(needle);
    unsigned i, k;

    if (nlen == 0 || hlen < nlen)
        return 0;
    for (i = 0; i + nlen <= hlen; i++) {
        for (k = 0; k < nlen; k++) {
            if (hay[i + k] != needle[k])
                break;
        }
        if (k == nlen)
            return 1;
    }
    return 0;
}

static void print_ip(unsigned int ip)
{
    printf("%u.%u.%u.%u", ip & 0xFFu, (ip >> 8) & 0xFFu,
           (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
}

/* Bounded busy-poll recv: returns bytes, 0 on EOF/orderly close, -1 on
 * timeout/empty-after-budget. */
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

int main(void)
{
    unsigned int   ip    = 0x0202000Au;   /* 10.0.2.2 default                */
    unsigned short start = 79, end = 81;
    unsigned short p;
    unsigned       tcp_open = 0, tcp_closed = 0, udp_sent = 0, udp_heard = 0;
    int            usock;
    struct sockaddr_in sa;

    if (SCAN_ARGS->magic == SCAN_ARG_MAGIC) {
        ip    = SCAN_ARGS->ip;
        start = SCAN_ARGS->start_port;
        end   = SCAN_ARGS->end_port;
    }
    if (start > end || end - start > 31u) {
        printf("scan: clamping range to 16 ports\r\n");
        end = start + 15u;
    }

    printf("scan: Ring-3 portscan of ");
    print_ip(ip);
    printf(" ports %u-%u\r\n", start, end);

    /* ---- UDP phase first (slot 0 -> local port 50000, deterministic) ---- */
    usock = socket(AF_INET, SOCK_DGRAM, 0);
    if (usock < 0) {
        printf("scan: udp socket failed\r\n");
        return 1;
    }
    for (p = start; p <= end; p++) {
        unsigned tries;
        unsigned ok = 0;

        sa.sin_family = AF_INET;
        sa.sin_port   = p;
        sa.sin_addr   = ip;
        /* SLIRP's UDP relay can drop first-contact datagrams under load, so
         * probe each port three times spaced apart (standard UDP robustness
         * practice - TFTP/DNS do the same). */
        for (tries = 0; tries < 3u; tries++) {
            volatile unsigned spin;

            if (connect(usock, (struct sockaddr*)&sa, sizeof(sa)) == 0 &&
                send(usock, "SCAN", 4, 0) == 4)
                ok++;
            for (spin = 0; spin < 0x40000u; spin++) {
            }
        }
        if (ok > 0) {
            printf("udp %u: sent x%u (open|filtered)\r\n", p, ok);
            udp_sent++;
        } else {
            printf("udp %u: send failed\r\n", p);
        }
        if (p == 0xFFFFu)
            break;
    }

    /* ---- TCP sweep: one socket per port ---- */
    for (p = start; p <= end; p++) {
        int tsock = socket(AF_INET, SOCK_STREAM, 0);

        if (tsock < 0) {
            printf("tcp %u: socket failed\r\n", p);
            continue;
        }
        sa.sin_family = AF_INET;
        sa.sin_port   = p;
        sa.sin_addr   = ip;
        if (connect(tsock, (struct sockaddr*)&sa, sizeof(sa)) == 0) {
            printf("tcp %u: OPEN\r\n", p);
            tcp_open++;
            if (tcp_open == 1) {
                /* Payload proof on the first open port: HTTP marker check.
                 * Read until the marker, orderly EOF (the server's FIN drives
                 * CLOSED once its reply is fully delivered), or a hard poll
                 * budget - whichever comes first.  Slow round-trips just take
                 * more rounds; a wedged peer cannot wedge us. */
                static const char get[] = "GET / HTTP/1.0\r\n\r\n";
                char    buf[1024];
                unsigned total = 0;
                unsigned w;
                int      eof   = 0;

                send(tsock, get, sizeof(get) - 1u, 0);
                /* Generous budget: SLIRP can take many guest-seconds to
                 * deliver the first response bytes (observed: they sometimes
                 * land only during the close exchange).  EOF (server FIN +
                 * drained) still ends the loop early on the happy path. */
                for (w = 0; w < 200u && !eof && total < sizeof(buf) &&
                     !contains(buf, total, "MOP-7.3-FETCH-OK"); w++) {
                    long n = recv_wait(tsock, buf + total,
                                       sizeof(buf) - total, 150u);
                    if (n > 0) {
                        total += (unsigned)n;
                    } else if (n == 0) {
                        eof = 1;              /* closed and drained          */
                    }
                }
                printf("tcp %u: got %u bytes%s\r\n", p, total,
                       eof ? " (eof)" : "");
                printf("tcp %u: got %u bytes%s\r\n", p, total,
                       eof ? " (eof)" : "");
                if (contains(buf, total, "MOP-7.3-FETCH-OK"))
                    printf("tcp %u: HTTP marker verified\r\n", p);
                else
                    printf("tcp %u: marker NOT found\r\n", p);
            }
        } else {
            printf("tcp %u: CLOSED\r\n", p);
            tcp_closed++;
        }
        close(tsock);
        if (p == 0xFFFFu)
            break;
    }

    /* ---- UDP listen window: host replies land on port 50000 ---- */
    printf("scan: listening for UDP replies...\r\n");
    {
        unsigned w;

        for (w = 0; w < 60u && udp_heard < 2u; w++) {
            char buf[512];
            long n = recv_wait(usock, buf, sizeof(buf) - 1u, 60u);

            if (n > 0) {
                unsigned i;

                buf[n] = '\0';
                printf("udp: reply (");
                for (i = 0; i < (unsigned)n && i < 48u; i++) {
                    char c = buf[i];
                    if (c == '\n' || c == '\r' || (c >= 0x20 && c <= 0x7E))
                        printf("%c", c);
                }
                printf(")\r\n");
                udp_heard++;
            }
        }
    }
    close(usock);

    printf("scan: done - tcp open=%u closed=%u udp_sent=%u udp_heard=%u\r\n",
           tcp_open, tcp_closed, udp_sent, udp_heard);
    /* NEVER return from a MOP main(): there is no libc _start trampoline
     * and no return address was ever pushed (the kernel iretq'd here), so a
     * bare `return` pops garbage into RIP and triple-faults the machine.
     * Exit through the syscall like every other binary.  0 = opens found. */
    syscall4(SYS_EXIT, (tcp_open > 0) ? 0 : 2, 0, 0);
    for (;;) {
    }
}