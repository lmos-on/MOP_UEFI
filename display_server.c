/* ============================================================================
 *  MOP OS - Ring-3 Display Server / Window Manager (Modern Enterprise Theme)
 *
 *  Freestanding, no-libc ELF64 userspace display server / compositor.
 *  Raw `syscall` only:
 *    SYS_MAP_FRAMEBUFFER (33), SYS_SET_GUI_MODE (35), SYS_GET_EVENT (34),
 *    SYS_EXIT (4), SYS_WRITE (0).
 *
 *  Rendering is done DIRECTLY to the physical GOP framebuffer (no backbuffer).
 *  macOS-style theme: sky->purple wallpaper, 25px top menubar (MOP logo,
 *  File/Edit/View, Wi-Fi + battery + clock), auto-hiding glass Dock with
 *  magnification, code-drawn app icons, real Notes typing, Spreadsheet,
 *  App Store and Settings windows, and macOS traffic-light window chrome.
 *  All art is code-drawn (rects + circles + the 8x16 font); no images.
 *  No kernel time syscall exists, so the clock is RDTSC uptime.
 * ==========================================================================*/
#include <stdint.h>
#include <stddef.h>
#include "font8x16.h"

/* ---- Syscall numbers (match kernel syscall.h / syscall_ext.h) ---- */
#define SYS_MAP_FRAMEBUFFER  33
#define SYS_GET_EVENT        34
#define SYS_SET_GUI_MODE     35
#define SYS_EXIT              4
#define SYS_WRITE             0
#define SYS_GET_MOUSE_STATE  37

/* Frame limiter: at most 60 fps (TSC ~1GHz -> 16,666,667 ticks/frame). */
#define FRAME_TSC_MIN        16666667ULL

/* Decoupled absolute mouse state from the kernel (latest only). */
typedef struct {
    int32_t  x;
    int32_t  y;
    uint8_t  buttons;
    uint8_t  pad[3];
} mouse_state_t;

/* ---- Event types (match kernel event_queue.h) ---- */
#define EV_NULL          0
#define EV_MOUSE_MOVE    1
#define EV_MOUSE_BTN     2
#define EV_KEY_PRESS     3
#define EV_KEY_RELEASE   4
/* EV_KEY_DOWN is the same kernel event as EV_KEY_PRESS (3): key down. */
#define EV_KEY_DOWN      EV_KEY_PRESS

/* ESC scancode (PC Set 1) */
#define SCAN_ESC         0x01

/* PS/2 mouse button bits */
#define BTN_LEFT         0x01
#define BTN_RIGHT        0x02
#define BTN_MIDDLE       0x04

/* Title bar height in pixels (fits scale-2 titles: 16px font * 2) */
#define TITLE_BAR_H      36

/* macOS top menubar height; windows stay below it. */
#define MENUBAR_H        25

/* Dock geometry / animation (all integer math). */
#define DOCK_BASE        40
#define DOCK_MAX         64  /* magnification re-enabled (smart, gated) */
#define DOCK_NEAR_Y      650 /* magnification only when mouse is this close */
#define DOCK_PAD         10
#define DOCK_GAP         30  /* 70px stride per icon: tooltip text never overlaps */
#define DOCK_SLIDE       64
#define DOCK_COUNT       6

/* Notes editor capacity. */
#define NOTES_CAPACITY   512

/* ---- Functional milestones: Z-order, hover, keyboard text field ---- */
#define WIN_MAIN         0
#define WIN_CALC         1
#define WIN_TERMINAL     2
#define WIN_NOTES        3
#define WIN_SPREAD       4
#define WIN_APPSTORE     5
#define WIN_SETTINGS     6
#define WIN_COUNT        7

#define TEXTFIELD_CAPACITY 64
/* Popup window geometry (kept in one place; draw + hit-test share it).
 * The main window uses s_win_x/y/w/h (draggable / maximizable). */
#define CALC_W   260
#define CALC_H   230
#define TERM_W   320
#define TERM_H   220
#define NOTES_W  420
#define NOTES_H  300
#define SPREAD_W 520
#define SPREAD_H 340
#define STORE_W  560
#define STORE_H  360
#define SET_W    380
#define SET_H    260
#define TRAFFIC_R 6

/* Close button size */
#define CLOSE_BTN_W      16
#define CLOSE_BTN_H      16

/* Toggle button size */
#define TOGGLE_BTN_W     16
#define TOGGLE_BTN_H     16

#define CALC_EXPR_CAPACITY 64
#define SCAN_BACKSPACE   0x0E
#define SCAN_ENTER       0x1C
#define SCAN_DIGIT_1     0x02
#define SCAN_DIGIT_0     0x0B
#define SCAN_MINUS       0x0C
#define SCAN_EQUALS      0x0D
#define SCAN_MULTIPLY    0x09
#define SCAN_SLASH       0x35

/* ---- Framebuffer info (match kernel kernel_events.h) ---- */
typedef struct {
    uintptr_t base_phys;     /* physical address of framebuffer */
    uint64_t  size;          /* total bytes = pitch * height    */
    uint32_t  width;         /* pixels across                   */
    uint32_t  height;        /* pixels down                     */
    uint32_t  pitch;         /* bytes per scanline (may pad)    */
    uint8_t   bpp;           /* bits per pixel (24 or 32)       */
    uint8_t   bytes_per_pixel;
    uint8_t   red_pos;       /* bit position of red channel     */
    uint8_t   red_size;      /* number of bits for red          */
    uint8_t   green_pos;
    uint8_t   green_size;
    uint8_t   blue_pos;
    uint8_t   blue_size;
    uint8_t   pad[3];
} fb_info_t;

/* ---- Event (match kernel event_queue.h) ---- */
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

/* ---- Mouse cursor bitmap (12x16 arrow pointer) ---- */
/* Each row is a 16-bit value, bit 15 = leftmost pixel.  1 = cursor, 0 = transparent. */
static const uint16_t cursor_bitmap[16] = {
    0x8000,  /* 1000000000000000 */
    0xC000,  /* 1100000000000000 */
    0xE000,  /* 1110000000000000 */
    0xF000,  /* 1111000000000000 */
    0xF800,  /* 1111100000000000 */
    0xFC00,  /* 1111110000000000 */
    0xFE00,  /* 1111111000000000 */
    0xFF00,  /* 1111111100000000 */
    0xFF80,  /* 1111111110000000 */
    0xFFC0,  /* 1111111111000000 */
    0xFC00,  /* 1111110000000000 */
    0xD800,  /* 1101100000000000 */
    0x8C00,  /* 1000110000000000 */
    0x0600,  /* 0000011000000000 */
    0x0300,  /* 0000001100000000 */
    0x0100,  /* 0000000100000000 */
};

#define CURSOR_WIDTH   12
#define CURSOR_HEIGHT  16

/* ---- Syscall trampoline ---- */
static long serv(long num, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}

static void debug_write(const char* text)
{
    size_t length = 0;
    while (text[length])
        length++;
    serv(SYS_WRITE, 1, (long)(uintptr_t)text, (long)length);
}

/* ---- Colour palette (single place; values are packed at use sites) ----
 * Global Dark Mode: NO window uses #FFFFFF as a background.
 *   window body  #1C1C1E, title bar #2C2C2E, card #2C2C2E,
 *   border #3A3A3C, text #FFFFFF, muted text #9CA3AF. */
#define COL_BLACK      pack_color(0x00, 0x00, 0x00)
#define COL_WHITE      pack_color(0xFF, 0xFF, 0xFF)
#define COL_DARK_BG    pack_color(0x1C, 0x1C, 0x1E)  /* every window body */
#define COL_DARK_TITLE pack_color(0x2C, 0x2C, 0x2E)  /* every title bar  */
#define COL_DARK_CARD  pack_color(0x2C, 0x2C, 0x2E)  /* cards / fields   */
#define COL_DARK_DIM   pack_color(0x24, 0x24, 0x26)  /* inactive title   */
#define COL_DARK_LINE  pack_color(0x3A, 0x3A, 0x3C)  /* borders / grids  */
#define COL_TEXT       pack_color(0xFF, 0xFF, 0xFF)  /* text on dark     */
#define COL_MUTED      pack_color(0x9C, 0xA3, 0xAF)  /* secondary text   */
#define COL_RED        pack_color(0xEF, 0x44, 0x44)
#define COL_YELLOW     pack_color(0xFE, 0xBC, 0x2E)
#define COL_GREEN      pack_color(0x28, 0xC8, 0x40)
#define COL_BLUE       pack_color(0x3B, 0x82, 0xF6)
#define COL_BLUE_DARK  pack_color(0x25, 0x63, 0xEB)
#define COL_INK        pack_color(0xFF, 0xFF, 0xFF)  /* was dark-on-light */
#define COL_GRAY       pack_color(0x6B, 0x72, 0x80)
#define COL_GRAY_LIGHT pack_color(0xD1, 0xD5, 0xDB)
#define COL_PAPER      pack_color(0x1C, 0x1C, 0x1E)  /* now dark, not paper */
#define COL_GLASS      pack_color(0x1C, 0x1C, 0x1E)
#define COL_SHADOW     pack_color(0x02, 0x04, 0x0C)

/* ---- Double-buffered rendering pipeline ----
 * VRAM (front) is the mapped framebuffer; drawing never touches it.
 * s_backbuf is the static BSS back buffer (1280x720x4 max).  All scene
 * drawing targets s_canvas (== s_backbuf), then blit_dirty_region()
 * copies only the dirty rect to VRAM. */
#define BB_WIDTH   1280
#define BB_HEIGHT  720
static uint8_t              s_backbuf[BB_WIDTH * BB_HEIGHT * 4];
static uint8_t*             s_canvas;
static int                  s_canvas_w;
static int                  s_canvas_h;
static uint32_t             s_canvas_pitch;
static int                  s_dirty_enabled;  /* 0 while scene is drawn */
static int                  s_dirty_minx, s_dirty_miny;
static int                  s_dirty_maxx, s_dirty_maxy;
static int                  s_dirty_valid;
/* ---- Framebuffer state ---- */
static volatile uint8_t* s_fb;       /* VRAM base (front buffer) */
static uint32_t           s_width;
static uint32_t           s_height;
static uint32_t           s_pitch;
static uint8_t            s_bpe;     /* bytes per pixel */
static uint8_t            s_red_pos;
static uint8_t            s_red_size;
static uint8_t            s_green_pos;
static uint8_t            s_green_size;
static uint8_t            s_blue_pos;
static uint8_t            s_blue_size;
static uint8_t            s_cursor_saved[32][32 * 4]; /* 32x32 save area */
static int                 s_cursor_saved_x;
static int                 s_cursor_saved_y;
static int                 s_cursor_saved_valid;
static int                 s_calculator_open;
static char                s_calc_expression[CALC_EXPR_CAPACITY];
static char                s_calc_result[CALC_EXPR_CAPACITY];
static int                 s_calc_error;
static int                 s_terminal_open;
static int                 s_notes_open;
static int                 s_spread_open;
static int                 s_appstore_open;
static int                 s_settings_open;
static char                s_notes_text[NOTES_CAPACITY];
static int                 s_win_maximized;
static int                 s_win_saved_x, s_win_saved_y, s_win_saved_w, s_win_saved_h;
static int                 s_wallpaper_idx;    /* cycles gradient palettes         */
static int                 s_win_active;       /* 0 after traffic-light close     */
static int                 s_clock_seconds;    /* RDTSC-derived uptime seconds     */
static uint64_t            s_boot_tsc;         /* TSC at GUI start                 */
static int                 s_boot_tsc_valid;
static int                 s_last_clock_sec;   /* last rendered clock second       */
static int                 s_dock_progress;    /* 0 (hidden) .. DOCK_SLIDE (shown) */
static int                 s_dock_was_near;    /* reset-to-base exactly once       */
static uint64_t            s_last_frame_tsc;

static void render_frame(void);
static void handle_events(event_t* ev);

/* Custom memcpy (no libc is linked in this freestanding binary). */
static void mem_copy(void* dst, const void* src, size_t n)
{
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

/* Mark a rect as dirty (clipped to the screen).  No-op while the scene
 * is being drawn into the back buffer (callers set dirty regions
 * explicitly around render_frame()). */
static void dirty_rect(int x, int y, int w, int h)
{
    if (!s_dirty_enabled || w <= 0 || h <= 0)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)s_width) w = (int)s_width - x;
    if (y + h > (int)s_height) h = (int)s_height - y;
    if (w <= 0 || h <= 0)
        return;
    if (!s_dirty_valid) {
        s_dirty_minx = x; s_dirty_miny = y;
        s_dirty_maxx = x + w; s_dirty_maxy = y + h;
        s_dirty_valid = 1;
    } else {
        if (x < s_dirty_minx) s_dirty_minx = x;
        if (y < s_dirty_miny) s_dirty_miny = y;
        if (x + w > s_dirty_maxx) s_dirty_maxx = x + w;
        if (y + h > s_dirty_maxy) s_dirty_maxy = y + h;
    }
}

static void dirty_full(void)
{
    s_dirty_minx = 0; s_dirty_miny = 0;
    s_dirty_maxx = (int)s_width; s_dirty_maxy = (int)s_height;
    s_dirty_valid = 1;
}

