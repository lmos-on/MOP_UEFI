#ifndef EVENT_QUEUE_H
#define EVENT_QUEUE_H

#include <stdint.h>
#include <stddef.h>

/* ============================================================================
 *  Event Queue : Lock-Free Ring Buffer for GUI Input
 *
 *  Single producer (IRQ handler) / single consumer (GUI task via syscall).
 *  Head written only by producer; tail only by consumer. No spinlock needed
 *  on x86-64 due to strong memory ordering + compiler barriers.
 * ========================================================================== */

#define EV_NULL          0
#define EV_MOUSE_MOVE    1
#define EV_MOUSE_BTN     2
#define EV_KEY_PRESS     3
#define EV_KEY_RELEASE   4
#define EV_WINDOW_RESIZE 5
#define EV_QUIT          6

typedef struct event {
    uint32_t type;
    uint32_t timestamp;
    union {
        struct { int16_t dx; int16_t dy; uint8_t buttons; uint8_t pad; } mouse;
        struct { uint8_t scancode; uint8_t modifiers; uint16_t pad; } key;
        struct { uint16_t width; uint16_t height; } resize;
        struct { uint32_t code; } quit;
        uint64_t raw[3];
    } data;
} event_t;

#define EVENT_QUEUE_SIZE  256
#define EVENT_QUEUE_MASK  (EVENT_QUEUE_SIZE - 1)

typedef struct event_queue {
    event_t   buf[EVENT_QUEUE_SIZE];
    volatile uint32_t head;
    volatile uint32_t tail;
} event_queue_t;

extern event_queue_t g_mouse_queue;
extern event_queue_t g_keyboard_queue;

void event_queue_init(void);
int  event_queue_push(event_queue_t* q, const event_t* ev);
int  event_queue_pop(event_queue_t* q, event_t* ev);
int  event_queue_empty(event_queue_t* q);
uint32_t event_queue_pending(event_queue_t* q);

#endif /* EVENT_QUEUE_H */