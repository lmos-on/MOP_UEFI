#ifndef MOP_ARP_H
#define MOP_ARP_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - ARP cache + request/reply engine (Step 7.2)
 *
 *  A 16-entry static table maps IPv4 addresses to Ethernet MACs.  Every valid
 *  sender we hear (request or reply) is cached; requests for our own IP get a
 *  unicast reply; arp_resolve() actively resolves an address by broadcasting
 *  requests while polling the RX ring.
 * ------------------------------------------------------------------------- */

#define ARP_TABLE_N  16u

const uint8_t* arp_lookup(uint32_t ip);
void           arp_update(uint32_t ip, const uint8_t* mac);
void           arp_receive(const uint8_t* frame, uint16_t len);
void           arp_request(uint32_t target_ip);

/* Broadcast up to `tries` requests for `ip`, polling RX `wait_ms` per try.
 * Returns 1 when the entry is cached (possibly from an earlier exchange). */
int  arp_resolve(uint32_t ip, unsigned tries, unsigned wait_ms);
void arp_print_table(void);

/* Drop every cached entry.  A MAC rotation invalidates the whole table: the
 * gateway mapping we learned under the old identity is stale afterwards. */
void arp_flush(void);

#endif /* MOP_ARP_H */