/* Blitting: copy only the dirty rect from back buffer to VRAM. */
static void blit_dirty_region(void)
{
    if (!s_dirty_valid || !s_fb || !s_canvas)
        return;
    int x0 = s_dirty_minx, y0 = s_dirty_miny;
    int x1 = s_dirty_maxx, y1 = s_dirty_maxy;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)s_width) x1 = (int)s_width;
    if (y1 > (int)s_height) y1 = (int)s_height;
    if (x1 <= x0 || y1 <= y0) {
        s_dirty_valid = 0;
        return;
    }
    size_t bytes = (size_t)(x1 - x0) * s_bpe;
    for (int y = y0; y < y1; y++) {
        const uint8_t* src = s_backbuf + (size_t)y * s_canvas_pitch +
                             (size_t)x0 * s_bpe;
        volatile uint8_t* dst = s_fb + (size_t)y * s_pitch +
                                (size_t)x0 * s_bpe;
        if (s_bpe == 4) {
            /* u32 copy: 4x fewer stores than the byte loop. */
            const uint32_t* s32 = (const uint32_t*)src;
            volatile uint32_t* d32 = (volatile uint32_t*)dst;
            size_t words = bytes / 4;
            for (size_t i = 0; i < words; i++)
                d32[i] = s32[i];
        } else {
            mem_copy((void*)dst, src, bytes);
        }
    }
    s_dirty_valid = 0;
}

/* ---- Mouse state ---- */
static int                s_mouse_x;
static int                s_mouse_y;
static int                s_state_prev_x;   /* last absolute kernel x (for 2x) */
static int                s_state_prev_y;
static int                s_state_prev_valid;
static uint8_t            s_mouse_buttons;
static uint8_t            s_prev_buttons;

/* ---- Window state ---- */
static int                s_win_x;
static int                s_win_y;
static int                s_win_w;
static int                s_win_h;

/* ---- Z-order (Milestone 1) + active window + keyboard field (Milestone 3) ----
 * s_win_z_index[id] is the window's z_index: larger == closer to the viewer.
 * render_frame() paints in ascending z_index, so the active window
 * (highest z_index) is drawn last among windows and stays on top. */
static int                s_win_z_index[WIN_COUNT];
static int                s_win_z_index_counter;   /* next z_index to hand out */
static int                s_active_win;      /* WIN_* id of the focused window */
static char               s_textfield[TEXTFIELD_CAPACITY];
static int                s_textfield_cursor; /* == strlen(s_textfield) */
static int                s_hover_btn;       /* -1 none, 0 red, 1 yellow, 2 green */
static int                s_prev_hover_btn;

/* ---- Dragging state ---- */
static int                s_is_dragging;
static int                s_drag_offset_x;
static int                s_drag_offset_y;

/* ---- Body color toggle state ---- */
static int                s_body_color_idx;   /* 0 = gray, 1 = green, 2 = yellow */

/* ---- Pixel helpers ---- */

/* Pack an 8-8-8 RGB color into the framebuffer's native pixel format,
 * scaling channels to the framebuffer's bit depths. */
static uint32_t pack_color(uint8_t r, uint8_t g, uint8_t b)
{
    uint32_t rr = r;
    uint32_t gg = g;
    uint32_t bb = b;

    if (s_red_size < 8u)
        rr = (rr * ((1u << s_red_size) - 1u) + 127u) / 255u;
    if (s_green_size < 8u)
        gg = (gg * ((1u << s_green_size) - 1u) + 127u) / 255u;
    if (s_blue_size < 8u)
        bb = (bb * ((1u << s_blue_size) - 1u) + 127u) / 255u;

    return (rr << s_red_pos) | (gg << s_green_pos) | (bb << s_blue_pos);
}

/* ---- Modern-theme helpers ---- */

static void fill_rect(int x, int y, int w, int h, uint32_t color);
static void draw_string(int x, int y, const char* str, uint32_t fg);

static int in_rect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

/* ---- Z-order helpers (Milestone 1) ---- */
static int win_is_open(int id)
{
    switch (id) {
    case WIN_MAIN:     return s_win_active;
    case WIN_CALC:     return s_calculator_open;
    case WIN_TERMINAL: return s_terminal_open;
    case WIN_NOTES:    return s_notes_open;
    case WIN_SPREAD:   return s_spread_open;
    case WIN_APPSTORE: return s_appstore_open;
    case WIN_SETTINGS: return s_settings_open;
    default:           return 0;
    }
}

/* Single source of truth for a window's on-screen rect.  Popups are
 * centred and CLAMPED inside the screen (never past the menubar or
 * off an edge, even on a smaller framebuffer); the main window uses
 * its draggable rect (a minimized window is off-screen by design). */
static void win_rect(int id, int* x, int* y, int* w, int* h)
{
    switch (id) {
    case WIN_MAIN:
        *x = s_win_x; *y = s_win_y; *w = s_win_w; *h = s_win_h; return;
    case WIN_CALC:     *w = CALC_W;   *h = CALC_H;   break;
    case WIN_TERMINAL: *w = TERM_W;   *h = TERM_H;   break;
    case WIN_NOTES:    *w = NOTES_W;  *h = NOTES_H;  break;
    case WIN_SPREAD:   *w = SPREAD_W; *h = SPREAD_H; break;
    case WIN_APPSTORE: *w = STORE_W;  *h = STORE_H;  break;
    case WIN_SETTINGS: *w = SET_W;    *h = SET_H;    break;
    default: *x = 0; *y = 0; *w = 0; *h = 0; return;
    }
    /* Clamp size first, then centre the (possibly shrunk) window. */
    if (*w > (int)s_width - 16)  *w = (int)s_width - 16;
    if (*h > (int)s_height - MENUBAR_H - 16)
        *h = (int)s_height - MENUBAR_H - 16;
    if (*w < 120) *w = 120;
    if (*h < 100) *h = 100;
    *x = ((int)s_width - *w) / 2;
    *y = MENUBAR_H + ((int)s_height - MENUBAR_H - *h) / 2;
    if (*x < 0) *x = 0;
    if (*y < MENUBAR_H) *y = MENUBAR_H;
}

static int win_contains(int id, int mx, int my)
{
    int x, y, w, h;
    if (!win_is_open(id))
        return 0;
    win_rect(id, &x, &y, &w, &h);
    return in_rect(mx, my, x, y, w, h);
}

/* Raise a window to the front: it gets the highest z_index and becomes
 * the active window; every other window (including the previously
 * active one) now has a strictly lower z_index, i.e. it is lowered.
 * The counter only grows, so relative order is always correct; it is
 * renormalized if it ever gets large. */
static void win_raise(int id)
{
    int i, j;
    if (!win_is_open(id))
        return;
    if (s_active_win == id && s_win_z_index[id] == s_win_z_index_counter)
        return; /* already on top */
    if (s_win_z_index_counter > 1000) {
        /* Renormalize: keep relative order, assign 0..WIN_COUNT-1. */
        int order[WIN_COUNT];
        for (i = 0; i < WIN_COUNT; i++) order[i] = i;
        for (i = 0; i < WIN_COUNT; i++)
            for (j = i + 1; j < WIN_COUNT; j++)
                if (s_win_z_index[order[j]] < s_win_z_index[order[i]]) {
                    int t = order[i]; order[i] = order[j]; order[j] = t;
                }
        for (i = 0; i < WIN_COUNT; i++) s_win_z_index[order[i]] = i;
        s_win_z_index_counter = WIN_COUNT - 1;
    }
    s_win_z_index[id] = ++s_win_z_index_counter;
    s_active_win = id;
}

/* Topmost (highest z_index) open window under the point, or -1.  This
 * is what makes a click on a window *behind* others possible: hit
 * testing walks high->low z, so the visible window at that point wins,
 * and any window whose visible part is clicked can be raised. */
static int win_topmost_at(int mx, int my)
{
    int best = -1;
    for (int id = 0; id < WIN_COUNT; id++) {
        if (win_contains(id, mx, my) &&
            (best < 0 || s_win_z_index[id] > s_win_z_index[best]))
            best = id;
    }
    return best;
}

/* After a window closes, focus falls to the highest-z remaining one. */
static void win_focus_topmost(void)
{
    int best = -1;
    for (int id = 0; id < WIN_COUNT; id++) {
        if (win_is_open(id) && (best < 0 || s_win_z_index[id] > s_win_z_index[best]))
            best = id;
    }
    s_active_win = (best >= 0) ? best : WIN_MAIN;
}

/* Which traffic-light button (0=red,1=yellow,2=green) is under the
 * mouse for window `id` at title-bar origin (x,y)?  -1 if none. */
static int traffic_hover(int id, int x, int y)
{
    int cy = y + TITLE_BAR_H / 2;
    if (id != s_active_win || !win_is_open(id))
        return -1;
    for (int i = 0; i < 3; i++) {
        int cx = x + 9 + i * 20;
        if (s_mouse_x >= cx - TRAFFIC_R && s_mouse_x <= cx + TRAFFIC_R &&
            s_mouse_y >= cy - TRAFFIC_R && s_mouse_y <= cy + TRAFFIC_R)
            return i;
    }
    return -1;
}


/* Fill a circle in the back buffer (logo/glow/icons). */
static __attribute__((noinline)) void fill_circle(int cx, int cy, int radius, uint32_t color)
{
    if (!s_canvas || radius < 0)
        return;
    dirty_rect(cx - radius, cy - radius, radius * 2, radius * 2);
    for (int dy = -radius; dy <= radius; dy++) {
        for (int dx = -radius; dx <= radius; dx++) {
            if (dx * dx + dy * dy > radius * radius)
                continue;
            int px = cx + dx;
            int py = cy + dy;
            if (px < 0 || py < 0 || (uint32_t)px >= (uint32_t)s_canvas_w ||
                (uint32_t)py >= (uint32_t)s_canvas_h)
                continue;
            volatile uint8_t* p = s_canvas + (size_t)py * s_canvas_pitch +
                                  (size_t)px * s_bpe;
            for (uint8_t i = 0; i < s_bpe; i++)
                p[i] = (uint8_t)(color >> (i * 8u));
        }
    }
}

/* Drop shadow: two solid offset rects.  Cheap, and only painted as part
 * of a window's own draw (open / drag), never per mouse move. */
static void fill_shadow(int x, int y, int w, int h)
{
    fill_rect(x + 7, y + 7, w, h, pack_color(0x02, 0x04, 0x0C));
    fill_rect(x + 3, y + 3, w, h, pack_color(0x1E, 0x29, 0x3B));
}

/* Packed colour lerp (integer math only). */
static uint8_t lerp8(uint8_t a, uint8_t b, uint32_t num, uint32_t den)
{
    return (uint8_t)(((uint32_t)a * (den - num) + (uint32_t)b * num) / den);
}

/* Integer square root (for arc / circle math, no floats). */
static int isqrt_int(int n)
{
    int r = 0;
    while (r * r <= n)
        r++;
    return r - 1;
}

/* Rounded rect the cheap way: central bar + side bars, corners left empty. */
static void fill_rounded_rect(int x, int y, int w, int h, int radius,
                              uint32_t color)
{
    if (radius < 0)
        radius = 0;
    if (radius > w / 2)
        radius = w / 2;
    if (radius > h / 2)
        radius = h / 2;
    fill_rect(x + radius, y, w - radius * 2, h, color);
    fill_rect(x, y + radius, w, h - radius * 2, color);
    /* Corner caps (circles centred on the corner arc). */
    fill_circle(x + radius, y + radius, radius, color);
    fill_circle(x + w - radius - 1, y + radius, radius, color);
    fill_circle(x + radius, y + h - radius - 1, radius, color);
    fill_circle(x + w - radius - 1, y + h - radius - 1, radius, color);
}

/* macOS traffic lights at the left of a title bar.
 * Prominent procedural buttons: dark outline ring + coloured disc +
 * a light highlight dot (top-left) for a raised look, and a dark
 * glyph inside EVERY button: red -> 'X', yellow -> '-', green -> '+'.
 * Glyphs are 1px fill_rect strokes (the 8x16 font is far too big for
 * a 12px-diameter circle), always visible so the close target is
 * obvious, and the hovered button additionally gets a white ring.
 * traffic_hover() shares this exact geometry with the click handlers. */
static void draw_traffic_lights_win(int x, int y, int win_id)
{
    int cy = y + TITLE_BAR_H / 2;
    uint32_t black = pack_color(0x00, 0x00, 0x00);
    uint32_t glyph = (win_id == s_active_win) ? black
                                              : pack_color(0x3A, 0x3A, 0x3C);
    uint32_t fill[3];
    fill[0] = pack_color(0xFF, 0x5F, 0x57);
    fill[1] = pack_color(0xFE, 0xBC, 0x2E);
    fill[2] = pack_color(0x28, 0xC8, 0x40);
    int hover = traffic_hover(win_id, x, y);
    for (int i = 0; i < 3; i++) {
        int cx = x + 9 + i * 20;
        fill_circle(cx, cy, TRAFFIC_R + 1, pack_color(0x0A, 0x0A, 0x0C));
        fill_circle(cx, cy, TRAFFIC_R, fill[i]);
        /* raised highlight, top-left inside the disc */
        fill_circle(cx - 2, cy - 2, 2, pack_color(0xFF, 0xFF, 0xFF));
        if (hover == i)
            fill_circle(cx, cy, TRAFFIC_R + 3, pack_color(0xFF, 0xFF, 0xFF));
        /* re-draw disc after the hover ring so the ring is an outline */
        if (hover == i) {
            fill_circle(cx, cy, TRAFFIC_R + 1, pack_color(0x0A, 0x0A, 0x0C));
            fill_circle(cx, cy, TRAFFIC_R, fill[i]);
            fill_circle(cx - 2, cy - 2, 2, pack_color(0xFF, 0xFF, 0xFF));
        }
        if (i == 0) {
            for (int d = -3; d <= 3; d++) {
                fill_rect(cx + d, cy + d, 1, 1, glyph);
                fill_rect(cx + d, cy - d, 1, 1, glyph);
            }
        } else if (i == 1) {
            fill_rect(cx - 3, cy, 6, 2, glyph);
        } else {
            fill_rect(cx - 3, cy, 6, 2, glyph);
            fill_rect(cx, cy - 3, 2, 6, glyph);
        }
    }
}


