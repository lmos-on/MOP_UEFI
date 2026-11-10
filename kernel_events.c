#include "kernel_events.h"
#include "event_queue.h"
#include "kprintf.h"
#include "gop_vbe.h"

volatile uint8_t g_gui_mode = 0;

static event_queue_t g_event_queue;

/* Decoupled absolute mouse state: updated on every packet, whether or not
 * the event queue has room.  The GUI polls this instead of accumulating
 * relative deltas from the queue (which caused ghost movement). */
static int32_t g_mouse_x = 640;
static int32_t g_mouse_y = 360;
static uint8_t g_mouse_buttons = 0;

void kernel_events_init(void)
{
    g_gui_mode = 0;
    kprintf("EV: universal input queue initialized (gui_mode=0=text)\r\n");
}

void kernel_events_set_gui_mode(uint8_t mode)
{
    g_gui_mode = mode ? 1u : 0u;
    kprintf("EV: gui_mode = %u (%s)\r\n", g_gui_mode,
            g_gui_mode ? "GUI (Ring-3 event queue)" : "text (Ring-0 shell FIFO)");
}

uint8_t kernel_events_gui_mode(void)
{
    return g_gui_mode;
}

void kernel_events_key_event(uint8_t scancode, uint8_t modifiers, int is_press)
{
    event_t ev;
    ev.type = is_press ? EV_KEY_PRESS : EV_KEY_RELEASE;
    ev.timestamp = 0;
    ev.data.key.scancode = scancode;
    ev.data.key.modifiers = modifiers;
    ev.data.key.pad = 0;

    if (g_gui_mode)
        event_queue_push(&g_event_queue, &ev);
}

void kernel_events_mouse_event(uint8_t type, int16_t dx, int16_t dy,
                               uint8_t buttons)
{
    /* Always update the absolute state first (never lost to a full queue). */
    g_mouse_x += (int32_t)dx;
    g_mouse_y += (int32_t)dy;
    g_mouse_buttons = buttons;
    {
        uint32_t w = 1280, h = 720;
        gop_framebuffer_t* fb = gop_vbe_get_framebuffer();
        if (fb && fb->enabled && fb->width && fb->height) {
            w = fb->width;
            h = fb->height;
        }
        if (g_mouse_x < 0) g_mouse_x = 0;
        if (g_mouse_y < 0) g_mouse_y = 0;
        if (w && g_mouse_x >= (int32_t)w) g_mouse_x = (int32_t)w - 1;
        if (h && g_mouse_y >= (int32_t)h) g_mouse_y = (int32_t)h - 1;
    }

    /* Motion events are NOT enqueued: the GUI reads the absolute state
     * above, so stale deltas can never replay (ghost movement) and can
     * never overflow the queue ahead of keyboard events. */
    if (type == EV_MOUSE_MOVE)
        return;

    event_t ev;
    ev.type = type;
    ev.timestamp = 0;
    ev.data.mouse.dx = dx;
    ev.data.mouse.dy = dy;
    ev.data.mouse.buttons = buttons;
    ev.data.mouse.pad = 0;

    event_queue_push(&g_event_queue, &ev);
}

void kernel_events_get_mouse_state(int32_t* out_x, int32_t* out_y,
                                   uint8_t* out_buttons)
{
    if (out_x) *out_x = g_mouse_x;
    if (out_y) *out_y = g_mouse_y;
    if (out_buttons) *out_buttons = g_mouse_buttons;
}

int kernel_events_pop_event(event_t* ev)
{
    if (!ev)
        return -1;
    return event_queue_pop(&g_event_queue, ev);
}
