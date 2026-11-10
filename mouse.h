#ifndef MOP_MOUSE_H
#define MOP_MOUSE_H

#include <stdint.h>

/* Three-byte PS/2 mouse packet decoded from IRQ12. */
typedef struct {
    uint8_t buttons;
    int16_t dx;
    int16_t dy;
    int8_t wheel;
    uint8_t x_overflow;
    uint8_t y_overflow;
} mouse_packet_t;

void mouse_init(void);
int mouse_read(mouse_packet_t* packet);
int mouse_reset(void);

#endif /* MOP_MOUSE_H */