/* Fill a rectangle in the back buffer (never touches VRAM). */
static __attribute__((noinline)) void fill_rect(int x, int y, int w, int h, uint32_t color)
{
    if (!s_canvas)
        return;
    dirty_rect(x, y, w, h);
    int x_end = x + w;
    int y_end = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x_end > s_canvas_w)  x_end = s_canvas_w;
    if (y_end > s_canvas_h) y_end = s_canvas_h;

    for (int dy = y; dy < y_end; dy++) {
        volatile uint8_t* row = s_canvas + (size_t)dy * s_canvas_pitch + (size_t)x * s_bpe;
        for (int dx = x; dx < x_end; dx++) {
            for (uint8_t i = 0; i < s_bpe; i++)
                row[(size_t)(dx - x) * s_bpe + i] =
                    (uint8_t)(color >> (i * 8u));
        }
    }
}

/* Draw a character into the back buffer. */
static __attribute__((noinline)) void draw_char(int x, int y, char ch, uint32_t fg)
{
    if (!s_canvas || x < 0 || y < 0 || (uint32_t)(x + 8) > (uint32_t)s_canvas_w ||
        (uint32_t)(y + 16) > (uint32_t)s_canvas_h)
        return;
    dirty_rect(x, y, 8, 16);

    const uint8_t* font = font8x16[(uint8_t)ch];
    for (uint32_t r = 0; r < 16u; r++) {
        uint8_t bits = font[r];  /* verbatim: the OR hack at row 9 made
                                    'm' look like 'n' ("Terninal") */
        volatile uint8_t* dst = s_canvas + (size_t)(y + r) * s_canvas_pitch + (size_t)x * s_bpe;
        for (uint32_t c = 0; c < 8u; c++) {
            if (bits & (0x80u >> c)) {
                uint32_t color = fg;
                for (uint8_t i = 0; i < s_bpe; i++)
                    dst[(size_t)c * s_bpe + i] = (uint8_t)(color >> (i * 8u));
            }
        }
    }
}

/* Draw a NUL-terminated string into the back buffer. */
static __attribute__((noinline)) void draw_string(int x, int y, const char* str, uint32_t fg)
{
    int cx = x;
    while (*str) {
        draw_char(cx, y, *str, fg);
        cx += 9;
        str++;
    }
}

/* Multi-size glyph: each source pixel is replicated scale x scale,
 * with NO pseudo-anti-aliasing fringe.  The old fringe painted a gray
 * block to the right/bottom of every set pixel, which made scaled
 * titles (scale 2) look bloated and distorted.  Sharp replication of
 * the standard VGA glyph is the correct rendering. */
static __attribute__((noinline)) void draw_char_scaled(char ch, int x, int y,
                                                       int scale, uint32_t color)
{
    if (scale < 1)
        scale = 1;
    if (!s_canvas)
        return;
    const uint8_t* font = font8x16[(uint8_t)ch];
    for (int r = 0; r < 16; r++) {
        uint8_t bits = font[r];
        for (int c = 0; c < 8; c++) {
            if (!(bits & (0x80u >> c)))
                continue;
            fill_rect(x + c * scale, y + r * scale, scale, scale, color);
        }
    }
}

static __attribute__((noinline)) void draw_string_scaled(const char* str,
                                                          int x, int y,
                                                          int scale, uint32_t color)
{
    int cx = x;
    while (*str) {
        draw_char_scaled(*str, cx, y, scale, color);
        cx += 10 * scale;  /* 8px glyph + 2px tracking per step */
        str++;
    }
}

/* strlen for centred labels (no libc linked). */
static int str_len(const char* s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

/* Dark-backed label: solid chip behind the glyphs, then bright text.
 * Used wherever dark text sits on a light surface (or vice versa) so the
 * font keeps strong contrast. */
static void draw_label(int x, int y, const char* str, uint32_t fg, uint32_t bg)
{
    int len = 0;
    while (str[len])
        len++;
    fill_rect(x - 3, y - 1, len * 9 + 6, 18, bg);
    draw_string(x, y, str, fg);
}

/* White text with a 1px dark offset shadow (desktop/taskbar labels). */
static void draw_label_shadow(int x, int y, const char* str, uint32_t fg)
{
    draw_string(x + 1, y + 1, str, pack_color(0x02, 0x04, 0x0C));
    draw_string(x, y, str, fg);
}

/* ---- Clock: no kernel time syscall exists, so use RDTSC uptime. ---- */
static uint64_t read_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Refresh s_clock_seconds from RDTSC.  Assumes a ~1 GHz virtual TSC
 * (QEMU invariant TSC); display is HH:MM:SS ticking from 12:00:00. */
static void tick_clock(void)
{
    uint64_t now = read_tsc();
    if (!s_boot_tsc_valid) {
        s_boot_tsc = now;
        s_boot_tsc_valid = 1;
    }
    s_clock_seconds = (int)((now - s_boot_tsc) / 1000000000ULL);
}

static void format_clock(char* out)
{
    int hh = (12 + s_clock_seconds / 3600) % 24;
    int mm = (s_clock_seconds / 60) % 60;
    int ss = s_clock_seconds % 60;
    out[0] = (char)('0' + hh / 10);
    out[1] = (char)('0' + hh % 10);
    out[2] = ':';
    out[3] = (char)('0' + mm / 10);
    out[4] = (char)('0' + mm % 10);
    out[5] = ':';
    out[6] = (char)('0' + ss / 10);
    out[7] = (char)('0' + ss % 10);
    out[8] = '\0';
}

static void restore_cursor(void)
{
    if (!s_canvas || !s_cursor_saved_valid)
        return;
    for (int row = 0; row < CURSOR_HEIGHT; row++) {
        uint16_t bits = cursor_bitmap[row];
        for (int col = 0; col < CURSOR_WIDTH; col++) {
            if (bits & (0x8000u >> col)) {
                int px = s_cursor_saved_x + col;
                int py = s_cursor_saved_y + row;
                if (px >= 0 && py >= 0 && (uint32_t)px < (uint32_t)s_canvas_w &&
                    (uint32_t)py < (uint32_t)s_canvas_h) {
                    volatile uint8_t* p = s_canvas + (size_t)py * s_canvas_pitch +
                                          (size_t)px * s_bpe;
                    for (uint8_t i = 0; i < s_bpe; i++)
                        p[i] = s_cursor_saved[row][col * 4 + i];
                }
            }
        }
    }
    s_cursor_saved_valid = 0;
}

/* Software cursor, top layer on the back buffer. */
static void draw_cursor(int x, int y, uint32_t color)
{
    if (!s_canvas)
        return;
    s_cursor_saved_x = x;
    s_cursor_saved_y = y;

    for (int row = 0; row < CURSOR_HEIGHT; row++) {
        uint16_t bits = cursor_bitmap[row];
        for (int col = 0; col < CURSOR_WIDTH; col++) {
            if (bits & (0x8000u >> col)) {
                int px = x + col;
                int py = y + row;
                if (px >= 0 && py >= 0 &&
                    (uint32_t)px < (uint32_t)s_canvas_w &&
                    (uint32_t)py < (uint32_t)s_canvas_h) {
                    volatile uint8_t* p =
                        s_canvas + (size_t)py * s_canvas_pitch + (size_t)px * s_bpe;
                    for (uint8_t i = 0; i < s_bpe; i++) {
                        s_cursor_saved[row][col * 4 + i] = p[i];
                        p[i] = (uint8_t)(color >> (i * 8u));
                    }
                }
            }
        }
    }
    s_cursor_saved_valid = 1;
}

/* ---- Compositor rendering ---- */

static void draw_window(void)
{
    if (!s_win_active)
        return;
    /* Global Dark Mode: body is always #1C1C1E, text white.
     * s_body_color_idx now only cycles the toggle accent colour. */
    uint32_t win_bg = COL_DARK_BG;
    uint32_t ink        = COL_TEXT;
    uint32_t title_fg   = COL_WHITE;
    uint32_t border     = COL_DARK_LINE;

    /* Drop shadow, then dark frame and body. */
    fill_shadow(s_win_x, s_win_y, s_win_w, s_win_h);
    fill_rect(s_win_x - 1, s_win_y - 1, s_win_w + 2, s_win_h + 2, border);
    fill_rect(s_win_x, s_win_y, s_win_w, s_win_h, win_bg);

    /* Title bar: #2C2C2E, white text. */
    fill_rect(s_win_x, s_win_y, s_win_w, TITLE_BAR_H, COL_DARK_TITLE);
    fill_rect(s_win_x, s_win_y + TITLE_BAR_H - 1, s_win_w, 1, COL_DARK_LINE);

    /* Inactive window: dimmer title bar (#242426). */
    if (s_active_win != WIN_MAIN)
        fill_rect(s_win_x, s_win_y, s_win_w, TITLE_BAR_H, COL_DARK_DIM);
    draw_traffic_lights_win(s_win_x, s_win_y, WIN_MAIN);
    draw_string_scaled("MOP OS", s_win_x + 62, s_win_y + 2, 2, title_fg);

    /* Theme toggle button (right side of window body). */
    int toggle_x = s_win_x + s_win_w - TOGGLE_BTN_W - 10;
    int toggle_y = s_win_y + TITLE_BAR_H + 10;
    uint32_t toggle_color;
    if (s_body_color_idx == 0)
        toggle_color = pack_color(0x3B, 0x82, 0xF6);     /* blue accent  */
    else if (s_body_color_idx == 1)
        toggle_color = pack_color(0x22, 0xC5, 0x5E);     /* green accent */
    else
        toggle_color = pack_color(0xA8, 0x55, 0xF7);     /* purple accent */
    fill_rect(toggle_x, toggle_y, TOGGLE_BTN_W, TOGGLE_BTN_H, COL_DARK_LINE);
    fill_rect(toggle_x + 1, toggle_y + 1, TOGGLE_BTN_W - 2, TOGGLE_BTN_H - 2,
              toggle_color);

    /* Calculator launch tile (hit box kept: win+12, title+12, 40x62). */
    int calc_x = s_win_x + 12;
    int calc_y = s_win_y + TITLE_BAR_H + 12;
    fill_rect(calc_x, calc_y, 40, 48, pack_color(0x1F, 0x29, 0x37));
    fill_rect(calc_x + 4, calc_y + 4, 32, 12, pack_color(0xD1, 0xFA, 0xE5));
    fill_rect(calc_x + 4, calc_y + 20, 8, 8, pack_color(0xE5, 0xE7, 0xEB));
    fill_rect(calc_x + 16, calc_y + 20, 8, 8, pack_color(0xE5, 0xE7, 0xEB));
    fill_rect(calc_x + 28, calc_y + 20, 8, 8, pack_color(0xF5, 0x9E, 0x0B));
    fill_rect(calc_x + 4, calc_y + 32, 8, 8, pack_color(0xE5, 0xE7, 0xEB));
    fill_rect(calc_x + 16, calc_y + 32, 8, 8, pack_color(0xE5, 0xE7, 0xEB));
    fill_rect(calc_x + 28, calc_y + 32, 8, 8, pack_color(0x3B, 0x82, 0xF6));
    /* Dark text on the light window body for contrast. */
    draw_label(calc_x - 4, calc_y + 51, "Calculator", ink, win_bg);

    /* Milestone 3: keyboard text field in the main (active) window.
     * White pill at the bottom of the window; the caret '|' is drawn
     * only while this window is active, so typing focus is visible.
     * Text scrolls left when it outgrows the field (cursor moves right
     * in the buffer, the visible window follows it). */
    {
        int tf_x = s_win_x + 12;
        int tf_y = s_win_y + s_win_h - 36;
        int tf_w = s_win_w - 24;
        int tf_h = 24;
        if (tf_w > 40 && tf_y > s_win_y + TITLE_BAR_H + 80) {
            fill_rect(tf_x - 1, tf_y - 1, tf_w + 2, tf_h + 2, border);
            fill_rect(tf_x, tf_y, tf_w, tf_h, COL_DARK_CARD);
            draw_string(tf_x + 6, tf_y - 14, "Keyboard test (type A-Z 0-9):", ink);
            int max_chars = (tf_w - 12) / 9;
            if (max_chars < 1) max_chars = 1;
            const char* visible = s_textfield;
            int len = s_textfield_cursor;
            if (len > max_chars)
                visible += len - max_chars;
            if (visible[0]) {
                draw_string(tf_x + 6, tf_y + 4, visible, ink);
            } else if (s_active_win == WIN_MAIN) {
                draw_string(tf_x + 6, tf_y + 4, "Type here...", COL_MUTED);
            }
            if (s_active_win == WIN_MAIN) {
                int shown = len > max_chars ? max_chars : len;
                draw_char(tf_x + 6 + shown * 9, tf_y + 4, '|', ink);
            }
        }
    }
}

static void draw_calculator(void)
{
    int x, y, w, h;
    win_rect(WIN_CALC, &x, &y, &w, &h);
    uint32_t ink    = COL_TEXT;
    uint32_t body   = COL_DARK_BG;
    uint32_t white  = COL_WHITE;

    fill_shadow(x, y, w, h);
    fill_rect(x - 1, y - 1, w + 2, h + 2, COL_DARK_LINE);
    fill_rect(x, y, w, h, body);
    fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_TITLE);
    if (s_active_win != WIN_CALC)
        fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_DIM);
    draw_traffic_lights_win(x, y, WIN_CALC);
    draw_string_scaled("Calculator", x + 64, y + 2, 2, white);

    fill_rect(x + 12, y + 32, w - 24, 34, COL_DARK_CARD);
    fill_rect(x + 12, y + 32, w - 24, 1, COL_DARK_LINE);
    if (s_calc_expression[0]) {
        const char* visible = s_calc_expression;
        size_t length = 0;
        while (visible[length])
            length++;
        if (length > 24u)
            visible += length - 24u;
        draw_string(x + 18, y + 40, visible, ink);
    } else {
        draw_string(x + 18, y + 40, "Type an expression", ink);
    }

    if (s_calc_error == 1)
        draw_string(x + 12, y + 78, "Error: divide by zero", ink);
    else if (s_calc_error)
        draw_string(x + 12, y + 78, "Error: invalid expression", ink);
    else if (s_calc_result[0]) {
        draw_string(x + 12, y + 78, "Result:", ink);
        draw_string(x + 76, y + 78, s_calc_result, ink);
    }

    draw_string(x + 12, y + 118, "Keys: 0-9  + - * /", ink);
    draw_string(x + 12, y + 140, "Enter = calculate", ink);
    draw_string(x + 12, y + 162, "Backspace = erase", ink);
    draw_string(x + 12, y + 184, "Esc = close", ink);
}

