#include "mouse.h"
#include "irq.h"
#include "pic.h"
#include "event_queue.h"
#include "kernel_events.h"
#include "kprintf.h"
#include "gop_vbe.h"
#include <stdint.h>

/* ============================================================================
 *  MOP OS - PS/2 Mouse Driver (IRQ12)
 *
 *  Refactored for event-driven GUI architecture.  Instead of the GUI polling
 *  mouse_read() every frame, the IRQ12 handler assembles PS/2 packets and
 *  pushes EV_MOUSE_MOVE / EV_MOUSE_BTN events into g_mouse_queue.  The GUI
 *  (Ring 3) pulls events via sys_event_wait()/sys_event_poll().
 * ========================================================================== */

#define MOUSE_DATA_PORT  0x60u
#define MOUSE_STATUS_PORT 0x64u
#define MOUSE_CMD_PORT   0x64u

#define MOUSE_DISABLE_AUX 0xA7u
#define MOUSE_ENABLE_AUX  0xA8u
#define MOUSE_WRITE_CMD   0xD4u
#define MOUSE_RESET       0xFFu
#define MOUSE_SET_DEFAULT 0xF6u
#define MOUSE_ENABLE      0xF4u
#define MOUSE_ACK         0xFAu
#define MOUSE_RESEND      0xFEu
#define MOUSE_SELF_TEST_OK 0xAAu
#define MOUSE_STATUS_OUTPUT_FULL 0x01u
#define MOUSE_STATUS_INPUT_FULL  0x02u
#define MOUSE_STATUS_AUX_DATA    0x20u
#define MOUSE_STATUS_TIMEOUT     0x40u
#define MOUSE_STATUS_PARITY      0x80u

static volatile uint8_t s_byte_buf[3];
static volatile uint8_t s_packet_state; /* 0=first byte, 1=second, 2=third */
static volatile uint8_t s_last_buttons;
static volatile uint8_t s_packet_ready;
static uint32_t s_bad_packet_count;
static uint32_t s_drop_count;

static inline void mouse_drop(void)
{
    s_drop_count++;
    if ((s_drop_count % 100u) == 0u)
        kprintf("MOUSE: dropped %u bytes\r\n", (unsigned)s_drop_count);
}
static int32_t s_mouse_x = 512;
static int32_t s_mouse_y = 384;
static uint32_t s_screen_w = 1024;
static uint32_t s_screen_h = 768;

static void mouse_refresh_bounds(void)
{
    gop_framebuffer_t* fb = gop_vbe_get_framebuffer();
    if (fb && fb->enabled && fb->width != 0 && fb->height != 0) {
        s_screen_w = fb->width;
        s_screen_h = fb->height;
    }
    if (s_mouse_x < 0)
        s_mouse_x = 0;
    if (s_mouse_y < 0)
        s_mouse_y = 0;
    if (s_screen_w > 0 && s_mouse_x >= (int32_t)s_screen_w)
        s_mouse_x = (int32_t)s_screen_w - 1;
    if (s_screen_h > 0 && s_mouse_y >= (int32_t)s_screen_h)
        s_mouse_y = (int32_t)s_screen_h - 1;
}

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" :: "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void mouse_flush_input(void)
{
    /* Drain any stale bytes (e.g. 0xFA ACKs left from init) so the first
     * live packet starts in sync at state 0. */
    while (inb(MOUSE_STATUS_PORT) & MOUSE_STATUS_OUTPUT_FULL)
        (void)inb(MOUSE_DATA_PORT);
    s_packet_state = 0u;
}

static int mouse_wait_input(void)
{
    uint32_t timeout = 100000;
    while (timeout > 0u) {
        if (inb(MOUSE_STATUS_PORT) & 0x01u)
            return 1;
        timeout--;
        __asm__ volatile ("pause");
    }
    return 0;
}

static int mouse_wait_output(void)
{
    uint32_t timeout = 100000;
    while (timeout > 0u) {
        if ((inb(MOUSE_STATUS_PORT) & MOUSE_STATUS_INPUT_FULL) == 0u)
            return 1;
        timeout--;
        __asm__ volatile ("pause");
    }
    return 0;
}

static int mouse_read_aux(uint8_t* value)
{
    uint32_t timeout = 100000;

    while (timeout-- > 0u) {
        uint8_t status = inb(MOUSE_STATUS_PORT);
        if (status & MOUSE_STATUS_OUTPUT_FULL) {
            if (!(status & MOUSE_STATUS_AUX_DATA))
                return -1;
            *value = inb(MOUSE_DATA_PORT);
            return 0;
        }
        __asm__ volatile ("pause");
    }
    return -1;
}

