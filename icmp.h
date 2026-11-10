#ifndef MOP_ICMP_H
#define MOP_ICMP_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - IPv4 input + ICMP echo (Step 7.2)
 *
 *  ip_receive() validates version/IHL/checksum/destination and routes
 *  protocol 1 into icmp_receive(), which answers echo requests and flags
 *  matching echo replies for the shell `ping` waiter.  icmp_ping_send()
 *  transmits one echo request; the caller (shell) arms the expected id/seq
 *  first and polls icmp_ping_got() while pumping e1000_poll_rx().
 * ------------------------------------------------------------------------- */

#define ICMP_ECHO_PAYLOAD  32u

void ip_receive(const uint8_t* frame, uint16_t len);
void icmp_receive(const uint8_t* frame, uint16_t len);

int  icmp_ping_send(uint32_t dst_ip, uint16_t id, uint16_t seq);
void icmp_ping_begin(uint16_t id, uint16_t seq);
int  icmp_ping_got(void);

#endif /* MOP_ICMP_H */