/* ---- Terminal popup (macOS chrome, traffic lights for close). ---- */
static void draw_terminal(void)
{
    int w, h, x, y;
    win_rect(WIN_TERMINAL, &x, &y, &w, &h);
    uint32_t white = pack_color(0xFF, 0xFF, 0xFF);
    uint32_t green = pack_color(0xA7, 0xF3, 0xD0);

    fill_shadow(x, y, w, h);
    fill_rounded_rect(x, y, w, h, 10, COL_DARK_BG);
    fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_TITLE);
    if (s_active_win != WIN_TERMINAL)
        fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_DIM);
    draw_traffic_lights_win(x, y, WIN_TERMINAL);
    draw_string_scaled("Terminal", x + 64, y + 2, 2, white);
    draw_string(x + 14, y + 52, "> MOP OS Terminal", green);
    draw_string(x + 14, y + 76, "> help / shell", green);
}

/* ---- macOS top menubar (25px, dark "translucent" gray) ---- */
static void draw_pixel(int x, int y, uint32_t color)
{
    if (!s_canvas || x < 0 || y < 0 ||
        (uint32_t)x >= (uint32_t)s_canvas_w ||
        (uint32_t)y >= (uint32_t)s_canvas_h)
        return;
    volatile uint8_t* p = s_canvas + (size_t)y * s_canvas_pitch + (size_t)x * s_bpe;
    for (uint8_t i = 0; i < s_bpe; i++)
        p[i] = (uint8_t)(color >> (i * 8u));
}

/* Procedural vector helpers (C loops only, no images). */

/* Integer line from (x0,y0) to (x1,y1) inclusive. */
static void draw_line(int x0, int y0, int x1, int y1, uint32_t color)
{
    int dx = x1 - x0, dy = y1 - y0;
    int steps = (dx >= 0 ? dx : -dx) > (dy >= 0 ? dy : -dy)
              ? (dx >= 0 ? dx : -dx) : (dy >= 0 ? dy : -dy);
    if (steps == 0) { draw_pixel(x0, y0, color); return; }
    for (int i = 0; i <= steps; i++)
        draw_pixel(x0 + dx * i / steps, y0 + dy * i / steps, color);
}

/* Wi-Fi: 3 thick nested arcs (upper semicircles) + dot below centre. */
static void draw_wifi(int cx, int cy, uint32_t color)
{
    static const int radii[3] = { 5, 9, 13 };
    for (int r = 0; r < 3; r++) {
        int rad = radii[r];
        for (int dx = -rad; dx <= rad; dx++) {
            int dy = isqrt_int(rad * rad - dx * dx);
            /* 2px thick arc: the pixel and the one below it */
            draw_pixel(cx + dx, cy - dy, color);
            draw_pixel(cx + dx, cy - dy + 1, color);
            if (dx) {
                draw_pixel(cx - dx, cy - dy, color);
                draw_pixel(cx - dx, cy - dy + 1, color);
            }
        }
    }
    fill_circle(cx, cy, 2, color);
}

/* Battery: bordered shell + nub, 4 green charge segments (75%). */
static void draw_battery(int x, int y)
{
    /* x,y = top-left of the shell, shell is 26x13 */
    fill_rect(x, y, 26, 13, COL_WHITE);                    /* border    */
    fill_rect(x + 26, y + 4, 3, 5, COL_WHITE);             /* nub       */
    fill_rect(x + 1, y + 1, 24, 11, COL_DARK_BG);          /* interior  */
    for (int i = 0; i < 4; i++) {
        uint32_t c = (i < 3) ? pack_color(0x34, 0xD3, 0x99)
                             : pack_color(0x3A, 0x3A, 0x3C);
        fill_rect(x + 3 + i * 6, y + 3, 4, 7, c);
    }
}

/* Analog clock: white ring, dark face, 12 ticks, hour/minute/second hands.
 * Time comes from s_clock_seconds (RDTSC uptime, HH:MM:SS from 12:00). */
static void draw_analog_clock(int cx, int cy, int r)
{
    /* sin/cos x100 for 0,30,60,... degrees; dir = (sin, -cos) */
    static const int sn[12] = {0,50,87,100,87,50,0,-50,-87,-100,-87,-50};
    static const int cs[12] = {100,87,50,0,-50,-87,-100,-87,-50,0,50,87};
    fill_circle(cx, cy, r, COL_WHITE);
    fill_circle(cx, cy, r - 1, COL_DARK_BG);
    for (int i = 0; i < 12; i++) {
        int tx = cx + sn[i] * (r - 2) / 100;
        int ty = cy - cs[i] * (r - 2) / 100;
        draw_pixel(tx, ty, COL_WHITE);
        if (i % 3 == 0) draw_pixel(cx + sn[i] * (r - 3) / 100,
                                   cy - cs[i] * (r - 3) / 100, COL_WHITE);
    }
    int hh = (12 + s_clock_seconds / 3600) % 12;
    int mm = (s_clock_seconds / 60) % 60;
    int ss = s_clock_seconds % 60;
    int hi = hh + mm / 12; if (hi > 11) hi = 11;
    /* hour hand (short, thick via 2nd offset line), minute, second */
    draw_line(cx, cy, cx + sn[hi] * (r / 2) / 100,
              cy - cs[hi] * (r / 2) / 100, COL_WHITE);
    int mi = mm / 5;
    draw_line(cx, cy, cx + sn[mi] * (r - 3) / 100,
              cy - cs[mi] * (r - 3) / 100, COL_WHITE);
    int si = ss / 5;
    draw_line(cx, cy, cx + sn[si] * (r - 2) / 100,
              cy - cs[si] * (r - 2) / 100, pack_color(0xEF, 0x44, 0x44));
    fill_circle(cx, cy, 1, COL_WHITE);
}

/* Logo: simplified apple from circles/rects (body, stem, leaf, bite),
 * then geometric "MOP" text.  The bite and dimple are cut out with
 * the menubar background colour. */
static void draw_apple_logo(int cx, int cy, uint32_t bg)
{
    uint32_t white = COL_WHITE;
    fill_circle(cx - 3, cy + 1, 6, white);
    fill_circle(cx + 3, cy + 1, 6, white);
    fill_rect(cx - 6, cy - 1, 13, 7, white);
    fill_circle(cx, cy - 4, 3, bg);                    /* apple dimple */
    fill_rect(cx, cy - 10, 2, 5, pack_color(0xA6, 0x2C, 0x24)); /* stem */
    fill_circle(cx + 4, cy - 8, 3, pack_color(0x22, 0xC5, 0x5E)); /* leaf */
    fill_circle(cx + 7, cy + 1, 3, bg);                /* bite */
}

static void draw_menubar(void)
{
    fill_rect(0, 0, (int)s_width, MENUBAR_H, COL_DARK_BG);
    fill_rect(0, MENUBAR_H - 1, (int)s_width, 1, COL_DARK_LINE);

    draw_apple_logo(14, MENUBAR_H / 2, COL_DARK_BG);
    draw_string(28, 4, "MOP", COL_WHITE);
    draw_string(70, 4, "File", COL_WHITE);
    draw_string(112, 4, "Edit", COL_WHITE);
    draw_string(152, 4, "View", COL_WHITE);

    /* Right side, right-to-left: analog clock | digital clock |
     * battery | wifi.  Digital clock is drawn at scale 1 (8x16 VGA)
     * which is the clearest size for a 25px bar. */
    int analog_cx = (int)s_width - 14;
    draw_analog_clock(analog_cx, MENUBAR_H / 2, 9);
    char clock_buf[9];
    format_clock(clock_buf);
    int clock_x = analog_cx - 18 - 72;
    draw_string(clock_x, 4, clock_buf, COL_WHITE);
    int bat_x = clock_x - 38;
    draw_battery(bat_x, 6);
    draw_wifi(bat_x - 16, 17, COL_WHITE);
}

/* ---- macOS Dock: glass, rounded, auto-hide slide, magnification ---- */
typedef struct { int x, y, size; } dock_slot_t;

static void dock_layout(dock_slot_t* slots, int* out_x, int* out_y,
                        int* out_w, int* out_h)
{
    int sizes[DOCK_COUNT];
    int total = DOCK_PAD * 2;
    /* Smart gate: magnify only when the mouse is near the bottom edge. */
    int near_dock = s_dock_progress > 8 && s_mouse_y > DOCK_NEAR_Y;
    for (int i = 0; i < DOCK_COUNT; i++)
        sizes[i] = DOCK_BASE;
    if (near_dock) {
        /* First pass with base sizes to estimate centres for distances. */
        int est_x = (int)s_width / 2 -
                    (DOCK_COUNT * DOCK_BASE + (DOCK_COUNT - 1) * DOCK_GAP) / 2;
        for (int i = 0; i < DOCK_COUNT; i++) {
            int cx = est_x + DOCK_PAD + DOCK_BASE / 2 +
                     i * (DOCK_BASE + DOCK_GAP);
            int dist = cx - s_mouse_x;
            if (dist < 0) dist = -dist;
            int scale = DOCK_MAX - dist / 5;
            if (scale < DOCK_BASE) scale = DOCK_BASE;
            if (scale > DOCK_MAX) scale = DOCK_MAX;
            sizes[i] = scale;
        }
    }
    int max_size = DOCK_BASE;
    for (int i = 0; i < DOCK_COUNT; i++) {
        total += sizes[i];
        if (i) total += DOCK_GAP;
        if (sizes[i] > max_size) max_size = sizes[i];
    }
    int dock_w = total;
    int dock_h = max_size + DOCK_PAD * 2;
    int dock_x = ((int)s_width - dock_w) / 2;
    /* progress 0 = fully below the screen edge, DOCK_SLIDE = shown. */
    int dock_y = (int)s_height - 8 - dock_h + (DOCK_SLIDE - s_dock_progress);
    int cursor = dock_x + DOCK_PAD;
    for (int i = 0; i < DOCK_COUNT; i++) {
        slots[i].x = cursor;
        slots[i].y = dock_y + (dock_h - sizes[i]) / 2;
        slots[i].size = sizes[i];
        cursor += sizes[i] + DOCK_GAP;
    }
    if (out_x) *out_x = dock_x;
    if (out_y) *out_y = dock_y;
    if (out_w) *out_w = dock_w;
    if (out_h) *out_h = dock_h;
}

static int dock_hit(int index)
{
    if (s_dock_progress < DOCK_SLIDE / 2)
        return 0;
    dock_slot_t slots[DOCK_COUNT];
    dock_layout(slots, NULL, NULL, NULL, NULL);
    return in_rect(s_mouse_x, s_mouse_y, slots[index].x, slots[index].y,
                   slots[index].size, slots[index].size);
}

static void draw_letter_a(int x, int y, int size, uint32_t color)
{
    /* Geometric capital A from stacked bars (integer math). */
    int step = size / 8;
    if (step < 1) step = 1;
    for (int row = 0; row < size; row += step) {
        int inset = (size - row) / 2;
        fill_rect(x + inset, y + row, step, step, color);
        fill_rect(x + size - inset - step, y + row, step, step, color);
    }
    int mid = y + size * 3 / 5;
    fill_rect(x + size / 4, mid, size / 2, step, color);
}

