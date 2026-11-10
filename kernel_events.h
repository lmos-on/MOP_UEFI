#ifndef KERNEL_EVENTS_H
#define KERNEL_EVENTS_H

#include <stdint.h>
#include <stddef.h>
#include "event_queue.h"

extern volatile uint8_t g_gui_mode;

typedef struct {
    uintptr_t base_phys;
    uint64_t  size;
    uint32_t  width;
    uint32_t  height;
    uint32_t  pitch;
    uint8_t   bpp;
    uint8_t   bytes_per_pixel;
    uint8_t   red_pos;
    uint8_t   red_size;
    uint8_t   green_pos;
    uint8_t   green_size;
    uint8_t   blue_pos;
    uint8_t   blue_size;
    uint8_t   pad[3];
} fb_info_t;

void kernel_events_init(void);
void kernel_events_set_gui_mode(uint8_t mode);
uint8_t kernel_events_gui_mode(void);
void kernel_events_key_event(uint8_t scancode, uint8_t modifiers, int is_press);
void kernel_events_mouse_event(uint8_t type, int16_t dx, int16_t dy, uint8_t buttons);
int kernel_events_pop_event(event_t* ev);
void kernel_events_get_mouse_state(int32_t* out_x, int32_t* out_y,
                                   uint8_t* out_buttons);
uint64_t sys_map_framebuffer_impl(uintptr_t info_ptr);

#endif