static int mouse_send_command(uint8_t command)
{
    unsigned attempt;

    for (attempt = 0; attempt < 3u; attempt++) {
        uint8_t response;

        if (!mouse_wait_output())
            return -1;
        outb(MOUSE_CMD_PORT, MOUSE_WRITE_CMD);
        if (!mouse_wait_output())
            return -1;
        outb(MOUSE_DATA_PORT, command);

        if (mouse_read_aux(&response) != 0)
            return -1;
        if (response == MOUSE_ACK)
            return 0;
        if (response != MOUSE_RESEND)
            return -1;
    }
    return -1;
}

/* Push a mouse event into the appropriate event queue.
 *
 * When g_gui_mode == 1, events go to the universal g_event_queue so Ring-3
 * display servers can consume them via sys_get_event().  When g_gui_mode == 0,
 * events go to g_mouse_queue for legacy polling (mouse_read() path).
 * Called from IRQ context (single producer), so no lock is needed -
 * event_queue_push is lock-free for single-producer/single-consumer.
 */
static void push_mouse_event(uint32_t type, int16_t dx, int16_t dy,
                             uint8_t buttons)
{
    event_t ev;
    ev.type = type;
    ev.timestamp = 0;   /* filled by scheduler if needed */
    ev.data.mouse.dx = dx;
    ev.data.mouse.dy = dy;
    ev.data.mouse.buttons = buttons;
    ev.data.mouse.pad = 0;

    if (g_gui_mode) {
        kernel_events_mouse_event(type, dx, dy, buttons);
    } else {
        event_queue_push(&g_mouse_queue, &ev);
    }
}

static void mouse_process_packet(void)
{
    uint8_t b0 = s_byte_buf[0];
    uint8_t b1 = s_byte_buf[1];
    uint8_t b2 = s_byte_buf[2];

    /* Straight sign extension: payload is already signed 8-bit.
     * Using bit4 here would widen a desync byte into 0..255 (the +214 jump). */
    int dx = (int)(int8_t)b1;
    int dy = -(int)(int8_t)b2; /* PS/2 Y is up-positive; screen Y is down-positive */

    if (b0 & 0x40) {
        dx = 0; /* X overflow: ignore X */
    }
    if (b0 & 0x80) {
        dy = 0; /* Y overflow: ignore Y */
    }

    /* Sensitivity edits removed: 1:1 PS/2 deltas, no dead-zone, no /2.
     * Halving + dead-zone made the pointer feel stuck in the GUI. */

    uint8_t buttons = (uint8_t)(b0 & 0x07u);
    /* Drop idle noise: no motion and no button -> nothing to report. */
    if (dx == 0 && dy == 0 && buttons == 0)
        return;
    int16_t sdx = (int16_t)dx;
    int16_t sdy = (int16_t)dy;

    s_mouse_x += (int32_t)sdx;
    s_mouse_y += (int32_t)sdy;
    if (s_mouse_x < 0)
        s_mouse_x = 0;
    if (s_mouse_y < 0)
        s_mouse_y = 0;
    if (s_screen_w > 0 && s_mouse_x >= (int32_t)s_screen_w)
        s_mouse_x = (int32_t)s_screen_w - 1;
    if (s_screen_h > 0 && s_mouse_y >= (int32_t)s_screen_h)
        s_mouse_y = (int32_t)s_screen_h - 1;

    s_packet_ready = 1u;

    {
        static uint32_t dbg_count = 0;
        /* Opt-in PS/2 packet dump (default OFF): set g_mouse_debug = 1 to
         * echo one packet in every 16 to the consoles while debugging. */
        static volatile uint8_t g_mouse_debug = 0;
        ++dbg_count;
        if (g_mouse_debug && (dbg_count & 0x0Fu) == 1u) {
            kprintf("MOUSE: FLAGS=0x%x X=%d Y=%d BTN=0x%x\r\n",
                    (unsigned)b0, (int)sdx, (int)sdy, (unsigned)buttons);
        }
    }

    if ((sdx != 0 || sdy != 0))
        push_mouse_event(EV_MOUSE_MOVE, sdx, sdy, buttons);

    if (buttons != s_last_buttons) {
        s_last_buttons = buttons;
        push_mouse_event(EV_MOUSE_BTN, sdx, sdy, buttons);
    }
}