static void draw_dock_icon(int index, int x, int y, int size)
{
    uint32_t white = pack_color(0xFF, 0xFF, 0xFF);
    int in = size / 8;
    if (in < 2) in = 2;
    if (index == 0) {
        /* Notes: dark paper (#1C1C1E), yellow header, gray lines. */
        fill_rounded_rect(x, y, size, size, size / 5, COL_DARK_BG);
        fill_rect(x + in, y + in, size - in * 2, size / 4, pack_color(0xF5, 0x9E, 0x0B));
        fill_rect(x + in * 2, y + size * 2 / 5, size - in * 4, 2, pack_color(0x9C, 0xA3, 0xAF));
        fill_rect(x + in * 2, y + size * 3 / 5, size - in * 4, 2, pack_color(0x9C, 0xA3, 0xAF));
        fill_rect(x + in * 2, y + size * 4 / 5, size / 2, 2, pack_color(0x9C, 0xA3, 0xAF));
    } else if (index == 1) {
        /* Spreadsheet: green sheet, dark interior, green grid. */
        fill_rounded_rect(x, y, size, size, size / 5, pack_color(0x16, 0xA3, 0x4A));
        fill_rect(x + in, y + in, size - in * 2, size - in * 2, COL_DARK_BG);
        for (int g = 1; g < 3; g++) {
            fill_rect(x + in + (size - in * 2) * g / 3, y + in, 1, size - in * 2,
                      pack_color(0x86, 0xEF, 0xAC));
            fill_rect(x + in, y + in + (size - in * 2) * g / 3, size - in * 2, 1,
                      pack_color(0x86, 0xEF, 0xAC));
        }
    } else if (index == 2) {
        /* App Store-ish: blue squircle with geometric A. */
        fill_rounded_rect(x, y, size, size, size / 4, pack_color(0x25, 0x63, 0xEB));
        draw_letter_a(x + in * 2, y + in * 2, size - in * 4, white);
    } else if (index == 3) {
        /* Settings gear: gray disc, 8 spokes, dark hub. */
        uint32_t gear = pack_color(0x9C, 0xA3, 0xAF);
        int cx = x + size / 2, cy = y + size / 2, r = size / 2 - in;
        for (int sgi = 0; sgi < 8; sgi++) {
            int angle = sgi * 45;
            int dx = 0, dy = -r;
            if (angle == 45 || angle == 135 || angle == 225 || angle == 315) {
                dx = (angle == 45 || angle == 315) ? r * 2 / 3 : -(r * 2 / 3);
                dy = (angle == 45 || angle == 135) ? -(r * 2 / 3) : (r * 2 / 3);
            } else if (angle == 90) { dx = 0; dy = r; }
            else if (angle == 180) { dx = -r; dy = 0; }
            else if (angle == 270) { dx = r; dy = 0; }
            fill_rect(cx + dx - in / 2, cy + dy - in / 2, in + 1, in + 1, gear);
        }
        fill_circle(cx, cy, r * 2 / 3, gear);
        fill_circle(cx, cy, r / 3, pack_color(0x1F, 0x29, 0x37));
    } else if (index == 4) {
        /* Terminal: black screen, green prompt. */
        fill_rounded_rect(x, y, size, size, size / 5, pack_color(0x02, 0x06, 0x17));
        draw_string(x + in * 2, y + size / 2 - 8, ">_",
                    pack_color(0x34, 0xD3, 0x99));
    } else {
        /* Calculator: slate body, display, key grid. */
        fill_rounded_rect(x, y, size, size, size / 5, pack_color(0x1F, 0x29, 0x37));
        fill_rect(x + in * 2, y + in * 2, size - in * 4, size / 4,
                  pack_color(0xD1, 0xFA, 0xE5));
        fill_rect(x + in * 2, y + size * 3 / 5, size / 4, size / 6, pack_color(0xE5, 0xE7, 0xEB));
        fill_rect(x + size / 2, y + size * 3 / 5, size / 4, size / 6, pack_color(0xF5, 0x9E, 0x0B));
        fill_rect(x + in * 2, y + size * 4 / 5, size / 4, size / 6, pack_color(0x3B, 0x82, 0xF6));
        fill_rect(x + size / 2, y + size * 4 / 5, size / 4, size / 6, pack_color(0xE5, 0xE7, 0xEB));
    }
}

static void draw_dock(void)
{
    if (s_dock_progress <= 0)
        return;
    dock_slot_t slots[DOCK_COUNT];
    int dock_x, dock_y, dock_w, dock_h;
    dock_layout(slots, &dock_x, &dock_y, &dock_w, &dock_h);
    uint32_t glass = pack_color(0x1E, 0x29, 0x3B);
    uint32_t white = pack_color(0xFF, 0xFF, 0xFF);

    fill_rounded_rect(dock_x - 2, dock_y - 2, dock_w + 4, dock_h + 4, 14,
                      pack_color(0x0B, 0x12, 0x26));
    fill_rounded_rect(dock_x, dock_y, dock_w, dock_h, 12, glass);
    fill_rect(dock_x + 8, dock_y, dock_w - 16, 1, pack_color(0x60, 0x71, 0x85));

    const char* names[DOCK_COUNT] = { "Notes", "Spreadsheet", "App Store",
                                      "Settings", "Terminal", "Calculator" };
    for (int i = 0; i < DOCK_COUNT; i++)
        draw_dock_icon(i, slots[i].x, slots[i].y, slots[i].size);

    /* Hover tooltip above the dock, centred over the icon (8px per char,
     * so a 11-char name spans ~88px; draw_label erases its own chip first,
     * and the 70px icon stride keeps neighbours clear). */
    for (int i = 0; i < DOCK_COUNT; i++) {
        if (in_rect(s_mouse_x, s_mouse_y, slots[i].x, slots[i].y,
                    slots[i].size, slots[i].size)) {
            int text_w = str_len(names[i]) * 8;
            int tx = slots[i].x + (slots[i].size - text_w) / 2;
            draw_label(tx, dock_y - 24, names[i], white,
                       pack_color(0x11, 0x18, 0x27));
            break;
        }
    }
}

/* ---- Keyboard: PS/2 Set 1 scancode -> ASCII (verified tables) ----
 * These two tables are byte-for-byte the mapping in the kernel driver
 * (keyboard.c: s_scancode_ascii / s_scancode_shift_ascii).  A make code
 * is the key's Set 1 code with bit 7 clear; the kernel strips the
 * 0x80 break bit before it ever reaches us, so index < 128 here.
 *   0x02..0x0B = '1'..'0', 0x10..0x19 = q..p, 0x1E..0x26 = a..l,
 *   0x2C..0x32 = z..m, 0x39 = Space.
 * Shift uses the shifted table (letters uppercase, '1'->'!', ...). */
static char scancode_to_ascii(uint8_t scancode, uint8_t modifiers)
{
    static const char plain[128] = {
        /* 0x00 */ 0, 0x1B, '1','2','3','4','5','6','7','8','9','0','-','=','\b','\t',
        /* 0x10 */ 'q','w','e','r','t','y','u','i','o','p','[',']','\n',0,'a','s',
        /* 0x20 */ 'd','f','g','h','j','k','l',';','\'','`',0,'\\','z','x','c','v',
        /* 0x30 */ 'b','n','m',',','.','/',0,'*',0,' ',0,0,0,0,0,0,
        /* 0x40 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        /* 0x50 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        /* 0x60 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        /* 0x70 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
    };
    static const char shifted[128] = {
        /* 0x00 */ 0, 0x1B, '!','@','#','$','%','^','&','*','(',')','_','+','\b','\t',
        /* 0x10 */ 'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',0,'A','S',
        /* 0x20 */ 'D','F','G','H','J','K','L',':','"','~',0,'|','Z','X','C','V',
        /* 0x30 */ 'B','N','M','<','>','?',0,'*',0,' ',0,0,0,0,0,0,
        /* 0x40 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        /* 0x50 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        /* 0x60 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        /* 0x70 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
    };
    if (scancode >= 128)
        return '\0';
    return modifiers ? shifted[scancode] : plain[scancode];
}

/* Serial log for every key press, e.g.
 *   [KBD] Scancode: 0x1E -> ASCII: a
 *   [KBD] Scancode: 0x01 -> ASCII: ?
 * SYS_WRITE(1) goes to the serial console in this kernel, so the
 * line appears in the QEMU -serial stdio log.  Non-printable keys
 * are logged with '?' so the format is always parseable. */
static void kbd_log(uint8_t scancode, uint8_t modifiers)
{
    static const char hexd[] = "0123456789ABCDEF";
    char c = scancode_to_ascii(scancode, modifiers);
    char shown = (c >= 0x20 && c <= 0x7E) ? c : '?';
    char buf[40];
    int n = 0;
    const char* pre = "[KBD] Scancode: 0x";
    while (*pre) buf[n++] = *pre++;
    buf[n++] = hexd[(scancode >> 4) & 0xF];
    buf[n++] = hexd[scancode & 0xF];
    const char* mid = " -> ASCII: ";
    while (*mid) buf[n++] = *mid++;
    buf[n++] = shown;
    buf[n++] = '\n';
    buf[n] = '\0';
    debug_write(buf);
}

static char notes_character(uint8_t scancode, uint8_t modifiers)
{
    return scancode_to_ascii(scancode, modifiers);
}

static void handle_notes_key(uint8_t scancode, uint8_t modifiers)
{
    if (scancode == SCAN_ESC) {
        s_notes_open = 0;
        render_frame();
        return;
    }
    if (scancode == SCAN_BACKSPACE) {
        size_t length = 0;
        while (s_notes_text[length])
            length++;
        if (length)
            s_notes_text[length - 1] = '\0';
        render_frame();
        return;
    }
    if (scancode == SCAN_ENTER) {
        size_t length = 0;
        while (s_notes_text[length])
            length++;
        if (length + 1 < NOTES_CAPACITY) {
            s_notes_text[length] = '\n';
            s_notes_text[length + 1] = '\0';
        }
        render_frame();
        return;
    }
    char c = notes_character(scancode, modifiers);
    size_t length = 0;
    while (s_notes_text[length])
        length++;
    if (c && length + 1 < NOTES_CAPACITY) {
        s_notes_text[length] = c;
        s_notes_text[length + 1] = '\0';
        render_frame();
    }
}

static void draw_notes(void)
{
    int w, h, x, y;
    win_rect(WIN_NOTES, &x, &y, &w, &h);
    uint32_t ink = COL_TEXT;
    uint32_t white = COL_WHITE;

    fill_shadow(x, y, w, h);
    fill_rounded_rect(x, y, w, h, 10, COL_DARK_BG);
    fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_TITLE);
    if (s_active_win != WIN_NOTES)
        fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_DIM);
    draw_traffic_lights_win(x, y, WIN_NOTES);
    draw_string_scaled("Notes", x + 64, y + 2, 2, white);

    /* Wrapped text: 40 chars per line, skip beyond the window. */
    int line = 0, col = 0;
    int start = y + 48;
    for (int i = 0; s_notes_text[i] && line < 10; i++) {
        if (s_notes_text[i] == '\n') {
            line++;
            col = 0;
            continue;
        }
        if (col >= 40) {
            col = 0;
            line++;
            if (line >= 10) break;
        }
        draw_char(x + 16 + col * 9, start + line * 18, s_notes_text[i], ink);
        col++;
    }
    /* Caret at the end of the text, only while Notes is the active
     * window (Milestone 3: keyboard goes to the active window). */
    if (line < 10 && s_active_win == WIN_NOTES)
        draw_char(x + 16 + col * 9, start + line * 18, '|', ink);
}

static void draw_spreadsheet(void)
{
    int w, h, x, y;
    win_rect(WIN_SPREAD, &x, &y, &w, &h);
    uint32_t ink = COL_TEXT;
    uint32_t white = COL_WHITE;
    uint32_t grid = COL_DARK_LINE;
    uint32_t header = pack_color(0x16, 0xA3, 0x4A);
    const char* heads[6] = { "Name", "Qty", "Price", "Total", "SKU", "Note" };

    fill_shadow(x, y, w, h);
    fill_rounded_rect(x, y, w, h, 10, COL_DARK_BG);
    fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_TITLE);
    if (s_active_win != WIN_SPREAD)
        fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_DIM);
    draw_traffic_lights_win(x, y, WIN_SPREAD);
    draw_string_scaled("Spreadsheet", x + 64, y + 2, 2, white);

    int gx = x + 16, gy = y + 44, gw = w - 32, gh = h - 60;
    int cols = 6, rows = 9;
    int cw = gw / cols, rh = gh / rows;
    fill_rect(gx, gy, gw, rh, header);
    for (int c = 0; c < cols; c++)
        draw_string(gx + c * cw + 6, gy + 6, heads[c], white);
    for (int r = 1; r < rows; r++) {
        if (r % 2 == 0)
            fill_rect(gx, gy + r * rh, gw, rh, COL_DARK_CARD);
    }
    for (int c = 0; c <= cols; c++)
        fill_rect(gx + c * cw, gy, 1, gh, grid);
    for (int r = 0; r <= rows; r++)
        fill_rect(gx, gy + r * rh, gw, 1, grid);
    draw_string(gx + 6, gy + rh + 6, "Apples", ink);
    draw_string(gx + cw + 6, gy + rh + 6, "12", ink);
    draw_string(gx + 2 * cw + 6, gy + rh + 6, "2", ink);
    draw_string(gx + 3 * cw + 6, gy + rh + 6, "24", ink);
}

