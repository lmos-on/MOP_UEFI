#ifndef MOP_E1000_H
#define MOP_E1000_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Intel 82540EM (e1000) Ethernet driver (Step 7.1)
 *
 *  Polling-only driver over the card's BAR0 MMIO register file: one 32-entry
 *  receive descriptor ring (2 KiB buffer per descriptor) and one 32-entry
 *  transmit ring, both in PMM-owned physical pages the device DMAs directly.
 *  No interrupts are used (IMS left masked); the boot self-test transmits a
 *  raw broadcast frame and polls the descriptor-done bit for the verdict.
 *
 *  int e1000_init(void)  - map BAR0, read MAC, reset + link, arm RX/TX rings.
 *                          Returns 0 when the card is ready, -1 otherwise.
 *  int e1000_send_packet - queue one frame (<= 1518 B) on the TX ring and
 *                          poll for descriptor-done.  0 = on the wire.
 *  void e1000_poll_rx    - log + recycle any frames the RX ring caught.
 * ------------------------------------------------------------------------- */

#define E1000_RX_COUNT   32u
#define E1000_TX_COUNT   32u
#define E1000_RX_BUF_SZ  2048u
#define E1000_TX_BUF_SZ  2048u
#define E1000_MMIO_LEN   0x20000u          /* full 128 KiB BAR0 window         */

/* Register offsets (Intel 8254x family, 82540EM). */
#define E1000_REG_CTRL   0x0000u
#define E1000_REG_STATUS 0x0008u
#define E1000_REG_EERD   0x0014u
#define E1000_REG_RCTL   0x0100u
#define E1000_REG_TCTL   0x0400u
#define E1000_REG_TIPG   0x0410u
#define E1000_REG_RDBAL  0x2800u
#define E1000_REG_RDBAH  0x2804u
#define E1000_REG_RDLEN  0x2808u
#define E1000_REG_RDH    0x2810u
#define E1000_REG_RDT    0x2818u
#define E1000_REG_TDBAL  0x3800u
#define E1000_REG_TDBAH  0x3804u
#define E1000_REG_TDLEN  0x3808u
#define E1000_REG_TDH    0x3810u
#define E1000_REG_TDT    0x3818u
#define E1000_REG_MTA    0x5200u
#define E1000_REG_RAL0   0x5400u
#define E1000_REG_RAH0   0x5404u

int      e1000_init(void);
int      e1000_send_packet(const uint8_t* data, uint16_t len);
void     e1000_poll_rx(void);
void     e1000_debug_dump(void);

/* RX dispatch: the upper layer (net.c) registers its frame handler here so
 * e1000_poll_rx() can hand live frames upward without e1000.c knowing any
 * protocol.  The handler runs synchronously before the descriptor is
 * recycled, so the frame bytes are stable for the whole call. */
typedef void (*e1000_rx_handler_t)(const uint8_t* frame, uint16_t len);
void e1000_set_rx_handler(e1000_rx_handler_t h);

extern uint8_t g_e1000_mac[6];
extern int     g_e1000_ready;

/* Step 11.2: Dynamic MAC address spoofing. Generates a random
 * locally-administered MAC, programs the NIC RAL0/RAH0 registers,
 * and updates g_e1000_mac. Returns 0 on success. */
int e1000_spoof_mac(void);

/* Step 11.2: Rotates the MAC address using a pseudo-random generator
 * seeded from the PIT counter. Returns the new MAC pointer. */
const uint8_t* e1000_rotate_mac(void);

#endif /* MOP_E1000_H */