static void mouse_irq_handler(irq_regs_t* regs)
{
    (void)regs;
    uint8_t status;

    while ((status = inb(MOUSE_STATUS_PORT)) &
               MOUSE_STATUS_OUTPUT_FULL) {
        if (!(status & MOUSE_STATUS_AUX_DATA))
            break; /* not a mouse byte; leave it for keyboard IRQ1 */

        uint8_t byte = inb(MOUSE_DATA_PORT);

        if (status & (MOUSE_STATUS_TIMEOUT | MOUSE_STATUS_PARITY)) {
            s_packet_state = 0u;
            s_bad_packet_count++;
            mouse_drop();
            continue;
        }

        if (s_packet_state == 0u) {
            if (!(byte & 0x08u)) {
                s_bad_packet_count++;
                mouse_drop();
                continue; /* desync: not a first byte */
            }
            s_byte_buf[0] = byte;
            s_packet_state = 1u;
        } else if (s_packet_state == 1u) {
            s_byte_buf[1] = byte;
            s_packet_state = 2u;
        } else {
            s_byte_buf[2] = byte;
            s_packet_state = 0u;
            mouse_process_packet();
        }
    }
}

int mouse_reset(void)
{
    uint8_t config;
    uint8_t self_test;
    uint8_t device_id;

    s_packet_state = 0u;
    s_last_buttons = 0u;
    s_packet_ready = 0u;
    s_bad_packet_count = 0u;
    s_drop_count = 0u;
    s_mouse_x = 512;
    s_mouse_y = 384;
    mouse_refresh_bounds();
    mouse_flush_input();

    if (!mouse_wait_output())
        return -1;
    outb(MOUSE_CMD_PORT, MOUSE_DISABLE_AUX);
    if (!mouse_wait_output())
        return -1;
    outb(MOUSE_CMD_PORT, MOUSE_ENABLE_AUX);
    if (!mouse_wait_output())
        return -1;

    outb(MOUSE_CMD_PORT, 0x20u);
    if (!mouse_wait_input())
        return -1;
    config = inb(MOUSE_DATA_PORT);
    config = (uint8_t)((config | 0x02u) | 0x20u);

    if (!mouse_wait_output())
        return -1;
    outb(MOUSE_CMD_PORT, 0x60u);
    if (!mouse_wait_output())
        return -1;
    outb(MOUSE_DATA_PORT, config);

    if (mouse_send_command(MOUSE_RESET) != 0 ||
        mouse_read_aux(&self_test) != 0 ||
        mouse_read_aux(&device_id) != 0 ||
        self_test != MOUSE_SELF_TEST_OK ||
        mouse_send_command(MOUSE_SET_DEFAULT) != 0 ||
        mouse_send_command(MOUSE_ENABLE) != 0) {
        kprintf("MOUSE: PS/2 initialization/ACK sequence failed\r\n");
        return -1;
    }

    kprintf("MOUSE: PS/2 streaming enabled (device id=0x%x, 3-byte packets, IRQ12)\r\n",
            (unsigned)device_id);
    return 0;
}

void mouse_init(void)
{
    s_packet_state = 0u;
    s_last_buttons = 0u;
    s_packet_ready = 0u;
    irq_register_handler(12, mouse_irq_handler);
    if (mouse_reset() != 0)
        return;

    mouse_flush_input();

    /* Unmask IRQ12 at the 8259A PIC so the CPU actually receives mouse
     * interrupts. irq_register_handler only installs the IDT callback;
     * the PIC's Interrupt Mask Register still blocks IRQ12 by default. */
    pic_unmask(12);
}

/* mouse_read is retained for backward compatibility but is no longer the
 * primary input path for the GUI.  The GUI now pulls events from the queue. */
int mouse_read(mouse_packet_t* packet)
{
    if (!packet)
        return -1;
    if (!s_packet_ready)
        return 0;

    packet->buttons = (uint8_t)(s_byte_buf[0] & 0x07u);
    packet->dx = (int16_t)(int8_t)s_byte_buf[1];
    packet->dy = (int16_t)-(int16_t)(int8_t)s_byte_buf[2];
    packet->wheel = 0;
    packet->x_overflow = (uint8_t)((s_byte_buf[0] & 0x40u) ? 1u : 0u);
    packet->y_overflow = (uint8_t)((s_byte_buf[0] & 0x80u) ? 1u : 0u);
    s_packet_ready = 0u;
    if (packet->buttons != s_last_buttons) {
        s_last_buttons = packet->buttons;
    }
    return 1;
}