/* App Store tile art: code-drawn glyphs (no empty circles). */
static void draw_appstore_tile(int i, int tx, int ty, uint32_t white)
{
    int ix = tx + 14, iy = ty + 14, s = 64;
    if (i == 0) {
        /* Music: red tile with vertical "speaker" lines. */
        fill_rounded_rect(ix, iy, s, s, 14, pack_color(0xEF, 0x44, 0x44));
        for (int v = 0; v < 4; v++)
            fill_rect(ix + 16 + v * 10, iy + 18, 5, 28, white);
        fill_rect(ix + 12, iy + 48, s - 24, 4, white);
    } else if (i == 1) {
        /* Browser: blue globe with latitude/longitude lines. */
        fill_rounded_rect(ix, iy, s, s, 14, pack_color(0x3B, 0x82, 0xF6));
        fill_circle(ix + s / 2, iy + s / 2, 22, pack_color(0xBF, 0xDB, 0xFE));
        fill_rect(ix + 10, iy + s / 2 - 1, s - 20, 2, pack_color(0x3B, 0x82, 0xF6));
        fill_rect(ix + s / 2 - 1, iy + 10, 2, s - 20, pack_color(0x3B, 0x82, 0xF6));
        fill_rect(ix + 16, iy + 18, s - 32, 2, pack_color(0x3B, 0x82, 0xF6));
        fill_rect(ix + 16, iy + s - 20, s - 32, 2, pack_color(0x3B, 0x82, 0xF6));
    } else if (i == 2) {
        /* Chat: green tile with rounded speech bubble. */
        fill_rounded_rect(ix, iy, s, s, 14, pack_color(0x22, 0xC5, 0x5E));
        fill_rounded_rect(ix + 12, iy + 14, 40, 26, 8, white);
        fill_rect(ix + 16, iy + 38, 10, 8, white);
        fill_rect(ix + 18, iy + 20, 36, 3, pack_color(0x22, 0xC5, 0x5E));
        fill_rect(ix + 18, iy + 26, 24, 3, pack_color(0x22, 0xC5, 0x5E));
    } else {
        /* Photos: purple tile with lens circle + aperture triangle. */
        fill_rounded_rect(ix, iy, s, s, 14, pack_color(0xA8, 0x55, 0xF7));
        fill_circle(ix + s / 2, iy + s / 2, 18, white);
        fill_circle(ix + s / 2, iy + s / 2, 10, pack_color(0xA8, 0x55, 0xF7));
        fill_circle(ix + s / 2, iy + s / 2, 5, pack_color(0x1E, 0x1E, 0x1E));
        for (int k = 0; k < 5; k++)
            fill_rect(ix + s / 2 - 6 + k * 3, iy + s / 2 - 6, 3, 3, white);
    }
}

static void draw_appstore(void)
{
    int w, h, x, y;
    win_rect(WIN_APPSTORE, &x, &y, &w, &h);
    uint32_t white = COL_WHITE;
    uint32_t ink = COL_TEXT;
    const char* names[4] = { "Music", "Browser", "Chat", "Photos" };
    const char* subs[4] = { "Player", "Surf", "Talk", "Edit" };

    fill_shadow(x, y, w, h);
    fill_rounded_rect(x, y, w, h, 10, COL_DARK_BG);
    fill_rect(x, y, w, 44, COL_DARK_TITLE);
    if (s_active_win != WIN_APPSTORE)
        fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_DIM);
    draw_traffic_lights_win(x, y, WIN_APPSTORE);
    draw_string_scaled("App Store", x + 64, y + 2, 2, white);
    draw_string(x + 64, y + 24, "Featured", COL_MUTED);

    for (int i = 0; i < 4; i++) {
        int tx = x + 24 + (i % 2) * 260;
        int ty = y + 62 + (i / 2) * 140;
        fill_rounded_rect(tx, ty, 240, 118, 10, COL_DARK_CARD);
        draw_appstore_tile(i, tx, ty, white);
        draw_string(tx + 92, ty + 18, names[i], ink);
        draw_string(tx + 92, ty + 36, subs[i], COL_MUTED);
        /* GET: rounded blue pill (mac-style), not a flat box. */
        fill_rounded_rect(tx + 92, ty + 62, 52, 22, 11,
                          pack_color(0x0A, 0x84, 0xFF));
        draw_string(tx + 104, ty + 64, "GET", white);
    }
}

static void draw_settings(void)
{
    int w, h, x, y;
    win_rect(WIN_SETTINGS, &x, &y, &w, &h);
    uint32_t ink = COL_TEXT;
    uint32_t white = COL_WHITE;

    fill_shadow(x, y, w, h);
    fill_rounded_rect(x, y, w, h, 10, COL_DARK_BG);
    fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_TITLE);
    if (s_active_win != WIN_SETTINGS)
        fill_rect(x, y, w, TITLE_BAR_H, COL_DARK_DIM);
    draw_traffic_lights_win(x, y, WIN_SETTINGS);
    draw_string_scaled("Settings", x + 64, y + 2, 2, white);

    draw_string(x + 20, y + 52, "Accent color:", ink);
    fill_rounded_rect(x + 20, y + 76, 120, 26, 8, pack_color(0x25, 0x63, 0xEB));
    draw_string(x + 32, y + 80, "Next", white);

    draw_string(x + 20, y + 120, "Wallpaper:", ink);
    fill_rounded_rect(x + 20, y + 144, 120, 26, 8, COL_DARK_CARD);
    draw_string(x + 32, y + 148, "Next", white);

    draw_string(x + 20, y + 190, "MOP OS 1.0  -  macOS style UI", ink);
    draw_string(x + 20, y + 210, "All art drawn in C.  Integer math only.", ink);
}

static int parse_expression(const char** cursor, int64_t* value);

static int parse_factor(const char** cursor, int64_t* value)
{
    const char* p = *cursor;
    int negative = 0;
    int64_t number = 0;

    if (*p == '+' || *p == '-') {
        negative = (*p == '-');
        p++;
    }

    if (*p == '(') {
        int status;
        p++;
        status = parse_expression(&p, &number);
        if (status != 1)
            return status;
        if (*p != ')')
            return 0;
        p++;
    } else {
        if (*p < '0' || *p > '9')
            return 0;
        do {
            int64_t scaled;
            if (__builtin_mul_overflow(number, (int64_t)10, &scaled) ||
                __builtin_add_overflow(scaled, (int64_t)(*p - '0'), &number))
                return 0;
            p++;
        } while (*p >= '0' && *p <= '9');
    }

    if (negative && __builtin_sub_overflow((int64_t)0, number, value))
        return 0;
    if (!negative)
        *value = number;
    *cursor = p;
    return 1;
}

static int parse_term(const char** cursor, int64_t* value)
{
    const char* p = *cursor;
    int64_t result;

    if (!parse_factor(&p, &result))
        return 0;
    while (*p == '*' || *p == '/') {
        char op = *p++;
        int64_t rhs;
        if (!parse_factor(&p, &rhs))
            return 0;
        if (op == '*') {
            if (__builtin_mul_overflow(result, rhs, &result))
                return 0;
        } else {
            if (rhs == 0)
                return -1;
            if (result == INT64_MIN && rhs == -1)
                return 0;
            result /= rhs;
        }
    }
    *cursor = p;
    *value = result;
    return 1;
}

static int parse_expression(const char** cursor, int64_t* value)
{
    const char* p = *cursor;
    int64_t result;
    int status;

    status = parse_term(&p, &result);
    if (status != 1)
        return status;
    while (*p == '+' || *p == '-') {
        char op = *p++;
        int64_t rhs;
        int status = parse_term(&p, &rhs);
        if (status != 1)
            return status;
        if (op == '+') {
            if (__builtin_add_overflow(result, rhs, &result))
                return 0;
        } else if (__builtin_sub_overflow(result, rhs, &result)) {
            return 0;
        }
    }
    *cursor = p;
    *value = result;
    return 1;
}

static void format_int64(int64_t value, char* output)
{
    char reversed[24];
    unsigned count = 0;
    uint64_t magnitude;

    if (value < 0)
        magnitude = (uint64_t)(-(value + 1)) + 1u;
    else
        magnitude = (uint64_t)value;

    do {
        reversed[count++] = (char)('0' + magnitude % 10u);
        magnitude /= 10u;
    } while (magnitude != 0u);

    if (value < 0)
        reversed[count++] = '-';
    for (unsigned i = 0; i < count; i++)
        output[i] = reversed[count - i - 1u];
    output[count] = '\0';
}

static void calculate_expression(void)
{
    const char* cursor = s_calc_expression;
    int64_t value;
    int status;

    s_calc_result[0] = '\0';
    s_calc_error = 0;
    if (!s_calc_expression[0])
        return;
    status = parse_expression(&cursor, &value);
    if (status == 1 && *cursor != '\0')
        status = 0;
    if (status != 1) {
        s_calc_error = (status == -1) ? 1 : 2;
        debug_write(s_calc_error == 1
                    ? "GUI: calculator division by zero\n"
                    : "GUI: calculator invalid expression\n");
        return;
    }
    format_int64(value, s_calc_result);
    debug_write("GUI: calculator result: ");
    debug_write(s_calc_result);
    debug_write("\n");
}

static char calculator_character(uint8_t scancode, uint8_t modifiers)
{
    if (scancode == SCAN_MULTIPLY && modifiers)
        return '*';
    if (scancode >= SCAN_DIGIT_1 && scancode <= 0x0A)
        return (char)('1' + scancode - SCAN_DIGIT_1);
    if (scancode == SCAN_DIGIT_0)
        return '0';
    if (scancode == SCAN_MINUS)
        return '-';
    if (scancode == SCAN_EQUALS && modifiers)
        return '+';
    if (scancode == SCAN_SLASH)
        return '/';
    if (scancode == 0x1A)
        return '(';
    if (scancode == 0x1B)
        return ')';
    return '\0';
}

static void handle_calculator_key(uint8_t scancode, uint8_t modifiers)
{
    if (scancode == SCAN_ESC) {
        s_calculator_open = 0;
        render_frame();
        return;
    }
    if (scancode == SCAN_BACKSPACE) {
        size_t length = 0;
        while (s_calc_expression[length])
            length++;
        if (length)
            s_calc_expression[length - 1u] = '\0';
        s_calc_error = 0;
        s_calc_result[0] = '\0';
        render_frame();
        return;
    }
    if (scancode == SCAN_ENTER) {
        calculate_expression();
        render_frame();
        return;
    }
    {
        char ch = calculator_character(scancode, modifiers);
        size_t length = 0;
        while (s_calc_expression[length])
            length++;
        if (ch && length + 1u < CALC_EXPR_CAPACITY) {
            s_calc_expression[length] = ch;
            s_calc_expression[length + 1u] = '\0';
            s_calc_error = 0;
            s_calc_result[0] = '\0';
            render_frame();
        }
    }
}

static void draw_background(void)
{
    /* Wallpaper: dark blue at top -> black at bottom (3-stop gradient).
     * s_wallpaper_idx cycles the depth for Settings.  No radar circles. */
    static const uint8_t stops[3][3][3] = {
        { { 15, 30, 60 }, { 8, 15, 35 }, { 0, 0, 0 } },
        { { 13, 27, 57 }, { 5, 10, 25 }, { 0, 0, 0 } },
        { { 20, 20, 35 }, { 10, 10, 20 }, { 0, 0, 0 } },
    };
    const uint8_t (*pal)[3] = stops[s_wallpaper_idx % 3];
    if (!s_canvas)
        return;
    int mid = s_canvas_h * 2 / 5;
    if (s_bpe == 4) {
        for (uint32_t y = 0; y < (uint32_t)s_canvas_h; y++) {
            uint32_t c;
            if ((int)y < mid) {
                uint32_t num = y, den = (uint32_t)mid;
                c = pack_color(lerp8(pal[0][0], pal[1][0], num, den),
                               lerp8(pal[0][1], pal[1][1], num, den),
                               lerp8(pal[0][2], pal[1][2], num, den));
            } else {
                uint32_t num = y - (uint32_t)mid;
                uint32_t den = s_height - (uint32_t)mid;
                c = pack_color(lerp8(pal[1][0], pal[2][0], num, den),
                               lerp8(pal[1][1], pal[2][1], num, den),
                               lerp8(pal[1][2], pal[2][2], num, den));
            }
            volatile uint32_t* row =
                (volatile uint32_t*)(s_canvas + (size_t)y * s_canvas_pitch);
            for (uint32_t x = 0; x < (uint32_t)s_canvas_w; x++)
                row[x] = c;
        }
    } else {
        for (uint32_t i = 0; i < s_canvas_pitch * (uint32_t)s_canvas_h; i += s_bpe) {
            uint32_t c = pack_color(pal[0][0], pal[0][1], pal[0][2]);
            for (uint8_t j = 0; j < s_bpe; j++)
                s_canvas[i + j] = (uint8_t)(c >> (j * 8u));
        }
    }
    /* Radar circles removed: plain gradient only. */
}

/* Point the canvas at the back buffer (clipped to 1280x720 capacity). */
static void setup_canvas(void)
{
    s_canvas = s_backbuf;
    s_canvas_w = (int)s_width < BB_WIDTH ? (int)s_width : BB_WIDTH;
    s_canvas_h = (int)s_height < BB_HEIGHT ? (int)s_height : BB_HEIGHT;
    s_canvas_pitch = (uint32_t)s_canvas_w * s_bpe;
}

/* Scene render: everything goes to the back buffer, then only the dirty
 * rect (or the full screen when nothing was marked) is blitted to VRAM.
 * Callers that want a partial update set the dirty rect beforehand. */
