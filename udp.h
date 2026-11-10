#ifndef MOP_UDP_H
#define MOP_UDP_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - UDP datagrams (Step 7.3)
 *
 *  udp_send() builds Ethernet + IPv4 (proto 17) + UDP with a correct
 *  pseudo-header checksum and transmits one datagram (payload capped so the
 *  frame stays <= 1518 B).  Incoming datagrams (validated length + checksum;
 *  checksum 0 = sender skipped it) dispatch by destination port to the small
 *  listener table - udp_listen() arms entries, used by the shell `udplisten`.
 * ------------------------------------------------------------------------- */

typedef struct __attribute__((packed)) udp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;                      /* header + payload, BE            */
    uint16_t checksum;                    /* pseudo-header, 0 = none         */
} udp_hdr_t;

/* Listener callback, including the local destination port so one shared
 * callback can route into many socket slots (Step 8.1 socket table). */
typedef void (*udp_listener_cb)(uint32_t src_ip, uint16_t src_port,
                                uint16_t dst_port,
                                const uint8_t* payload, uint16_t len);

int  udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
              const void* payload, uint16_t len);
void udp_receive(const uint8_t* frame, uint16_t len);
int  udp_listen(uint16_t port, udp_listener_cb cb);
void udp_unlisten(uint16_t port);

#endif /* MOP_UDP_H */