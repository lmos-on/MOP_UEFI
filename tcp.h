#ifndef MOP_TCP_H
#define MOP_TCP_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - TCP state machine (Step 7.3)
 *
 *  One single active connection at a time (no socket table - this is a
 *  bring-up stack, not a server OS).  Sequence space: SYN and FIN each
 *  consume one number; snd_una/snd_nxt track the send window, rcv_nxt the
 *  receive edge.  In-order delivery only - out-of-order segments are dropped
 *  with a re-ACK.  Retransmit timers live in tcp_poll(), which every waiter
 *  loop calls alongside e1000_poll_rx().
 *
 *    CLOSED -> SYN_SENT --SYN--> (SYN|ACK, ack ours) -> ESTABLISHED
 *    ESTABLISHED --data--> PSH|ACK out / --data in--> ACK out
 *    ESTABLISHED --peer FIN--> ACK + our FIN -> LAST_ACK --ACK--> CLOSED
 *    ESTABLISHED --we close--> FIN -> FIN_WAIT_1 --ACK--> FIN_WAIT_2
 *               --peer FIN--> ACK -> CLOSED
 *    any state --RST--> CLOSED
 * ------------------------------------------------------------------------- */

typedef struct __attribute__((packed)) tcp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t  doff_rsvd;                   /* data offset, high nibble         */
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;                    /* pseudo-header                    */
    uint16_t urgent;
} tcp_hdr_t;

#define TCP_FLAG_FIN  0x01u
#define TCP_FLAG_SYN  0x02u
#define TCP_FLAG_RST  0x04u
#define TCP_FLAG_PSH  0x08u
#define TCP_FLAG_ACK  0x10u

#define TCP_RX_CAP    8192u
#define TCP_MAX_SEG   1400u

typedef enum tcp_state {
    TCP_CLOSED = 0,
    TCP_SYN_SENT,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_LAST_ACK
} tcp_state_t;

/* Resolve + SYN + wait for ESTABLISHED (SYN retries inside).  0 = connected. */
int tcp_connect(uint32_t dst_ip, uint16_t dst_port);

/* Timer pump: SYN resends, data-segment resends.  Call in every wait loop. */
void tcp_poll(void);

/* Send one segment on an ESTABLISHED connection (len <= TCP_MAX_SEG). */
int tcp_send(const void* data, uint16_t len);

/* Graceful close from our side (ESTABLISHED -> FIN_WAIT_1). */
int tcp_close(void);

/* Immediate RST + CLOSED (stuck-connection escape hatch). */
void tcp_abort(void);

/* RX entry, called from ip_receive() for protocol 6. */
void tcp_receive(const uint8_t* frame, uint16_t len);

tcp_state_t    tcp_state(void);
uint16_t       tcp_rx_len(void);
const uint8_t* tcp_rx_data(void);

#endif /* MOP_TCP_H */