static void render_frame(void)
{
    setup_canvas();

    s_dirty_enabled = 0;          /* primitives do not mark while drawing */
    restore_cursor();
    draw_background();
    /* Milestone 1: paint windows low->high z_index.  The active window
     * has the highest z_index, so it is painted last (on top) and
     * covers whatever is behind it.  Dock/menubar stay above all. */
    {
        int order[WIN_COUNT];
        for (int i = 0; i < WIN_COUNT; i++) order[i] = i;
        for (int i = 0; i < WIN_COUNT; i++)
            for (int j = i + 1; j < WIN_COUNT; j++)
                if (s_win_z_index[order[j]] < s_win_z_index[order[i]]) {
                    int t = order[i]; order[i] = order[j]; order[j] = t;
                }
        for (int k = 0; k < WIN_COUNT; k++) {
            int id = order[k];
            if (!win_is_open(id)) continue;
            switch (id) {
            case WIN_MAIN:     draw_window(); break;
            case WIN_CALC:     draw_calculator(); break;
            case WIN_TERMINAL: draw_terminal(); break;
            case WIN_NOTES:    draw_notes(); break;
            case WIN_SPREAD:   draw_spreadsheet(); break;
            case WIN_APPSTORE: draw_appstore(); break;
            case WIN_SETTINGS: draw_settings(); break;
            default: break;
            }
        }
    }
    draw_dock();
    draw_menubar();
    draw_cursor(s_mouse_x, s_mouse_y, COL_WHITE);
    s_dirty_enabled = 1;

    if (s_dirty_valid)
        blit_dirty_region();
    else
        dirty_full(), blit_dirty_region();
}

/* Milestone 3: main-window text field.
 * EV_KEY_DOWN (== EV_KEY_PRESS, via SYS_GET_EVENT in the main loop)
 * arrives here with a Set-1 scancode.  notes_character() decodes
 * A-Z / 0-9 (Shift upper-cases letters).  Printable keys are appended
 * at s_textfield_cursor, so consecutive keys sit side by side and the
 * cursor (caret) moves one cell to the right after each key.
 * Backspace deletes the previous character.  ESC is left to the
 * caller's global handling. */
static void handle_textfield_key(uint8_t scancode, uint8_t modifiers)
{
    if (scancode == SCAN_BACKSPACE) {
        if (s_textfield_cursor > 0) {
            s_textfield_cursor--;
            s_textfield[s_textfield_cursor] = '\0';
            render_frame();
        }
        return;
    }
    if (scancode == SCAN_ESC || scancode == SCAN_ENTER)
        return;
    char c = notes_character(scancode, modifiers);
    int is_alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == ' ';
    if (is_alnum && s_textfield_cursor + 1 < TEXTFIELD_CAPACITY) {
        s_textfield[s_textfield_cursor] = c;
        s_textfield_cursor++;
        s_textfield[s_textfield_cursor] = '\0';
        render_frame();
    }
}

/* Route a key to the ACTIVE window's text field (Milestone 3).
 * Notes -> notes body, Calculator -> expression, Main -> the new
 * text field at the bottom of the main window, other apps -> no
 * text field (ignored, except ESC which is handled globally). */
static void handle_active_key(uint8_t scancode, uint8_t modifiers)
{
    kbd_log(scancode, modifiers); /* "[KBD] Scancode: 0xXX -> ASCII: Y" */
    if (s_active_win == WIN_NOTES && s_notes_open) {
        handle_notes_key(scancode, modifiers);
    } else if (s_active_win == WIN_CALC && s_calculator_open) {
        handle_calculator_key(scancode, modifiers);
    } else if (s_active_win == WIN_MAIN && s_win_active) {
        if (scancode == SCAN_ESC) {
            /* Preserve old behaviour: ESC exits the GUI when no
             * popup is open; with a popup it closes popups below. */
            if (s_terminal_open || s_spread_open || s_appstore_open ||
                s_settings_open || s_calculator_open || s_notes_open) {
                s_terminal_open = 0; s_spread_open = 0;
                s_appstore_open = 0; s_settings_open = 0;
                render_frame();
            } else {
                serv(SYS_SET_GUI_MODE, 0, 0, 0);
                serv(SYS_EXIT, 0, 0, 0);
            }
            return;
        }
        handle_textfield_key(scancode, modifiers);
    } else if (scancode == SCAN_ESC) {
        if (s_terminal_open || s_spread_open || s_appstore_open ||
            s_settings_open) {
            s_terminal_open = 0; s_spread_open = 0;
            s_appstore_open = 0; s_settings_open = 0;
            render_frame();
        } else {
            serv(SYS_SET_GUI_MODE, 0, 0, 0);
            serv(SYS_EXIT, 0, 0, 0);
        }
    }
}

/* handle_events: process one queued event (key / mouse move / button). */
static void handle_events(event_t* ev)
{
    if (ev) {
            if (ev->type == EV_KEY_DOWN) {
                handle_active_key(ev->data.key.scancode,
                                  ev->data.key.modifiers);
            } else if (ev->type == EV_MOUSE_MOVE) {
                /* Decoupled: movement comes from SYS_GET_MOUSE_STATE in the
                 * main loop.  Queued deltas are dropped so stale packets
                 * can never replay (ghost movement). */
                return;
            } else if (0 && ev->type == EV_MOUSE_MOVE) {
                /* Bounds: ignore deltas that would leave the screen. */
                s_mouse_x += 0;
                s_mouse_y += 0;

                if (s_mouse_x < 0) s_mouse_x = 0;
                if (s_mouse_y < 0) s_mouse_y = 0;
                if (s_mouse_x >= (int)s_width)  s_mouse_x = (int)s_width - 1;
                if (s_mouse_y >= (int)s_height) s_mouse_y = (int)s_height - 1;

                /* Dock slide target: show when the mouse is near the bottom. */
                int target = s_mouse_y > (int)s_height - 70 ? DOCK_SLIDE : 0;
                int step = 0;
                if (s_dock_progress < target) {
                    s_dock_progress += 6;
                    if (s_dock_progress > target) s_dock_progress = target;
                    step = 1;
                } else if (s_dock_progress > target) {
                    s_dock_progress -= 6;
                    if (s_dock_progress < target) s_dock_progress = target;
                    step = 1;
                }

                /* Dragging: ONLY the title bar started this (see click
                 * handler), so the whole window follows the cursor. */
                if (s_is_dragging) {
                    int old_x = s_win_x, old_y = s_win_y;
                    if (!s_win_maximized) {
                        s_win_x = s_mouse_x - s_drag_offset_x;
                        s_win_y = s_mouse_y - s_drag_offset_y;

                        /* Clamp: keep title visible, below the menubar. */
                        if (s_win_x + s_win_w < 20) s_win_x = 20 - s_win_w;
                        if (s_win_y < MENUBAR_H) s_win_y = MENUBAR_H;
                        if (s_win_x > (int)s_width - 20) s_win_x = (int)s_width - 20;
                        if (s_win_y > (int)s_height - 20) s_win_y = (int)s_height - 20;
                    }
                    /* Dirty = old window rect + new window rect. */
                    s_dirty_enabled = 1;
                    dirty_rect(old_x - 8, old_y - 8, s_win_w + 16, s_win_h + 16);
                    dirty_rect(s_win_x - 8, s_win_y - 8, s_win_w + 16, s_win_h + 16);
                    render_frame();
                } else {
                    /* Cursor-only on the back buffer + small blit. */
                    setup_canvas();
                    int old_x = s_cursor_saved_x, old_y = s_cursor_saved_y;
                    restore_cursor();
                    draw_cursor(s_mouse_x, s_mouse_y, COL_WHITE);
                    s_dirty_enabled = 1;
                    dirty_rect(old_x - 2, old_y - 2, 32 + 4, 32 + 4);
                    dirty_rect(s_cursor_saved_x - 2, s_cursor_saved_y - 2,
                               32 + 4, 32 + 4);
                    blit_dirty_region();

                    /* Dock slide / magnification near the bottom. */
                    if (step || s_mouse_y > (int)s_height - 140)
                        render_frame();
                }
            } else if (ev->type == EV_MOUSE_BTN) {
                /* Safety: never trust an event outside the screen. */
                if (s_mouse_x < 0 || s_mouse_y < 0 ||
                    s_mouse_x >= (int)s_width || s_mouse_y >= (int)s_height) {
                    s_prev_buttons = ev->data.mouse.buttons;
                    return;
                }
                uint8_t new_buttons = ev->data.mouse.buttons;
                uint8_t old_buttons = s_prev_buttons;

                /* Detect left button transitions. */
                int left_was_down = (old_buttons & BTN_LEFT) != 0;
                int left_is_down  = (new_buttons & BTN_LEFT) != 0;
                int window_changed = 0;

                if (left_is_down && !left_was_down) {
                    int dock_idx = -1;
                    for (int i = 0; i < DOCK_COUNT; i++) {
                        if (dock_hit(i)) { dock_idx = i; break; }
                    }
                    /* Milestone 1: hit-test topmost-first and RAISE the
                     * clicked window above all others (it becomes the
                     * active window; the previously active window keeps
                     * a lower z_index and is painted underneath).
                     * The Dock sits above all windows, so a Dock click
                     * never raises a window behind it. */
                    int hit_win = (dock_idx >= 0) ? -1
                                  : win_topmost_at(s_mouse_x, s_mouse_y);
                    if (hit_win >= 0) {
                        win_raise(hit_win);
                        window_changed = 1; /* repaint in new z order */
                    }
                    /* Closed main window: click wallpaper to reopen it. */
                    if (!s_win_active && dock_idx < 0 && !s_calculator_open &&
                        !s_notes_open && !s_spread_open && !s_appstore_open &&
                        !s_terminal_open && !s_settings_open) {
                        s_win_active = 1;
                        win_raise(WIN_MAIN);
                        window_changed = 1;
                    /* Minimized main window: click the menubar to restore it. */
                    } else if (s_win_y > (int)s_height && s_mouse_y < MENUBAR_H) {
                        s_win_y = ((int)s_height - s_win_h) / 2;
                        s_win_x = ((int)s_width - s_win_w) / 2;
                        win_raise(WIN_MAIN);
                        window_changed = 1;
                    /* Dock icons: open (and raise) that app. */
                    } else if (dock_idx >= 0) {
                        int opened = WIN_MAIN;
                        if (dock_idx == 0) {
                            s_notes_open = 1; opened = WIN_NOTES;
                        } else if (dock_idx == 1) {
                            s_spread_open = 1; opened = WIN_SPREAD;
                        } else if (dock_idx == 2) {
                            s_appstore_open = 1; opened = WIN_APPSTORE;
                        } else if (dock_idx == 3) {
                            s_settings_open = 1; opened = WIN_SETTINGS;
                        } else if (dock_idx == 4) {
                            s_terminal_open = 1; opened = WIN_TERMINAL;
                        } else {
                            s_calculator_open = 1; opened = WIN_CALC;
                            s_calc_expression[0] = '\0';
                            s_calc_result[0] = '\0';
                            s_calc_error = 0;
                            debug_write("GUI: calculator opened\n");
                        }
                        win_raise(opened);
                        window_changed = 1;
                    /* A window was clicked: act on THAT window (not on a
                     * fixed priority list), so a background window's
                     * traffic lights work even while others are open. */
                    } else if (hit_win >= 0) {
                        int wx, wy, ww, wh;
                        win_rect(hit_win, &wx, &wy, &ww, &wh);
                        /* Close/min/max use the SAME geometry as the
                         * drawn circles (traffic_hover), so clicking
                         * the visible X/-/+ hits: 0=close 1=min 2=zoom. */
                        int btn = traffic_hover(hit_win, wx, wy);
                        if (hit_win == WIN_CALC) {
                            if (btn == 0) {
                                s_calculator_open = 0;
                                debug_write("GUI: calculator closed\n");
                                win_focus_topmost();
                                window_changed = 1;
                            }
                        } else if (hit_win == WIN_NOTES) {
                            if (btn == 0) {
                                s_notes_open = 0;
                                debug_write("GUI: notes closed\n");
                                win_focus_topmost();
                                window_changed = 1;
                            }
                        } else if (hit_win == WIN_SPREAD) {
                            if (btn == 0) {
                                s_spread_open = 0;
                                win_focus_topmost();
                                window_changed = 1;
                            }
                        } else if (hit_win == WIN_APPSTORE) {
                            if (btn == 0) {
                                s_appstore_open = 0;
                                win_focus_topmost();
                                window_changed = 1;
                            }
                        } else if (hit_win == WIN_TERMINAL) {
                            if (btn == 0) {
                                s_terminal_open = 0;
                                win_focus_topmost();
                                window_changed = 1;
                            }
                        } else if (hit_win == WIN_SETTINGS) {
                            if (btn == 0) {
                                s_settings_open = 0;
                                win_focus_topmost();
                                window_changed = 1;
                            } else if (in_rect(s_mouse_x, s_mouse_y, wx + 20,
                                               wy + 76, 120, 26)) {
                                s_body_color_idx = (s_body_color_idx + 1) % 3;
                                window_changed = 1;
                            } else if (in_rect(s_mouse_x, s_mouse_y, wx + 20,
                                               wy + 144, 120, 26)) {
                                s_wallpaper_idx = (s_wallpaper_idx + 1) % 3;
                                window_changed = 1;
                            }
                        } else if (hit_win == WIN_MAIN) {
                            int calc_icon_x = s_win_x + 12;
                            int calc_icon_y = s_win_y + TITLE_BAR_H + 12;
                            int on_calc_icon =
                                s_mouse_x >= calc_icon_x &&
                                s_mouse_x < calc_icon_x + 40 &&
                                s_mouse_y >= calc_icon_y &&
                                s_mouse_y < calc_icon_y + 62;
                            if (on_calc_icon) {
                                s_calculator_open = 1;
                                s_calc_expression[0] = '\0';
                                s_calc_result[0] = '\0';
                                s_calc_error = 0;
                                debug_write("GUI: calculator opened\n");
                                win_raise(WIN_CALC);
                                window_changed = 1;
                            } else {
                                int main_btn = traffic_hover(WIN_MAIN, wx, wy);
                                int in_red = (main_btn == 0);
                                int in_yellow = (main_btn == 1);
                                int in_green = (main_btn == 2);
                                if (in_red) {
                                    s_win_active = 0;
                                    s_is_dragging = 0;
                                    win_focus_topmost();
                                    window_changed = 1;
                                }
                                if (in_yellow) {
                                    s_win_maximized = 0;
                                    s_win_y = (int)s_height + 100;
                                    window_changed = 1;
                                }
                                if (in_green) {
                                    if (!s_win_maximized) {
                                        s_win_saved_x = s_win_x;
                                        s_win_saved_y = s_win_y;
                                        s_win_saved_w = s_win_w;
                                        s_win_saved_h = s_win_h;
                                        s_win_x = 10;
                                        s_win_y = MENUBAR_H + 6;
                                        s_win_w = (int)s_width - 20;
                                        s_win_h = (int)s_height - MENUBAR_H - 90;
                                        s_win_maximized = 1;
                                    } else {
                                        s_win_x = s_win_saved_x;
                                        s_win_y = s_win_saved_y;
                                        s_win_w = s_win_saved_w;
                                        s_win_h = s_win_saved_h;
                                        s_win_maximized = 0;
                                    }
                                    window_changed = 1;
                                }
                                int toggle_x = s_win_x + s_win_w - TOGGLE_BTN_W - 10;
                                int toggle_y = s_win_y + TITLE_BAR_H + 10;
                                int in_toggle_btn =
                                    s_mouse_x >= toggle_x &&
                                    s_mouse_x < toggle_x + TOGGLE_BTN_W &&
                                    s_mouse_y >= toggle_y &&
                                    s_mouse_y < toggle_y + TOGGLE_BTN_H;
                                if (in_toggle_btn) {
                                    s_body_color_idx = (s_body_color_idx + 1) % 3;
                                    window_changed = 1;
                                }
                                /* Clicking the new text field keeps
                                 * focus on the main window. */
                                int in_textfield =
                                    in_rect(s_mouse_x, s_mouse_y,
                                            s_win_x + 12, s_win_y + s_win_h - 36,
                                            s_win_w - 24, 24);
                                int in_title_bar =
                                    s_mouse_x >= s_win_x &&
                                    s_mouse_x < s_win_x + s_win_w &&
                                    s_mouse_y >= s_win_y &&
                                    s_mouse_y < s_win_y + TITLE_BAR_H;
                                if (in_title_bar && !in_red && !in_yellow &&
                                    !in_green && !in_toggle_btn && !in_textfield &&
                                    !s_win_maximized) {
                                    s_is_dragging = 1;
                                    s_drag_offset_x = s_mouse_x - s_win_x;
                                    s_drag_offset_y = s_mouse_y - s_win_y;
                                }
                            }
                        }
                    }
                } else if (!left_is_down && left_was_down) {
                    /* Left button released - stop dragging. */
                    s_is_dragging = 0;
                }

                s_prev_buttons = new_buttons;
                s_mouse_buttons = new_buttons;

                if (window_changed)
                    render_frame();
            }
    }
}

/* ---- main ---- */
void main(void)
{
    fb_info_t info;
    event_t   ev;

    /* 1) Map the GOP framebuffer into our address space.
     *    Returns the user VA where it is mapped, or -1 on error. */
    long fb_va = serv(SYS_MAP_FRAMEBUFFER, (long)(uintptr_t)&info, 0, 0);
    if (fb_va <= 0) {
        serv(SYS_WRITE, 1,
             (long)(uintptr_t)"GUI: Framebuffer mapping failed; exiting.\n", 41);
        serv(SYS_EXIT, 1, 0, 0);
        for (;;) __asm__ volatile ("hlt");
    }
    serv(SYS_WRITE, 1, (long)(uintptr_t)"GUI: Framebuffer mapped, starting render...\n", 44);

    s_fb           = (volatile uint8_t*)(uintptr_t)fb_va;
    s_width        = info.width;
    s_height       = info.height;
    s_pitch        = info.pitch;
    s_bpe          = info.bytes_per_pixel;
    s_red_pos      = info.red_pos;
    s_red_size     = info.red_size;
    s_green_pos    = info.green_pos;
    s_green_size   = info.green_size;
    s_blue_pos     = info.blue_pos;
    s_blue_size    = info.blue_size;

    /* 2) Take exclusive input control. */
    serv(SYS_SET_GUI_MODE, 1, 0, 0);

    /* 3) Initialize mouse position (center of screen). */
    s_mouse_x = (int)s_width / 2;
    s_mouse_y = (int)s_height / 2;
    s_mouse_buttons = 0;
    s_prev_buttons = 0;

    /* 4) Initialize window (centered, 1/3 of screen size). */
    s_win_w = (int)s_width / 3;
    s_win_h = (int)s_height / 3;
    s_win_x = ((int)s_width - s_win_w) / 2;
    s_win_y = ((int)s_height - s_win_h) / 2;

    /* 5) Initialize dragging state. */
    s_is_dragging = 0;
    s_drag_offset_x = 0;
    s_drag_offset_y = 0;

    /* 6) Initialize body color toggle state. */
    s_body_color_idx = 0;
    s_terminal_open = 0;
    s_notes_open = 0;
    s_spread_open = 0;
    s_appstore_open = 0;
    s_settings_open = 0;
    s_notes_text[0] = '\0';
    s_win_maximized = 0;
    s_win_active = 1;
    s_wallpaper_idx = 0;
    s_dock_progress = 0;
    s_dock_was_near = 0;
    s_clock_seconds = 0;
    s_last_clock_sec = -1;
    tick_clock();

    /* Milestones 1+3: initial z-order (main at the bottom, popups
     * above it in opening order), main window active, empty text
     * field, no hover glyph shown yet. */
    s_win_z_index[WIN_MAIN] = 10;
    s_win_z_index[WIN_CALC] = 20;
    s_win_z_index[WIN_TERMINAL] = 30;
    s_win_z_index[WIN_NOTES] = 40;
    s_win_z_index[WIN_SPREAD] = 50;
    s_win_z_index[WIN_APPSTORE] = 60;
    s_win_z_index[WIN_SETTINGS] = 70;
    s_win_z_index_counter = 70;
    s_active_win = WIN_MAIN;
    s_textfield[0] = '\0';
    s_textfield_cursor = 0;
    s_hover_btn = -1;
    s_prev_hover_btn = -1;
    s_calculator_open = 0;
    s_calc_expression[0] = '\0';
    s_calc_result[0] = '\0';
    s_calc_error = 0;

    /* 7) Render initial frame. */
    render_frame();

    /* 8) Decoupled loop:
     *    - event queue is drained for KEYS only (mouse deltas are dropped);
     *    - the mouse position is read absolutely each frame (latest only);
     *    - at most 60 fps (TSC limiter) so a burst cannot flood the CPU. */
    s_last_frame_tsc = read_tsc();
    for (;;) {
        while (serv(SYS_GET_EVENT, (long)(uintptr_t)&ev, 0, 0) == 0)
            handle_events(&ev);

        /* Absolute mouse position (no accumulation, no ghost replay). */
        mouse_state_t ms;
        int have_state = serv(SYS_GET_MOUSE_STATE,
                              (long)(uintptr_t)&ms, 0, 0) == 0;
        uint8_t state_buttons = have_state ? ms.buttons : s_prev_buttons;
        int left_was = (s_prev_buttons & BTN_LEFT) != 0;
        int left_is = (state_buttons & BTN_LEFT) != 0;
        if (left_is && !left_was && have_state) {
            /* Rising edge -> synthetic button event reuses the click chain. */
            event_t fake;
            fake.type = EV_MOUSE_BTN;
            fake.timestamp = 0;
            fake.data.mouse.dx = 0;
            fake.data.mouse.dy = 0;
            fake.data.mouse.buttons = state_buttons;
            fake.data.mouse.pad = 0;
            handle_events(&fake);
        } else if (!left_is && left_was && have_state) {
            s_prev_buttons = state_buttons;  /* falling edge bookkeeping */
        }

        /* 60 fps limiter (TSC). */
        uint64_t now = read_tsc();
        if (now - s_last_frame_tsc < FRAME_TSC_MIN) {
            __asm__ volatile ("pause");
            continue;
        }
        s_last_frame_tsc = now;

        if (have_state) {
            /* 1.5x sensitivity: s_mouse += delta * 3 / 2 (integer math). */
            if (!s_state_prev_valid) {
                s_state_prev_x = ms.x;
                s_state_prev_y = ms.y;
                s_state_prev_valid = 1;
                s_mouse_x = ms.x;
                s_mouse_y = ms.y;
            } else {
                int ddx = ms.x - s_state_prev_x;
                int ddy = ms.y - s_state_prev_y;
                s_state_prev_x = ms.x;
                s_state_prev_y = ms.y;
                s_mouse_x += ddx * 3 / 2;
                s_mouse_y += ddy * 3 / 2;
            }
            if (s_mouse_x < 0) s_mouse_x = 0;
            if (s_mouse_y < 0) s_mouse_y = 0;
            if (s_mouse_x >= (int)s_width) s_mouse_x = (int)s_width - 1;
            if (s_mouse_y >= (int)s_height) s_mouse_y = (int)s_height - 1;
        }

        /* Dock slide (event-free except stepping). */
        int target = s_mouse_y > (int)s_height - 70 ? DOCK_SLIDE : 0;
        int step = 0;
        if (s_dock_progress < target) {
            s_dock_progress += 6;
            if (s_dock_progress > target) s_dock_progress = target;
            step = 1;
        } else if (s_dock_progress > target) {
            s_dock_progress -= 6;
            if (s_dock_progress < target) s_dock_progress = target;
            step = 1;
        }

        if (s_is_dragging) {
            int old_x = s_win_x, old_y = s_win_y;
            if (!s_win_maximized) {
                s_win_x = s_mouse_x - s_drag_offset_x;
                s_win_y = s_mouse_y - s_drag_offset_y;
                if (s_win_x + s_win_w < 20) s_win_x = 20 - s_win_w;
                if (s_win_y < MENUBAR_H) s_win_y = MENUBAR_H;
                if (s_win_x > (int)s_width - 20) s_win_x = (int)s_width - 20;
                if (s_win_y > (int)s_height - 20) s_win_y = (int)s_height - 20;
            }
            s_dirty_enabled = 1;
            dirty_rect(old_x - 8, old_y - 8, s_win_w + 16, s_win_h + 16);
            dirty_rect(s_win_x - 8, s_win_y - 8, s_win_w + 16, s_win_h + 16);
            render_frame();
        } else {
            setup_canvas();
            int old_x = s_cursor_saved_x, old_y = s_cursor_saved_y;
            restore_cursor();
            draw_cursor(s_mouse_x, s_mouse_y, COL_WHITE);
            s_dirty_enabled = 1;
            dirty_rect(old_x - 2, old_y - 2, 36, 36);
            dirty_rect(s_cursor_saved_x - 2, s_cursor_saved_y - 2, 36, 36);
            blit_dirty_region();

            /* Dock: smart magnification gated by mouse proximity.
             * Near (y > 650) -> repaint Dock dirty rect every frame so the
             * magnification follows smoothly; far -> exactly one reset
             * frame back to base size, then never touch the Dock again. */
            int near = s_mouse_y > DOCK_NEAR_Y;
            if (step || near) {
                s_dirty_enabled = 1;
                /* Generous Dock band covers old+new geometry. */
                dirty_rect(((int)s_width - 620) / 2, (int)s_height - 140,
                           620, 132);
                render_frame();
                s_dock_was_near = near;
            } else if (s_dock_was_near) {
                s_dirty_enabled = 1;
                dirty_rect(((int)s_width - 620) / 2, (int)s_height - 140,
                           620, 132);
                render_frame();
                s_dock_was_near = 0;
            }
        }

        /* Milestone 2: hover glyphs live on the window, but mouse
         * motion by itself only moves the cursor.  Repaint the active
         * window exactly when the hovered traffic-light button
         * changes (enter / leave / switch button), so 'X'/'-'/'+'
         * appear and disappear without needing a click. */
        {
            int hx, hy, hw, hh;
            win_rect(s_active_win, &hx, &hy, &hw, &hh);
            s_hover_btn = traffic_hover(s_active_win, hx, hy);
            if (s_hover_btn != s_prev_hover_btn) {
                s_prev_hover_btn = s_hover_btn;
                if (!s_is_dragging) {
                    s_dirty_enabled = 1;
                    dirty_rect(hx - 10, hy - 10, hw + 20, hh + 20);
                    render_frame();
                }
            }
        }

        /* Clock: tick from RDTSC and repaint 1 Hz so the tray clock advances
         * even while the mouse is idle (menubar clock rect only). */
        tick_clock();
        if (s_clock_seconds != s_last_clock_sec) {
            s_last_clock_sec = s_clock_seconds;
            if (!s_is_dragging) {
                s_dirty_enabled = 1;
                dirty_rect((int)s_width - 140, 0, 140, MENUBAR_H); /* analog+digital+battery+wifi */
                render_frame();
            }
        }
    }

    for (;;) __asm__ volatile ("hlt");
}
