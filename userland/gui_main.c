/* ============================================================================
 *  MOP OS - Standalone Ring-3 GUI (Step 13.2 : Modern Interactive Desktop)
 *
 *  A freestanding, no-libc ELF64 desktop, linked at 0x800000 by user.ld and
 *  packed into the initrd (bin/gui.elf).  The kernel provides ONLY the raw
 *  resources; every pixel of this screen is drawn here, in Ring 3:
 *
 *    * Framebuffer from SYS_MAP_FRAMEBUFFER (33), input from
 *      SYS_GET_MOUSE_STATE (37, absolute position) and SYS_GET_EVENT (34).
 *    * Fixed mode contract: 1280x720 @ 32 bpp, Pitch = 1280 * 4 = 5120.
 *
 *  Rendering model : DOUBLE BUFFERING.  All drawing happens into a static
 *  back buffer in RAM (s_backbuf, 1280*720*4 = 3,686,400 bytes, .bss - no
 *  malloc); at the end of every frame the whole buffer is copied to the
 *  framebuffer.  Nothing ever paints half a frame, so there are NO trails,
 *  NO ghosts, NO tearing - ever.
 *
 *  Scene           : dark-mode wallpaper (deep blue -> black) with two glow
 *                    spots, a centered dark rounded window with drop shadow,
 *                    dark title bar, three interactive traffic-light buttons
 *                    (close/minimize/maximize) with hover icons, full window
 *                    dragging, and a macOS-style arrow pointer on top.
 *
 *  Exit            : ESC (Set 1 scancode 0x01) or EV_QUIT -> restore text
 *                    input mode (SYS_SET_GUI_MODE 0) and SYS_EXIT.
 *                    Hidden key 'd' deliberately derefs a bad pointer to
 *                    verify the kernel's Ring-3 crash recovery.
 * ========================================================================== */
#include <stdint.h>
#include <stddef.h>

/* 8x16 VGA glyphs (the same table the kernel console uses) - the Ring-3 GUI
 * needs real text for the Wi-Fi menu.  The table is static const, so it lands
 * in .rodata of this ELF and costs nothing at runtime. */
#include "../font8x16.h"

#define SYS_WRITE            0
#define SYS_EXIT             4
#define SYS_MAP_FRAMEBUFFER  33
#define SYS_GET_EVENT        34
#define SYS_SET_GUI_MODE     35
#define SYS_GET_MOUSE_STATE  37
#define SYS_WIFI_SCAN        42
#define SYS_WIFI_CONNECT     43
#define SYS_DHCP_RENEW       44

#define SCAN_ESC             0x01
#define SCAN_D               0x20

#define EV_MOUSE_BTN       2
#define EV_KEY_PRESS         3
#define EV_QUIT              6

#define SCREEN_W             1280u
#define SCREEN_H             720u
#define SCREEN_PITCH         5120u
#define SCREEN_PIXELS        (SCREEN_W * SCREEN_H)

/* Mouse button mask: PS/2 packet byte0 & 0x07 -> bit0=left, bit1=right, bit2=mid */
#define BTN_LEFT             0x01u

/* Control-button hit radius (slightly larger than the drawn circle for easy
 * targeting). */
#define BTN_RAD_HIT          9

#define WIN_W                600
#define WIN_H                400
#define WIN_RADIUS           12
#define TITLE_H              36

/* ---------------------------------------------------------------- */
/* Back buffer (static, in .bss, no malloc) - the entire desktop.    */
/* ---------------------------------------------------------------- */
static uint32_t s_backbuf[SCREEN_PIXELS];   /* 3,686,400 bytes */

/* The wallpaper (gradient + glow waves) is a static image: it is baked
 * ONCE at start-up into this cache and blitted from there, so the event
 * loop never recomputes a colour gradient.  Same .bss story as the back
 * buffer - no cost on disk. */
static uint32_t s_wall[SCREEN_PIXELS];
static int      s_wall_ready;

/* ---------------------------------------------------------------- */
/* Framebuffer mapping info (kernel ABI, byte-for-byte)               */
/* ---------------------------------------------------------------- */
typedef struct {
    uintptr_t base_phys;
    uint64_t  size;
    uint32_t  width, height, pitch;
    uint8_t   bpp, bytes_per_pixel;
    uint8_t   red_pos, red_size;
    uint8_t   green_pos, green_size;
    uint8_t   blue_pos, blue_size;
    uint8_t   pad[3];
} fb_info_t;

typedef struct {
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

typedef struct {
    int32_t x, y;
    uint8_t buttons;
    uint8_t pad[3];
} mouse_state_t;

/* ---------------------------------------------------------------- */
/* Wi-Fi bridge ABI - must stay byte-for-byte identical to the      */
/* kernel side (kernel/events/syscall_ext.h : wifi_net_t).          */
/* ---------------------------------------------------------------- */
typedef struct {
    char     ssid[32];
    uint8_t  signal;      /* strength in percent, 0..100 */
    uint8_t  secured;     /* 1 = password protected     */
    uint8_t  reserved[2];
    uint32_t channel;
    char     ip[16];      /* dotted-quad of the live link */
    char     gateway[16];
    uint8_t  connected;   /* 1 = link up                  */
    uint8_t  pad[3];
    uint8_t  pad2[2];
} wifi_net_t;

#define WIFI_MAX_NETS 8

static long serv(long num, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}

static void dbg_msg(const char* s, unsigned long n)
{
    (void)serv(SYS_WRITE, 1, (long)(uintptr_t)s, (long)n);
}

/* ---------------------------------------------------------------- */
/* Framebuffer state                                                 */
/* ---------------------------------------------------------------- */
static volatile uint8_t* s_fb;
static uint32_t s_width, s_height, s_pitch, s_bpe;
static uint8_t  s_red_pos, s_red_size, s_green_pos, s_green_size;
static uint8_t  s_blue_pos, s_blue_size;

static uint32_t scale_channel(uint8_t v, uint8_t bits)
{
    if (bits >= 8u) return v;
    if (bits == 0u) return 0u;
    return ((uint32_t)v * ((1u << bits) - 1u) + 127u) / 255u;
}

static uint32_t pack_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    return (scale_channel(r, s_red_size) << s_red_pos) |
           (scale_channel(g, s_green_size) << s_green_pos) |
           (scale_channel(b, s_blue_size) << s_blue_pos);
}

static void unpack_rgb(uint32_t px, uint8_t* r, uint8_t* g, uint8_t* b)
{
    *r = (uint8_t)((px >> s_red_pos)   & ((1u << s_red_size)   - 1u));
    *g = (uint8_t)((px >> s_green_pos) & ((1u << s_green_size) - 1u));
    *b = (uint8_t)((px >> s_blue_pos)  & ((1u << s_blue_size)  - 1u));
    if (s_red_size   < 8u) *r = (uint8_t)((*r * 255u) / ((1u << s_red_size)   - 1u));
    if (s_green_size < 8u) *g = (uint8_t)((*g * 255u) / ((1u << s_green_size) - 1u));
    if (s_blue_size  < 8u) *b = (uint8_t)((*b * 255u) / ((1u << s_blue_size)  - 1u));
}

/* ---------------------------------------------------------------- */
/* Clip rectangle                                                    */
/*                                                                    */
/* Every primitive is confined to it.  A dirty rectangle is therefore  */
/* re-rendered by simply clipping the scene to that box - the drawing  */
/* code itself needs no region awareness.                             */
/* ---------------------------------------------------------------- */
static int s_clip_x0, s_clip_y0, s_clip_x1, s_clip_y1;

static void clip_reset(void)
{
    s_clip_x0 = 0;
    s_clip_y0 = 0;
    s_clip_x1 = (int)s_width;
    s_clip_y1 = (int)s_height;
}

static void clip_set(int x, int y, int w, int h)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w, y1 = y + h;

    if (x1 > (int)s_width)  x1 = (int)s_width;
    if (y1 > (int)s_height) y1 = (int)s_height;
    s_clip_x0 = x0; s_clip_y0 = y0;
    s_clip_x1 = x1; s_clip_y1 = y1;
}

static int clip_empty(void)
{
    return s_clip_x0 >= s_clip_x1 || s_clip_y0 >= s_clip_y1;
}

/* ---------------------------------------------------------------- */
/* Back-buffer primitives                                            */
/* ---------------------------------------------------------------- */
static void bb_put(int x, int y, uint32_t px)
{
    if ((uint32_t)x >= s_width || (uint32_t)y >= s_height)
        return;
    if (x < s_clip_x0 || x >= s_clip_x1 ||
        y < s_clip_y0 || y >= s_clip_y1)
        return;
    s_backbuf[(uint32_t)y * s_width + (uint32_t)x] = px;
}

/* alpha: 0 = dst kept, 255 = src fully replaces dst */
static uint32_t blend_px(uint32_t dst, uint32_t src, uint8_t alpha)
{
    uint8_t dr, dg, db, sr, sg, sb;
    uint32_t inv = (uint32_t)(255u - alpha);

    unpack_rgb(dst, &dr, &dg, &db);
    unpack_rgb(src, &sr, &sg, &sb);
    return pack_rgb((uint8_t)(((uint32_t)sr * alpha + (uint32_t)dr * inv) / 255u),
                    (uint8_t)(((uint32_t)sg * alpha + (uint32_t)dg * inv) / 255u),
                    (uint8_t)(((uint32_t)sb * alpha + (uint32_t)db * inv) / 255u));
}

static void bb_blend(int x, int y, uint32_t src, uint8_t alpha)
{
    if ((uint32_t)x >= s_width || (uint32_t)y >= s_height)
        return;
    if (x < s_clip_x0 || x >= s_clip_x1 ||
        y < s_clip_y0 || y >= s_clip_y1)
        return;
    s_backbuf[(uint32_t)y * s_width + (uint32_t)x] =
        blend_px(s_backbuf[(uint32_t)y * s_width + (uint32_t)x], src, alpha);
}

static void fill_rect(int x, int y, int w, int h, uint32_t px)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w, y1 = y + h;
    int xx, yy;

    if (x1 > (int)s_width)  x1 = (int)s_width;
    if (y1 > (int)s_height) y1 = (int)s_height;
    if (x0 < s_clip_x0) x0 = s_clip_x0;
    if (y0 < s_clip_y0) y0 = s_clip_y0;
    if (x1 > s_clip_x1) x1 = s_clip_x1;
    if (y1 > s_clip_y1) y1 = s_clip_y1;
    if (x0 >= x1 || y0 >= y1)
        return;
    for (yy = y0; yy < y1; yy++) {
        uint32_t* row = s_backbuf + (uint32_t)yy * s_width;
        for (xx = x0; xx < x1; xx++)
            row[xx] = px;
    }
}

/* Translucent rectangle (alpha 0 = keep the destination, 255 = replace it).
 * Used for the top bar and for the soft hover glow behind the Wi-Fi glyph. */
static void fill_rect_alpha(int x, int y, int w, int h, uint32_t px,
                            uint8_t alpha)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w, y1 = y + h;
    int xx, yy;

    if (x1 > (int)s_width)  x1 = (int)s_width;
    if (y1 > (int)s_height) y1 = (int)s_height;
    if (x0 < s_clip_x0) x0 = s_clip_x0;
    if (y0 < s_clip_y0) y0 = s_clip_y0;
    if (x1 > s_clip_x1) x1 = s_clip_x1;
    if (y1 > s_clip_y1) y1 = s_clip_y1;
    if (x0 >= x1 || y0 >= y1)
        return;
    for (yy = y0; yy < y1; yy++) {
        uint32_t* row = s_backbuf + (uint32_t)yy * s_width;
        for (xx = x0; xx < x1; xx++)
            row[xx] = blend_px(row[xx], px, alpha);
    }
}

/* Rounded-rect test: four corner radii (top-left, top-right, bottom-right,
 * bottom-left).  A point is inside if it is inside the bounding box AND not
 * outside any corner circle sector (circle equation: dx^2 + dy^2 <= r^2). */
static int rounded_inside(int px, int py, int x, int y, int w, int h,
                          int rtl, int rtr, int rbr, int rbl)
{
    int in_x = px - x, in_y = py - y;

    if (in_x < 0 || in_y < 0 || in_x >= w || in_y >= h)
        return 0;

    /* corners */
    if (in_x < rtl && in_y < rtl) {
        int dx = rtl - 1 - in_x, dy = rtl - 1 - in_y;
        return dx * dx + dy * dy <= (rtl - 1) * (rtl - 1);
    }
    if (in_x >= w - rtr && in_y < rtr) {
        int dx = in_x - (w - rtr), dy = rtr - 1 - in_y;
        return dx * dx + dy * dy <= (rtr - 1) * (rtr - 1);
    }
    if (in_x >= w - rbr && in_y >= h - rbr) {
        int dx = in_x - (w - rbr), dy = in_y - (h - rbr);
        return dx * dx + dy * dy <= (rbr - 1) * (rbr - 1);
    }
    if (in_x < rbl && in_y >= h - rbl) {
        int dx = rbl - 1 - in_x, dy = in_y - (h - rbl);
        return dx * dx + dy * dy <= (rbl - 1) * (rbl - 1);
    }
    return 1;
}

static void fill_rounded(int x, int y, int w, int h,
                         int rtl, int rtr, int rbr, int rbl,
                         uint32_t src, uint8_t alpha)
{
    int xx, yy;
    int y0 = y < s_clip_y0 ? s_clip_y0 : y;
    int y1 = y + h > s_clip_y1 ? s_clip_y1 : y + h;
    int x0 = x < s_clip_x0 ? s_clip_x0 : x;
    int x1 = x + w > s_clip_x1 ? s_clip_x1 : x + w;

    for (yy = y0; yy < y1; yy++) {
        if ((uint32_t)yy >= s_height)
            continue;
        for (xx = x0; xx < x1; xx++) {
            if ((uint32_t)xx >= s_width)
                continue;
            if (!rounded_inside(xx, yy, x, y, w, h, rtl, rtr, rbr, rbl))
                continue;
            if (alpha == 255u)
                s_backbuf[(uint32_t)yy * s_width + (uint32_t)xx] = src;
            else
                bb_blend(xx, yy, src, alpha);
        }
    }
}

static void fill_circle(int cx, int cy, int r, uint32_t src, uint8_t alpha)
{
    int xx, yy;
    int r2 = r * r;
    int y0 = cy - r < s_clip_y0 ? s_clip_y0 : cy - r;
    int y1 = cy + r >= s_clip_y1 ? s_clip_y1 - 1 : cy + r;
    int x0 = cx - r < s_clip_x0 ? s_clip_x0 : cx - r;
    int x1 = cx + r >= s_clip_x1 ? s_clip_x1 - 1 : cx + r;

    for (yy = y0; yy <= y1; yy++) {
        if ((uint32_t)yy >= s_height)
            continue;
        for (xx = x0; xx <= x1; xx++) {
            int dx = xx - cx, dy = yy - cy;
            if ((uint32_t)xx >= s_width || dx * dx + dy * dy > r2)
                continue;
            if (alpha == 255u)
                s_backbuf[(uint32_t)yy * s_width + (uint32_t)xx] = src;
            else
                bb_blend(xx, yy, src, alpha);
        }
    }
}

/* ============================================================================
 *  Helper: draw_rounded_rect(x, y, w, h, radius, color)
 *
 *  Filled rounded rectangle with a UNIFORM corner radius.  Corner pixels are
 *  kept only when (dx)^2 + (dy)^2 <= r^2 (the circle equation x^2 + y^2 =
 *  r^2), so the corners are genuinely rounded.  Used for the window body and
 *  the title bar.
 * ========================================================================== */
static void draw_rounded_rect(int x, int y, int w, int h, int r, uint32_t color)
{
    fill_rounded(x, y, w, h, r, r, r, r, color, 255u);
}

/* ---------------------------------------------------------------- */
/* Wallpaper : deep-blue -> black gradient + two glow spots          */
/* ---------------------------------------------------------------- */
#define GLOW_TEAL_A  200u
#define GLOW_VIOLET_A 190u

static uint8_t s_falloff[1024];    /* smoothstep-ish radial falloff        */
static int     s_falloff_ready;

static void falloff_init(void)
{
    int k;

    if (s_falloff_ready)
        return;
    for (k = 0; k < 1024; k++) {
        uint32_t t = (uint32_t)k * 255u / 1023u;    /* 0 (edge) .. 255 (center) */
        uint32_t a = (t * t) / 255u;                /* quadratic                */
        s_falloff[k] = (uint8_t)a;
    }
    s_falloff_ready = 1;
}

/* Additive glow: each pixel is brightened toward (gr,gg,gb) by the
 * falloff of its distance from the circle centre. */
static void draw_glow(int cx, int cy, int rad,
                      uint8_t gr, uint8_t gg, uint8_t gb, uint8_t max_a)
{
    int x, y;
    uint32_t r2 = (uint32_t)rad * (uint32_t)rad;
    int gx0 = cx - rad < s_clip_x0 ? s_clip_x0 : cx - rad;
    int gx1 = cx + rad >= s_clip_x1 ? s_clip_x1 - 1 : cx + rad;
    int gy0 = cy - rad < s_clip_y0 ? s_clip_y0 : cy - rad;
    int gy1 = cy + rad >= s_clip_y1 ? s_clip_y1 - 1 : cy + rad;
    uint32_t x0 = (uint32_t)(gx0 < 0 ? 0 : gx0);
    uint32_t x1 = (uint32_t)(gx1 >= (int)s_width ? s_width - 1 : gx1);
    uint32_t y0 = (uint32_t)(gy0 < 0 ? 0 : gy0);
    uint32_t y1 = (uint32_t)(gy1 >= (int)s_height ? s_height - 1 : gy1);

    falloff_init();
    for (y = (int)y0; y <= (int)y1; y++) {
        for (x = (int)x0; x <= (int)x1; x++) {
            uint32_t dx = (uint32_t)(x - cx);
            uint32_t dy = (uint32_t)(y - cy);
            uint32_t d2 = dx * dx + dy * dy;
            uint32_t k, a, dr, dg, db;
            uint8_t r, g, b;
            uint32_t dst_px = s_backbuf[(uint32_t)y * s_width + (uint32_t)x];

            if (d2 >= r2)
                continue;
            k = (r2 - d2) * 1024u / r2;
            a = ((uint32_t)s_falloff[k] * max_a) / 255u;
            unpack_rgb(dst_px, &r, &g, &b);
            dr = (uint32_t)r + ((uint32_t)gr * a) / 255u;
            dg = (uint32_t)g + ((uint32_t)gg * a) / 255u;
            db = (uint32_t)b + ((uint32_t)gb * a) / 255u;
            if (dr > 255u) dr = 255u;
            if (dg > 255u) dg = 255u;
            if (db > 255u) db = 255u;
            if ((int)x < s_clip_x0 || (int)x >= s_clip_x1 ||
                (int)y < s_clip_y0 || (int)y >= s_clip_y1)
                continue;
            s_backbuf[(uint32_t)y * s_width + (uint32_t)x] =
                pack_rgb((uint8_t)dr, (uint8_t)dg, (uint8_t)db);
        }
    }
}

static void draw_wallpaper(void)
{
    uint32_t y;

    /* Vertical gradient deep-blue #0a192f -> black, one colour per row. */
    for (y = 0; y < s_height; y++) {
        uint32_t t = y * 255u / (s_height - 1u);   /* 0..255 top..bottom */
        uint32_t r = 0x0au * (255u - t) / 255u;
        uint32_t g = 0x19u * (255u - t) / 255u;
        uint32_t b = 0x2fu * (255u - t) / 255u;
        uint32_t px = pack_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
        fill_rect(0, (int)y, (int)s_width, 1, px);
    }

    /* Glow "waves": teal top-right, violet bottom-left. */
    draw_glow(1055, 150, 330, 0x00u, 0xaau, 0xdcu, GLOW_TEAL_A);
    draw_glow(190, 600, 380, 0x96u, 0x3cu, 0xd6u, GLOW_VIOLET_A);
}

/* Bake the wallpaper into s_wall once (start-up only). */
static void bake_wallpaper(void)
{
    uint32_t i, n = (uint32_t)s_width * (uint32_t)s_height;

    if (n == 0u || n > (uint32_t)SCREEN_PIXELS)
        return;                     /* exotic mode: fall back to drawing */

    clip_reset();
    draw_wallpaper();               /* full-screen render into backbuf    */
    for (i = 0; i < n; i++)
        s_wall[i] = s_backbuf[i];
    s_wall_ready = 1;
}

/* Scene layer 0: the baked wallpaper, copied only inside the clip box. */
static void draw_wallpaper_cached(void)
{
    int x0, y0, x1, y1, y;

    if (!s_wall_ready) {
        draw_wallpaper();           /* not bakeable: compute it here      */
        return;
    }

    x0 = s_clip_x0; y0 = s_clip_y0;
    x1 = s_clip_x1; y1 = s_clip_y1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)s_width)  x1 = (int)s_width;
    if (y1 > (int)s_height) y1 = (int)s_height;

    for (y = y0; y < y1; y++) {
        uint32_t*       d = s_backbuf + (uint32_t)y * s_width;
        const uint32_t* s = s_wall    + (uint32_t)y * s_width;
        int x;
        for (x = x0; x < x1; x++)
            d[x] = s[x];
    }
}

/* ---------------------------------------------------------------- */
/* Window state                                                      */
/* ---------------------------------------------------------------- */
static int  s_win_x, s_win_y;          /* current top-left              */
static int  s_win_w = WIN_W, s_win_h = WIN_H;  /* current size                  */
static int  s_normal_x, s_normal_y;    /* normal (restore) rectangle    */
static int  s_normal_w = WIN_W, s_normal_h = WIN_H;
static int  s_dragging   = 0;          /* 1 while left-dragging title   */
static int  s_drag_ox, s_drag_oy;      /* mouse offset from top-left    */
static int  s_maximized  = 0;          /* 1 = fullscreen                */
static int  s_win_visible = 1;         /* 0 = hidden (minimized)        */
static int  s_hovered_btn = -1;        /* index of hovered button       */
static uint8_t s_prev_buttons = 0;     /* previous-frame buttons        */

static uint32_t btn_color[3];   /* brand colors (set in main)    */
static uint32_t btn_rim[3];     /* darker rim shades             */

/* Basic line primitive (Bresenham) used to draw hover icons. */
static void bb_line(int x0, int y0, int x1, int y1, uint32_t color)
{
    int dx = x1 - x0; if (dx < 0) dx = -dx;
    int dy = y1 - y0; if (dy < 0) dy = -dy;
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx - dy;

    for (;;) {
        bb_put(x0, y0, color);
        if (x0 == x1 && y0 == y1)
            break;
        {
            int e2 = 2 * err;
            if (e2 > -dy) { err -= dy; x0 += sx; }
            if (e2 <  dx) { err += dx; y0 += sy; }
        }
    }
}

/* Draw the hover icon inside a control button.
 * kind: 0 = close  (crossed lines X), 1 = minimize (horizontal dash -),
 *       2 = maximize (small square outline).  Drawn in a dark color. */
static void draw_btn_icon(int kind, int cx, int cy, uint32_t color)
{
    int s = 3;
    switch (kind) {
    case 0: /* close: X */
        bb_line(cx - s, cy - s, cx + s, cy + s, color);
        bb_line(cx - s, cy + s, cx + s, cy - s, color);
        break;
    case 1: /* minimize: horizontal dash (-) */
        bb_line(cx - s, cy, cx + s, cy, color);
        break;
    case 2: /* maximize: small square outline */
        bb_line(cx - s, cy - s, cx + s, cy - s, color);
        bb_line(cx - s, cy + s, cx + s, cy + s, color);
        bb_line(cx - s, cy - s, cx - s, cy + s, color);
        bb_line(cx + s, cy - s, cx + s, cy + s, color);
        break;
    }
}

/* ---------------------------------------------------------------- */
/* Modern dark-mode window : drop shadow + rounded body +
 * interactive traffic-light buttons                                */
/* ---------------------------------------------------------------- */
static void draw_window(void)
{
    int i;

    if (!s_win_visible)
        return;

    const int wx = s_win_x;
    const int wy = s_win_y;
    const int ww = s_win_w;
    const int wh = s_win_h;
    const int title_y = wy;

    /* Drop shadow - two stacked translucent rounded layers (3D feel). */
    fill_rounded(wx + 12, wy + 18, ww, wh,
                 WIN_RADIUS + 2, WIN_RADIUS + 2, WIN_RADIUS + 2, WIN_RADIUS + 2,
                 pack_rgb(0, 0, 0), 120u);
    fill_rounded(wx + 6, wy + 9, ww, wh,
                 WIN_RADIUS + 1, WIN_RADIUS + 1, WIN_RADIUS + 1, WIN_RADIUS + 1,
                 pack_rgb(0, 0, 0), 70u);

    /* Body - dark mode, rounded corners via draw_rounded_rect (circle eq). */
    draw_rounded_rect(wx, wy, ww, wh, WIN_RADIUS,
                      pack_rgb(0x1e, 0x1e, 0x1e));

    /* Title bar - dark, top corners rounded, bottom edge flat so it merges
     * seamlessly with the body.  Built with draw_rounded_rect then squaring
     * off the bottom strip (same color, no visible seam). */
    draw_rounded_rect(wx, title_y, ww, TITLE_H, WIN_RADIUS,
                      pack_rgb(0x2a, 0x2a, 0x2a));
    fill_rect(wx, title_y + WIN_RADIUS, ww, TITLE_H - WIN_RADIUS,
              pack_rgb(0x2a, 0x2a, 0x2a));

    /* Hairline divider between title bar and body. */
    fill_rect(wx + 1, title_y + TITLE_H, ww - 2, 1, pack_rgb(0x44, 0x44, 0x44));

    /* Traffic-light control buttons (top-left of title bar).
     * Colors: close #FF5F56, minimize #FFBD2E, maximize #27C93F. */
    for (i = 0; i < 3; i++) {
        int cx = wx + 22 + i * 22;
        int cy = title_y + TITLE_H / 2;
        int hovered = (s_hovered_btn == i);

        fill_circle(cx, cy, 8, btn_rim[i], 255u);
        fill_circle(cx, cy, 6, btn_color[i], 255u);
        if (hovered)
            draw_btn_icon(i, cx, cy, pack_rgb(0x1a, 0x1a, 0x1a));
    }
}

/* ---------------------------------------------------------------- */
/* macOS-style arrow cursor                                           */
/* ---------------------------------------------------------------- */
static const char* s_arrow[] = {
    "X............",
    "XX...........",
    "X#X..........",
    "X##X.........",
    "X###X........",
    "X####X.......",
    "X#####X......",
    "X######X.....",
    "X#######X....",
    "X########X...",
    "X####XXXXX...",
    "X#X#X........",
    "XX.X#X.......",
    "...X#X.......",
    "...XXX.......",
};
#define ARROW_ROWS  (sizeof(s_arrow) / sizeof(s_arrow[0]))

static void draw_arrow(int mx, int my)
{
    uint32_t white = pack_rgb(0xff, 0xff, 0xff);
    uint32_t black = pack_rgb(0x00, 0x00, 0x00);
    uint32_t row;

    for (row = 0; row < ARROW_ROWS; row++) {
        const char* s = s_arrow[row];
        int col = 0;

        while (*s) {
            /* outline pass: every non-dot pixel is white */
            if (*s != '.')
                bb_put(mx + col, (int)(my + (int)row), white);
            s++;
            col++;
        }
    }
    for (row = 0; row < ARROW_ROWS; row++) {
        const char* s = s_arrow[row];
        int col = 0;

        while (*s) {
            if (*s == '#')
                bb_put(mx + col, (int)(my + (int)row), black);
            s++;
            col++;
        }
    }
}

/* ---------------------------------------------------------------- */
/* Text : 8x16 VGA glyphs (the same table the kernel console uses)  */
/* ---------------------------------------------------------------- */
static int text_width(const char* s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n * 8;
}

/* Tiny string compare (the GUI has no libc). */
static int str_eq(const char* a, const char* b)
{
    int i = 0;
    if (!a || !b)
        return 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i])
            return 0;
        i++;
    }
    return a[i] == b[i];
}

static void draw_text(int x, int y, const char* s, uint32_t color)
{
    int col = 0;

    if (!s)
        return;
    while (*s) {
        unsigned char ch = (unsigned char)*s++;
        int row;

        if (ch < 32u || ch > 126u)
            ch = '?';
        for (row = 0; row < 16; row++) {
            uint8_t bits = font8x16[ch][row];
            int b;
            for (b = 0; b < 8; b++) {
                if (bits & (0x80u >> b))
                    bb_put(x + col * 8 + b, y + row, color);
            }
        }
        col++;
    }
}

/* Centred variant: the string is centred inside [x, x+w). */
static void draw_text_center(int x, int y, int w, const char* s,
                              uint32_t color)
{
    draw_text(x + (w - text_width(s)) / 2, y, s, color);
}

/* ---------------------------------------------------------------- */
/* Wi-Fi tray : icon, drop-down menu, and the kernel bridge         */
/* ---------------------------------------------------------------- */

/* --- geometry ---------------------------------------------------- */
#define TOPBAR_H      30            /* height of the top bar          */
#define WIFI_ICON_CX  ((int)SCREEN_W - 32)
#define WIFI_ICON_CY  (TOPBAR_H / 2)
#define WIFI_HIT_R    19            /* click/hover radius of the icon */

#define MENU_W        250           /* drop-down width                  */
#define MENU_H        150           /* drop-down height                */
#define MENU_RADIUS   12
#define MENU_X        ((int)SCREEN_W - MENU_W - 12)
#define MENU_Y        (TOPBAR_H + 6)
#define MENU_HEAD_H   26            /* title + separator               */
#define MENU_ROW0_Y   30            /* first network row               */
#define MENU_ROW_H    20
#define MENU_LINK_Y   56            /* "Status: Connected" info line   */
#define MENU_IP_Y     76            /* "IP: ..." info line             */
#define MENU_GW_Y     100           /* "Gateway: ..." info line        */
#define MENU_BTN_Y    130           /* footer buttons / status line    */
#define MENU_BTN_H    20

/* Footer buttons: "Renew DHCP" on the left, the Wi-Fi on/off on the right. */
#define BTN_RENEW_X   (MENU_X + 12)
#define BTN_RENEW_W   96
#define BTN_OFF_X     (MENU_X + 12 + 96 + 6)
#define BTN_OFF_W     (MENU_W - 24 - 96 - 6)

/* Accelerated cursor (2.5x sensitivity): the kernel reports raw PS/2
 * deltas; these accumulate into the position the user actually sees. */
static int32_t   s_cur_x, s_cur_y;
static int32_t   s_raw_prev_x, s_raw_prev_y;
static int       s_cursor_seeded;
static int       s_rescan_pending;   /* re-scan after a DHCP renew      */

/* Pointer tracking for the dirty-rect logic: where the arrow was drawn and
 * where it is going.  The old box is repainted from the scene, the new box
 * gets the arrow - no full-screen clear anywhere. */
static int       s_cur_drawn_x = -1, s_cur_drawn_y = -1;

/* The pointer is 13x15; the repaint box is a little larger so the corners
 * of the old arrow are covered as well. */
#define CURSOR_BOX_W 18
#define CURSOR_BOX_H 20

/* Pointer sensitivity.  The kernel reports 1:1 PS/2 deltas; they are
 * amplified here.  2.5x felt sluggish across a 1280x720 screen, 5x is the
 * sweet spot: the pointer crosses the desktop in two swipes while small
 * targets are still reachable. */
#define CURSOR_GAIN 5

/* --- state ------------------------------------------------------- */
static wifi_net_t s_nets[WIFI_MAX_NETS];
static int        s_net_count;
static int        s_menu_open;
static int        s_wifi_on = 1;
static int        s_icon_hover;
static int        s_hover_row = -1;
static int        s_hover_off;
static int        s_click_x, s_click_y;   /* the last click (readout) */
static int        s_click_seen;
static int        s_hover_row_prev = -1;
static int        s_icon_hover_prev = 0;
static int        s_hover_renew;

/* lease renewal state: 0 = idle, 1 = renewing, 2 = renewed, 3 = failed */
static int        s_renew_state;
static int        s_renew_pending;
static uint64_t   s_renew_t0;

/* connection state machine: 0 = idle, 1 = "Connecting...", 2 = "Connected" */
static int        s_conn_state;
static char       s_conn_ssid[32];
static uint64_t   s_conn_tsc0;
static uint32_t   s_conn_frames;
static uint64_t   s_tsc_hz        = 1000000000ull; /* TSC rate (1 GHz nominal) */
static uint64_t   s_connect_ticks = 2000000000ull; /* 2 seconds worth of TSC   */

/* click bookkeeping (s_prev_buttons is shared with the window drag code) */
static uint8_t    s_event_buttons;
static uint32_t   s_frame_no;
static uint32_t   s_last_click_frame;
static int        s_last_click_x, s_last_click_y;
static int        s_wifi_click_ate;  /* the tray consumed this frame's click */

/* --- palette ----------------------------------------------------- */
#define COL_TEXT      0xf2, 0xf4, 0xf8
#define COL_DIM       0x8a, 0x90, 0x9e
#define COL_ACCENT    0x7c, 0xc4, 0xff
#define COL_OK        0x5a, 0xd1, 0x8a

/* Integer square root (arc math, no floating point). */
static int isqrt_int(int n)
{
    int r = 0;
    while (r * r <= n)
        r++;
    return r - 1;
}

static int pt_in_circle(int px, int py, int cx, int cy, int r)
{
    int dx = px - cx, dy = py - cy;
    return dx * dx + dy * dy <= r * r;
}

static int pt_in_rect(int px, int py, int x, int y, int w, int h)
{
    return px >= x && px < x + w && py >= y && py < y + h;
}

/* Wi-Fi glyph: three nested arcs (radius 5/9/13) above the dot. */
static void draw_wifi_arcs(int cx, int cy, uint32_t color)
{
    static const int radii[3] = { 5, 9, 13 };
    int r;

    for (r = 0; r < 3; r++) {
        int rad = radii[r];
        int dx;
        for (dx = -rad; dx <= rad; dx++) {
            int dy = isqrt_int(rad * rad - dx * dx);
            bb_put(cx + dx, cy - dy, color);
            bb_put(cx + dx, cy - dy + 1, color);
        }
    }
    fill_circle(cx, cy, 2, color, 255u);
}

/* Signal strength: four ascending bars, filled up to the signal level. */
static void draw_signal_bars(int x, int y, int percent, uint32_t color)
{
    static const int heights[4] = { 4, 7, 10, 13 };
    int i;
    int filled = (percent * 4 + 50) / 100;

    if (filled < 0) filled = 0;
    if (filled > 4) filled = 4;
    for (i = 0; i < 4; i++) {
        int h = heights[i];
        uint32_t c = (i < filled) ? color : pack_rgb(0x4a, 0x4d, 0x57);
        fill_rect(x + i * 5, y + 13 - h, 3, h, c);
    }
}

/* Padlock (locked network): shackle + body. */
static void draw_lock(int x, int y, uint32_t color)
{
    int dx;

    for (dx = -4; dx <= 4; dx++) {
        int dy = isqrt_int(16 - dx * dx);
        bb_put(x + 5 + dx, y + 6 - dy, color);
        bb_put(x + 5 + dx, y + 7 - dy, color);
    }
    fill_rounded(x, y + 6, 11, 8, 2, 2, 2, 2, color, 255u);
}

/* ---------------------------------------------------------------- */
/* Time base : RDTSC (there is no kernel clock syscall)              */
/* ---------------------------------------------------------------- */
static uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void cpu_cpuid(uint32_t leaf, uint32_t* r)
{
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                      : "a"(leaf), "c"(0));
    r[0] = a; r[1] = b; r[2] = c; r[3] = d;
}

/* TSC rate in Hz.  KVM exposes it exactly (leaf 0x40000010), otherwise we
 * read CPUID 0x15/0x16 and finally fall back to the 1 GHz nominal rate that
 * QEMU's TCG uses - the same assumption the Ring-0 display server makes. */
static uint64_t detect_tsc_hz(void)
{
    uint32_t r[4];
    uint64_t hz = 0;

    cpu_cpuid(0x80000000u, r);
    if (r[0] >= 0x40000010u) {           /* KVM paravirt: kHz in EAX */
        cpu_cpuid(0x40000010u, r);
        if (r[0])
            hz = (uint64_t)r[0] * 1000ull;
    }
    if (!hz) {
        cpu_cpuid(0, r);
        if (r[0] >= 0x15u) {             /* crystal clock * ratio */
            cpu_cpuid(0x15u, r);
            if (r[0] && r[1] && r[2])
                hz = (uint64_t)r[2] * r[0] / r[1];
        }
    }
    if (!hz) {
        cpu_cpuid(0, r);
        if (r[0] >= 0x16u) {             /* base frequency in MHz */
            cpu_cpuid(0x16u, r);
            if (r[0])
                hz = (uint64_t)r[0] * 1000000ull;
        }
    }
    if (hz < 100000000ull || hz > 20000000000ull)
        hz = 1000000000ull;
    return hz;
}

/* ---------------------------------------------------------------- */
/* Forward declarations                                             */
/*                                                                    */
/* The dirty-rectangle engine and the click tracer live further down  */
/* (next to the framebuffer blit), but the input code above already  */
/* needs them.                                                        */
/* ---------------------------------------------------------------- */
static void dirty_add(int x, int y, int w, int h);
static void gui_click_log(int x, int y);

/* ---------------------------------------------------------------- */
/* Kernel bridge : scan + connect                                   */
/* ---------------------------------------------------------------- */
static void wifi_scan_now(void)
{
    long n;

    s_net_count = 0;
    if (!s_wifi_on)
        return;

    n = serv(SYS_WIFI_SCAN, (long)(uintptr_t)s_nets,
             (long)sizeof(s_nets), 0);
    if (n > 0) {
        if (n > WIFI_MAX_NETS)
            n = WIFI_MAX_NETS;
        s_net_count = (int)n;
    }
    dirty_add(MENU_X - 2, MENU_Y - 2, MENU_W + 4, MENU_H + 4);
}

static void wifi_connect_now(const char* ssid)
{
    long r;
    int  i = 0;

    r = serv(SYS_WIFI_CONNECT, (long)(uintptr_t)ssid, 0, 0);
    if (r != 1)
        return;

    while (ssid && ssid[i] && i < 31) {
        s_conn_ssid[i] = ssid[i];
        i++;
    }
    s_conn_ssid[i] = '\0';

    s_conn_state     = 1;              /* "Connecting..." */
    s_conn_tsc0      = rdtsc();
    s_conn_frames    = 0;
    s_rescan_pending = 1;              /* refresh link state after the renew */
    dirty_add(MENU_X, MENU_Y + MENU_BTN_Y - 4, MENU_W, MENU_BTN_H + 8);
}

/* Renew the interface lease on demand: the kernel rotates the MAC and
 * re-resolves the gateway, then we pull the refreshed address back. */
static void dhcp_renew_now(void)
{
    long r;

    r = serv(SYS_DHCP_RENEW, 0, 0, 0);

    wifi_scan_now();                   /* the live IP / gateway again */
    s_rescan_pending = 0;

    s_renew_state = (r == 1) ? 2 : 3;  /* renewed / failed */
    s_renew_t0    = rdtsc();
    dirty_add(MENU_X, MENU_Y + MENU_BTN_Y - 4, MENU_W, MENU_BTN_H + 8);
}

/* ---------------------------------------------------------------- */
/* Top bar : brand on the left, Wi-Fi tray on the right             */
/* ---------------------------------------------------------------- */
static void draw_topbar(void)
{
    uint32_t icon_color;

    /* Translucent dark bar + hairline. */
    fill_rect_alpha(0, 0, (int)s_width, TOPBAR_H,
                    pack_rgb(0x0b, 0x0d, 0x12), 185u);
    fill_rect(0, TOPBAR_H - 1, (int)s_width, 1, pack_rgb(0x23, 0x26, 0x2f));

    /* Brand. */
    draw_text(16, 7, "MOP", pack_rgb(COL_TEXT));
    draw_text(48, 7, "OS", pack_rgb(COL_DIM));

    /* Hover: a soft glow behind the glyph. */
    if (s_icon_hover) {
        fill_rounded(WIFI_ICON_CX - 15, WIFI_ICON_CY - 15, 30, 30,
                     10, 10, 10, 10, pack_rgb(0xff, 0xff, 0xff), 32u);
        fill_rounded(WIFI_ICON_CX - 11, WIFI_ICON_CY - 11, 22, 22,
                     8, 8, 8, 8, pack_rgb(0xff, 0xff, 0xff), 26u);
    }

    if (!s_wifi_on)
        icon_color = pack_rgb(0x66, 0x6b, 0x76);
    else if (s_conn_state == 2)
        icon_color = pack_rgb(COL_OK);
    else if (s_icon_hover)
        icon_color = pack_rgb(COL_ACCENT);
    else
        icon_color = pack_rgb(COL_TEXT);

    draw_wifi_arcs(WIFI_ICON_CX, WIFI_ICON_CY, icon_color);

    /* Wi-Fi off: a red slash through the glyph. */
    if (!s_wifi_on) {
        int i;
        for (i = 0; i < 17; i++)
            bb_put(WIFI_ICON_CX - 8 + i, WIFI_ICON_CY - 6 + i / 2,
                   pack_rgb(0xef, 0x50, 0x50));
    }
}

/* ---------------------------------------------------------------- */
/* Drop-down menu                                                    */
/* ---------------------------------------------------------------- */
static void draw_wifi_menu(void)
{
    const int mx = MENU_X, my = MENU_Y;
    int i;

    /* Drop shadow (two stacked layers, like the window). */
    fill_rounded(mx + 6, my + 10, MENU_W, MENU_H,
                 MENU_RADIUS + 2, MENU_RADIUS + 2, MENU_RADIUS + 2, MENU_RADIUS + 2,
                 pack_rgb(0, 0, 0), 120u);
    fill_rounded(mx + 3, my + 5, MENU_W, MENU_H,
                 MENU_RADIUS + 1, MENU_RADIUS + 1, MENU_RADIUS + 1, MENU_RADIUS + 1,
                 pack_rgb(0, 0, 0), 70u);

    /* 1px border + dark grey body. */
    fill_rounded(mx - 1, my - 1, MENU_W + 2, MENU_H + 2,
                 MENU_RADIUS + 1, MENU_RADIUS + 1, MENU_RADIUS + 1, MENU_RADIUS + 1,
                 pack_rgb(0x3c, 0x40, 0x4b), 255u);
    fill_rounded(mx, my, MENU_W, MENU_H,
                 MENU_RADIUS, MENU_RADIUS, MENU_RADIUS, MENU_RADIUS,
                 pack_rgb(0x24, 0x26, 0x2e), 252u);

    /* Header. */
    draw_text(mx + 14, my + 6, "Wi-Fi", pack_rgb(COL_TEXT));
    draw_wifi_arcs(mx + MENU_W - 26, my + 15, pack_rgb(COL_DIM));
    fill_rect(mx + 1, my + MENU_HEAD_H - 1, MENU_W - 2, 1,
              pack_rgb(0x39, 0x3d, 0x46));

    /* Network list - the live e1000 link reported by the kernel. */
    if (!s_wifi_on) {
        draw_text_center(mx, my + 50, MENU_W, "Wi-Fi is Off",
                         pack_rgb(COL_DIM));
    } else if (s_net_count == 0) {
        draw_text_center(mx, my + 50, MENU_W, "No networks found",
                         pack_rgb(COL_DIM));
    } else {
        for (i = 0; i < s_net_count; i++) {
            int ry = my + MENU_ROW0_Y + i * MENU_ROW_H;
            int connected = (s_conn_state == 2 &&
                             str_eq(s_nets[i].ssid, s_conn_ssid));
            uint32_t name_color = connected ? pack_rgb(COL_OK)
                                            : pack_rgb(COL_TEXT);

            if (s_hover_row == i) {
                fill_rounded(mx + 6, ry - 2, MENU_W - 12, MENU_ROW_H,
                             7, 7, 7, 7, pack_rgb(0x3d, 0x42, 0x4d), 255u);
            }

            /* Status dot for the associated network. */
            if (connected)
                fill_circle(mx + 20, ry + 10, 3, pack_rgb(COL_OK), 255u);

            draw_text(mx + 34, ry + 4, s_nets[i].ssid, name_color);

            /* Signal bars + lock. */
            draw_signal_bars(mx + 196, ry + 4, s_nets[i].signal,
                             pack_rgb(COL_TEXT));
            if (s_nets[i].secured)
                draw_lock(mx + 222, ry + 3, pack_rgb(COL_DIM));
        }

        /* Live link details, straight from the kernel (real addresses). */
        if (s_nets[0].connected)
            draw_text(mx + 14, my + MENU_LINK_Y, "Status: Connected",
                      pack_rgb(COL_OK));
        else
            draw_text(mx + 14, my + MENU_LINK_Y, "Status: Disconnected",
                      pack_rgb(COL_DIM));
        draw_text(mx + 14, my + MENU_IP_Y, "IP:", pack_rgb(COL_DIM));
        draw_text(mx + 46, my + MENU_IP_Y, s_nets[0].ip,
                  pack_rgb(COL_TEXT));
        draw_text(mx + 14, my + MENU_GW_Y, "Gateway:", pack_rgb(COL_DIM));
        draw_text(mx + 88, my + MENU_GW_Y, s_nets[0].gateway,
                  pack_rgb(COL_TEXT));
    }

    /* Footer separator. */
    fill_rect(mx + 1, my + MENU_BTN_Y - 4, MENU_W - 2, 1,
              pack_rgb(0x39, 0x3d, 0x46));

    /* Footer: status line while busy, otherwise the two action buttons. */
    if (s_conn_state == 1) {
        int dots;
        draw_text_center(mx, my + MENU_BTN_Y + 2, MENU_W, "Connecting...",
                         pack_rgb(COL_ACCENT));
        /* bouncing dots, right after the label */
        dots = (int)(s_conn_frames / 8u) % 4;
        for (i = 0; i < dots; i++)
            fill_circle(mx + MENU_W / 2 + 53 + i * 7, my + MENU_BTN_Y + 10, 2,
                        pack_rgb(COL_ACCENT), 255u);
    } else if (s_conn_state == 2) {
        draw_text_center(mx, my + MENU_BTN_Y + 2, MENU_W, "Connected",
                         pack_rgb(COL_OK));
    } else if (s_renew_state == 1) {
        draw_text_center(mx, my + MENU_BTN_Y + 2, MENU_W, "Renewing...",
                         pack_rgb(COL_ACCENT));
    } else if (s_renew_state == 2) {
        draw_text_center(mx, my + MENU_BTN_Y + 2, MENU_W, "Lease renewed",
                         pack_rgb(COL_OK));
    } else if (s_renew_state == 3) {
        draw_text_center(mx, my + MENU_BTN_Y + 2, MENU_W, "Renew failed",
                         pack_rgb(0xef, 0x50, 0x50));
    } else {
        const char* label = s_wifi_on ? "Turn Wi-Fi Off" : "Turn Wi-Fi On";

        /* "Renew DHCP" - ask the kernel for a fresh lease. */
        if (s_hover_renew)
            fill_rounded(BTN_RENEW_X, my + MENU_BTN_Y, BTN_RENEW_W, MENU_BTN_H,
                         8, 8, 8, 8, pack_rgb(0x3b, 0x43, 0x53), 255u);
        else
            fill_rounded(BTN_RENEW_X, my + MENU_BTN_Y, BTN_RENEW_W, MENU_BTN_H,
                         8, 8, 8, 8, pack_rgb(0x2e, 0x31, 0x3a), 255u);
        draw_text_center(BTN_RENEW_X, my + MENU_BTN_Y + 2, BTN_RENEW_W,
                         "Renew DHCP", pack_rgb(COL_TEXT));

        /* Wi-Fi on/off. */
        if (s_hover_off)
            fill_rounded(BTN_OFF_X, my + MENU_BTN_Y, BTN_OFF_W, MENU_BTN_H,
                         8, 8, 8, 8, pack_rgb(0x3b, 0x43, 0x53), 255u);
        else
            fill_rounded(BTN_OFF_X, my + MENU_BTN_Y, BTN_OFF_W, MENU_BTN_H,
                         8, 8, 8, 8, pack_rgb(0x2e, 0x31, 0x3a), 255u);
        draw_text_center(BTN_OFF_X, my + MENU_BTN_Y + 2, BTN_OFF_W, label,
                         pack_rgb(COL_TEXT));
    }
}

/* ---------------------------------------------------------------- */
/* Dock + applications                                               */
/*                                                                    */
/* The Dock lives at the very bottom of the screen (y > 650) and holds */
/* three launchers.  Clicking one opens its window immediately; the   */
/* windows are draggable by their title bar and closable with the X.   */
/* ---------------------------------------------------------------- */
#define DOCK_H        66
#define DOCK_PAD       2
#define DOCK_Y        ((int)s_height - DOCK_H - DOCK_PAD)   /* 652 > 650 */
#define DOCK_ICON     44
#define DOCK_GAP      20

#define APP_CALC      0
#define APP_NOTES     1
#define APP_SYSTEM    2
#define APP_COUNT     3

typedef struct {
    int visible;
    int x, y, w, h;
} app_win_t;

static app_win_t s_app[APP_COUNT] = {
    { 0, 430, 120, 300, 360 },     /* Calculator */
    { 0, 760, 190, 420, 300 },     /* Notes     */
    { 0, 250, 260, 320, 220 },     /* System    */
};

static int s_hover_dock = -1;      /* the hovered Dock launcher */
static int s_hover_app_close = -1; /* the app whose X is hovered  */
static int s_hover_calc_key = -1;  /* the hovered calculator key */
static int s_drag_app = -1;        /* the app window being dragged */

static int dock_icon_x(int i)
{
    int total = APP_COUNT * DOCK_ICON + (APP_COUNT - 1) * DOCK_GAP;
    return ((int)s_width - total) / 2 + i * (DOCK_ICON + DOCK_GAP);
}

/* --- the application window frame ---------------------------------- */
static void draw_app_frame(int x, int y, int w, int h, const char* title,
                           int hot_close)
{
    fill_rounded(x + 8, y + 12, w, h, 14, 14, 14, 14, pack_rgb(0, 0, 0), 110u);
    fill_rounded(x + 4, y + 6, w, h, 13, 13, 13, 13, pack_rgb(0, 0, 0), 70u);
    fill_rounded(x, y, w, h, WIN_RADIUS, WIN_RADIUS, WIN_RADIUS, WIN_RADIUS,
                 pack_rgb(0x1e, 0x1e, 0x1e), 255u);
    fill_rounded(x, y, w, TITLE_H, WIN_RADIUS, WIN_RADIUS, 0, 0,
                 pack_rgb(0x2a, 0x2a, 0x2a), 255u);
    fill_rect(x + 1, y + TITLE_H, w - 2, 1, pack_rgb(0x44, 0x44, 0x44));
    draw_text(x + 14, y + 10, title, pack_rgb(COL_TEXT));

    /* the close button */
    {
        int cx = x + w - 20, cy = y + TITLE_H / 2;
        fill_circle(cx, cy, 8, hot_close ? pack_rgb(0xff, 0x5f, 0x56)
                                         : pack_rgb(0x4a, 0x4a, 0x4e), 255u);
        if (hot_close)
            draw_btn_icon(0, cx, cy, pack_rgb(0x1a, 0x1a, 0x1a));
    }
}

/* The click readout: the coordinates the GUI really used for the last
 * click - handy to verify the hit-testing against the pointer position. */
static void draw_click_readout(void)
{
    char buf[32];
    int  n = 0, t, v;
    int  i;

    if (!s_click_seen)
        return;

    buf[n++] = 'C';
    buf[n++] = 'l';
    buf[n++] = 'i';
    buf[n++] = 'c';
    buf[n++] = 'k';
    buf[n++] = ':';
    buf[n++] = ' ';
    v = s_click_x;
    if (v < 0) { buf[n++] = '-'; v = -v; }
    t = 0;
    do { buf[n + t] = (char)('0' + v % 10); v /= 10; t++; } while (v);
    for (i = 0; i < t; i++)
        buf[n + i] = buf[n + t - 1 - i];
    n += t;
    buf[n++] = ',';
    buf[n++] = ' ';
    v = s_click_y;
    if (v < 0) { buf[n++] = '-'; v = -v; }
    t = 0;
    do { buf[n + t] = (char)('0' + v % 10); v /= 10; t++; } while (v);
    for (i = 0; i < t; i++)
        buf[n + i] = buf[n + t - 1 - i];
    n += t;
    buf[n] = '\0';

    fill_rounded(10, DOCK_Y - 30, 150, 20, 6, 6, 6, 6,
                 pack_rgb(0x0d, 0x0f, 0x14), 200u);
    draw_text(16, DOCK_Y - 26, buf, pack_rgb(COL_DIM));
}

/* --- the launcher glyphs ------------------------------------------- */
static void draw_calc_glyph(int x, int y)
{
    int r, c;

    fill_rounded(x + 8, y + 7, 28, 9, 2, 2, 2, 2,
                 pack_rgb(0x7c, 0xc4, 0xff), 255u);
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++)
            fill_rect(x + 10 + c * 9, y + 21 + r * 7, 6, 4,
                      pack_rgb(0xe8, 0xea, 0xf0));
}

static void draw_notes_glyph(int x, int y)
{
    int i;

    fill_rounded(x + 10, y + 7, 24, 30, 3, 3, 3, 3,
                 pack_rgb(0xf2, 0xf4, 0xf8), 255u);
    for (i = 0; i < 3; i++)
        fill_rect(x + 14, y + 13 + i * 7, 16, 2, pack_rgb(0x8a, 0x90, 0x9e));
}

static void draw_system_glyph(int x, int y)
{
    fill_circle(x + 22, y + 22, 13, pack_rgb(0x7c, 0xc4, 0xff), 255u);
    fill_circle(x + 22, y + 22, 6, pack_rgb(0x1a, 0x1c, 0x24), 255u);
}

static void draw_dock(void)
{
    int i;
    int x0 = dock_icon_x(0) - 16;
    int x1 = dock_icon_x(APP_COUNT - 1) + DOCK_ICON + 16;
    int y0 = DOCK_Y - 6;
    int y1 = DOCK_Y + DOCK_ICON + 10;

    /* the glass panel */
    fill_rounded(x0, y0, x1 - x0, y1 - y0, 18, 18, 18, 18,
                 pack_rgb(0x16, 0x18, 0x20), 215u);
    fill_rect(x0 + 12, y0, x1 - x0 - 24, 1, pack_rgb(0x3a, 0x3e, 0x4a));

    for (i = 0; i < APP_COUNT; i++) {
        int ix = dock_icon_x(i);
        int iy = DOCK_Y;
        int hot = (s_hover_dock == i);

        fill_rounded(ix, iy, DOCK_ICON, DOCK_ICON, 12, 12, 12, 12,
                     hot ? pack_rgb(0x40, 0x49, 0x5e)
                         : pack_rgb(0x28, 0x2c, 0x38), 255u);
        if (i == APP_CALC)
            draw_calc_glyph(ix, iy);
        else if (i == APP_NOTES)
            draw_notes_glyph(ix, iy);
        else
            draw_system_glyph(ix, iy);

        /* the little "running" dot under a launched app */
        if (s_app[i].visible)
            fill_circle(ix + DOCK_ICON / 2, iy + DOCK_ICON + 6, 2,
                        pack_rgb(COL_ACCENT), 255u);
    }
}

/* --- the calculator ------------------------------------------------ */
static const char s_calc_keys[5][4] = {
    { 'C', 'B', '/', '*' },
    { '7', '8', '9', '-' },
    { '4', '5', '6', '+' },
    { '1', '2', '3', '=' },
    { '0', 'B', '=', ' ' },
};

static char s_calc_entry[24] = "0";
static char s_calc_acc[24]   = "0";
static char s_calc_op         = 0;
static int  s_calc_fresh      = 1;

static long calc_toi(const char* s)
{
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

static void calc_set(char* dst, long v)
{
    char tmp[24];
    int n = 0, i = 0;

    if (v < 0) { dst[i++] = '-'; v = -v; }
    do {
        tmp[n++] = (char)('0' + (int)(v % 10));
        v /= 10;
    } while (v);
    while (n)
        dst[i++] = tmp[--n];
    dst[i] = '\0';
}

static void calc_reset(void)
{
    s_calc_entry[0] = '0'; s_calc_entry[1] = '\0';
    s_calc_acc[0]   = '0'; s_calc_acc[1]   = '\0';
    s_calc_op       = 0;
    s_calc_fresh    = 1;
}

static void calc_apply_pending(void)
{
    long a = calc_toi(s_calc_acc);
    long b = calc_toi(s_calc_entry);
    long r = b;

    switch (s_calc_op) {
    case '+': r = a + b; break;
    case '-': r = a - b; break;
    case '*': r = a * b; break;
    case '/': r = b ? a / b : 0; break;
    default:  r = b; break;
    }
    calc_set(s_calc_acc, r);
    calc_set(s_calc_entry, r);
}

static void calc_key(char k)
{
    int n;

    if (k >= '0' && k <= '9') {
        if (s_calc_fresh) {
            s_calc_entry[0] = k;
            s_calc_entry[1] = '\0';
            s_calc_fresh = 0;
        } else {
            n = 0;
            while (s_calc_entry[n])
                n++;
            if (n < (int)sizeof(s_calc_entry) - 1) {
                s_calc_entry[n]     = k;
                s_calc_entry[n + 1] = '\0';
            }
        }
        return;
    }

    switch (k) {
    case '+': case '-': case '*': case '/':
        calc_apply_pending();
        s_calc_op    = k;
        s_calc_fresh = 1;
        break;
    case '=':
        calc_apply_pending();
        s_calc_op    = 0;
        s_calc_fresh = 1;
        break;
    case 'C':
        calc_reset();
        break;
    case 'B':
        if (s_calc_fresh) {
            s_calc_entry[0] = '0';
            s_calc_entry[1] = '\0';
        } else {
            n = 0;
            while (s_calc_entry[n])
                n++;
            if (n > 0)
                s_calc_entry[n - 1] = '\0';
            if (s_calc_entry[0] == '\0')
                s_calc_entry[0] = '0';
        }
        break;
    default:
        break;
    }
}

static void calc_button_geom(int wx, int wy, int idx, int* bx, int* by,
                              int* bw, int* bh)
{
    int col = idx % 4;
    int row = idx / 4;

    *bw = 62;
    *bh = 46;
    *bx = wx + 17 + col * 68;
    *by = wy + 96 + row * 52;
}

static void draw_calculator(void)
{
    app_win_t* w = &s_app[APP_CALC];
    int r, c;
    int dx = 0;

    draw_app_frame(w->x, w->y, w->w, w->h, "Calculator",
                   s_hover_app_close == APP_CALC);

    /* the display */
    fill_rounded(w->x + 16, w->y + 48, w->w - 32, 40, 8, 8, 8, 8,
                 pack_rgb(0x12, 0x14, 0x1a), 255u);
    {
        int len = 0;
        while (s_calc_entry[len])
            len++;
        dx = w->x + w->w - 32 - len * 8;
        if (dx < w->x + 24)
            dx = w->x + 24;
    }
    draw_text(dx, w->y + 60, s_calc_entry, pack_rgb(COL_ACCENT));

    /* the keypad */
    for (r = 0; r < 5; r++) {
        for (c = 0; c < 4; c++) {
            int idx = r * 4 + c;
            int bx, by, bw, bh;
            char key = s_calc_keys[r][c];

            calc_button_geom(w->x, w->y, idx, &bx, &by, &bw, &bh);
            if (key == ' ')
                continue;
            fill_rounded(bx, by, bw, bh, 8, 8, 8, 8,
                         (s_hover_calc_key == idx)
                             ? pack_rgb(0x46, 0x50, 0x66)
                             : pack_rgb(0x2c, 0x30, 0x3c), 255u);
            {
                char lbl[2];
                lbl[0] = key;
                lbl[1] = '\0';
                draw_text_center(bx, by + 15, bw, lbl, pack_rgb(COL_TEXT));
            }
        }
    }
}

/* --- the notes app -------------------------------------------------- */
static char s_notes[400];
static int  s_notes_len;

/* Set 1 scancode -> ASCII (US layout), only the printable range. */
static const char s_keymap[0x3A] = {
    0, 0,                                               /* 0x00 0x01     */
    '1','2','3','4','5','6','7','8','9','0','-','=', 0, /* 0x02..0x0E   */
    0,                                                 /* 0x0F         */
    'q','w','e','r','t','y','u','i','o','p','[',']','\n', /* 0x10..0x1C */
    0,                                                 /* 0x1D         */
    'a','s','d','f','g','h','j','k','l',';','\'','`', /* 0x1E..0x29   */
    0, 0,                                              /* 0x2A 0x2B    */
    '\\','z','x','c','v','b','n','m',',','.','/',    /* 0x2C..0x36   */
    0, 0,                                              /* 0x37 0x38    */
    ' '                                                /* 0x39         */
};

static void notes_type(char c)
{
    if (s_notes_len < (int)sizeof(s_notes) - 1) {
        s_notes[s_notes_len++] = c;
        s_notes[s_notes_len]   = '\0';
    }
}

static void draw_notes(void)
{
    app_win_t* w = &s_app[APP_NOTES];
    int y;

    draw_app_frame(w->x, w->y, w->w, w->h, "Notes",
                   s_hover_app_close == APP_NOTES);

    fill_rounded(w->x + 12, w->y + TITLE_H + 8, w->w - 24,
                 w->h - TITLE_H - 20, 6, 6, 6, 6,
                 pack_rgb(0x16, 0x18, 0x1e), 255u);

    /* the text, 16 pixels per line */
    y = w->y + TITLE_H + 14;
    {
        int i = 0;
        int col = 0;
        while (i < s_notes_len && y < w->y + w->h - 20) {
            if (s_notes[i] == '\n') {
                y += 16;
                col = 0;
                i++;
                continue;
            }
            if (col >= (w->w - 40) / 8) {
                y += 16;
                col = 0;
            }
            if (y >= w->y + w->h - 20)
                break;
            {
                char ch = s_notes[i];
                if (ch >= 32 && ch < 127) {
                    char lbl[2];
                    lbl[0] = ch;
                    lbl[1] = '\0';
                    draw_text(w->x + 16 + col * 8, y, lbl, pack_rgb(COL_TEXT));
                }
            }
            col++;
            i++;
        }
        /* the caret */
        fill_rect(w->x + 16 + col * 8, y + 1, 2, 14, pack_rgb(COL_ACCENT));
    }
}

/* --- the system info app -------------------------------------------- */
static void draw_system(void)
{
    app_win_t* w = &s_app[APP_SYSTEM];
    char line[64];
    int y = w->y + TITLE_H + 14;

    draw_app_frame(w->x, w->y, w->w, w->h, "System",
                   s_hover_app_close == APP_SYSTEM);

    fill_rounded(w->x + 12, w->y + TITLE_H + 8, w->w - 24,
                 w->h - TITLE_H - 20, 6, 6, 6, 6,
                 pack_rgb(0x16, 0x18, 0x1e), 255u);

    draw_text(w->x + 22, y, "MOP OS", pack_rgb(COL_TEXT));
    y += 24;

    {
        unsigned n = (unsigned)s_width;
        unsigned m = (unsigned)s_height;
        int i = 0;
        line[i++] = (char)('0' + (n / 1000) % 10);
        line[i++] = (char)('0' + (n / 100) % 10);
        line[i++] = (char)('0' + (n / 10) % 10);
        line[i++] = 'x';
        line[i++] = (char)('0' + (m / 100) % 10);
        line[i++] = (char)('0' + (m / 10) % 10);
        line[i++] = '\0';
    }
    draw_text(w->x + 22, y, line, pack_rgb(COL_DIM));
    y += 20;

    if (s_net_count > 0) {
        draw_text(w->x + 22, y, "IP:", pack_rgb(COL_DIM));
        draw_text(w->x + 50, y, s_nets[0].ip, pack_rgb(COL_TEXT));
        y += 18;
        draw_text(w->x + 22, y, "GW:", pack_rgb(COL_DIM));
        draw_text(w->x + 50, y, s_nets[0].gateway, pack_rgb(COL_TEXT));
        y += 18;
    }
    {
        uint64_t up = rdtsc() / (s_tsc_hz ? s_tsc_hz : 1ull);
        int i = 0;
        line[i++] = (char)('0' + (int)((up / 60) % 10));
        line[i++] = 'm';
        line[i++] = (char)('0' + (int)(up % 10));
        line[i++] = 's';
        line[i++] = '\0';
        draw_text(w->x + 22, y, line, pack_rgb(COL_DIM));
    }
}

/* --- the application windows ---------------------------------------- */
static void draw_app_windows(void)
{
    int i;

    for (i = 0; i < APP_COUNT; i++) {
        if (!s_app[i].visible)
            continue;
        if (i == APP_CALC)
            draw_calculator();
        else if (i == APP_NOTES)
            draw_notes();
        else
            draw_system();
    }
}

static void update_hover(int mx, int my)
{
    int i;

    s_icon_hover  = pt_in_circle(mx, my, WIFI_ICON_CX, WIFI_ICON_CY, WIFI_HIT_R);
    s_hover_row   = -1;
    s_hover_off   = 0;
    s_hover_renew = 0;

    /* A hover change repaints its own box only. */
    if (s_icon_hover != s_icon_hover_prev) {
        s_icon_hover_prev = s_icon_hover;
        dirty_add(WIFI_ICON_CX - 20, WIFI_ICON_CY - 20, 40, 40);
    }
    if (s_hover_row_prev >= 0 && s_hover_row != s_hover_row_prev)
        dirty_add(MENU_X + 6,
                  MENU_Y + MENU_ROW0_Y + s_hover_row_prev * MENU_ROW_H - 2,
                  MENU_W - 12, MENU_ROW_H);
    s_hover_row_prev = s_hover_row;
    s_hover_dock  = -1;
    s_hover_app_close = -1;
    s_hover_calc_key  = -1;

    /* The Dock launchers. */
    for (i = 0; i < APP_COUNT; i++) {
        int ix = dock_icon_x(i);
        if (mx >= ix && mx < ix + DOCK_ICON &&
            my >= DOCK_Y && my < DOCK_Y + DOCK_ICON) {
            s_hover_dock = i;
            dirty_add(ix - 4, DOCK_Y - 4, DOCK_ICON + 8, DOCK_ICON + 12);
        }
    }

    /* The application windows: the X button and the calculator keys. */
    for (i = 0; i < APP_COUNT; i++) {
        app_win_t* w = &s_app[i];

        if (!w->visible)
            continue;

        if (mx >= w->x + w->w - 28 && mx < w->x + w->w - 12 &&
            my >= w->y + 8 && my < w->y + TITLE_H - 8) {
            s_hover_app_close = i;
            dirty_add(w->x + w->w - 30, w->y + 6, 24, TITLE_H - 8);
        }

        if (i == APP_CALC) {
            int idx;
            for (idx = 0; idx < 20; idx++) {
                int bx, by, bw, bh;
                calc_button_geom(w->x, w->y, idx, &bx, &by, &bw, &bh);
                if (mx < bx || mx >= bx + bw || my < by || my >= by + bh)
                    continue;
                if (s_calc_keys[idx / 4][idx % 4] != ' ') {
                    s_hover_calc_key = idx;
                    dirty_add(bx - 2, by - 2, bw + 4, bh + 4);
                }
                break;
            }
        }
    }

    if (!s_menu_open)
        return;

    if (s_wifi_on) {
        int i;
        for (i = 0; i < s_net_count; i++) {
            int ry = MENU_Y + MENU_ROW0_Y + i * MENU_ROW_H;
            if (pt_in_rect(mx, my, MENU_X + 6, ry - 2, MENU_W - 12, MENU_ROW_H)) {
                s_hover_row = i;
                return;
            }
        }
    }

    /* The two footer buttons (only while no other status owns the slot). */
    if (s_conn_state == 0 && s_renew_state == 0) {
        if (pt_in_rect(mx, my, BTN_RENEW_X, MENU_Y + MENU_BTN_Y, BTN_RENEW_W,
                       MENU_BTN_H))
            s_hover_renew = 1;
        else if (pt_in_rect(mx, my, BTN_OFF_X, MENU_Y + MENU_BTN_Y, BTN_OFF_W,
                            MENU_BTN_H))
            s_hover_off = 1;
    }
}

static void on_click(int x, int y)
{
    int i;

    gui_click_log(x, y);

    /* 0) The Dock launchers: clicking one opens its window right away.
     *    The Dock owns the bottom of the screen (y > 650). */
    for (i = 0; i < APP_COUNT; i++) {
        int ix = dock_icon_x(i);
        if (x >= ix && x < ix + DOCK_ICON &&
            y >= DOCK_Y && y < DOCK_Y + DOCK_ICON) {
            s_app[i].visible = 1;
            dirty_add(ix - 4, DOCK_Y - 4, DOCK_ICON + 8, DOCK_ICON + 12);
            return;
        }
    }

    /* 1) The tray icon toggles the menu; opening it refreshes the scan. */
    if (pt_in_circle(x, y, WIFI_ICON_CX, WIFI_ICON_CY, WIFI_HIT_R)) {
        s_menu_open = !s_menu_open;
        if (s_menu_open)
            wifi_scan_now();
        dirty_add(MENU_X - 2, MENU_Y - 2, MENU_W + 4, MENU_H + 4);
        dirty_add(WIFI_ICON_CX - 20, WIFI_ICON_CY - 20, 40, 40);
        return;
    }

    /* 2) The application windows: the close button and the calculator keys. */
    for (i = 0; i < APP_COUNT; i++) {
        app_win_t* w = &s_app[i];

        if (!w->visible)
            continue;

        /* the X button */
        if (x >= w->x + w->w - 28 && x < w->x + w->w - 12 &&
            y >= w->y + 8 && y < w->y + TITLE_H - 8) {
            w->visible = 0;
            dirty_add(w->x, w->y, w->w, w->h);
            return;
        }

        /* the calculator keypad */
        if (i == APP_CALC) {
            int idx;
            for (idx = 0; idx < 20; idx++) {
                int bx, by, bw, bh;
                char key;
                calc_button_geom(w->x, w->y, idx, &bx, &by, &bw, &bh);
                if (x < bx || x >= bx + bw || y < by || y >= by + bh)
                    continue;
                key = s_calc_keys[idx / 4][idx % 4];
                if (key != ' ') {
                    calc_key(key);
                    dirty_add(w->x, w->y, w->w, w->h);
                }
                return;
            }
        }
    }

    if (!s_menu_open)
        return;

    /* 2) A network row starts the association. */
    if (s_wifi_on) {
        for (i = 0; i < s_net_count; i++) {
            int ry = MENU_Y + MENU_ROW0_Y + i * MENU_ROW_H;
            if (pt_in_rect(x, y, MENU_X + 6, ry - 2, MENU_W - 12, MENU_ROW_H)) {
                wifi_connect_now(s_nets[i].ssid);
                return;
            }
        }
    }

    /* 3) "Renew DHCP" - ask the kernel for a fresh lease. */
    if (s_conn_state == 0 && s_renew_state == 0 &&
        pt_in_rect(x, y, BTN_RENEW_X, MENU_Y + MENU_BTN_Y, BTN_RENEW_W,
                   MENU_BTN_H)) {
        s_renew_pending = 1;          /* executed on the next frame */
        return;
    }

    /* 4) The on/off button. */
    if (s_conn_state == 0 && s_renew_state == 0 &&
        pt_in_rect(x, y, BTN_OFF_X, MENU_Y + MENU_BTN_Y, BTN_OFF_W,
                   MENU_BTN_H)) {
        s_wifi_on = !s_wifi_on;
        if (s_wifi_on)
            wifi_scan_now();
        else
            s_conn_state = 0;
        dirty_add(MENU_X - 2, MENU_Y - 2, MENU_W + 4, MENU_H + 4);
        return;
    }

    /* 5) Inside the menu but on nothing -> keep it open. */
    if (pt_in_rect(x, y, MENU_X, MENU_Y, MENU_W, MENU_H))
        return;

    /* 6) Anywhere else on the desktop -> close the menu. */
    if (s_menu_open)
        dirty_add(MENU_X - 2, MENU_Y - 2, MENU_W + 4, MENU_H + 4);
    s_menu_open = 0;
}

/* Trace every click on the serial line: "[GUI] Click at X, Y".
 * SYS_WRITE reaches COM1, but the kernel also echoes it into the framebuffer
 * console - so the whole screen is repainted right afterwards to wipe that
 * echo away (a click is rare, a full repaint is affordable). */
static void gui_click_log(int x, int y)
{
    char buf[48];
    char tmp[12];
    int  n = 0, t, v;
    const char* p = "[GUI] Click at ";

    while (*p)
        buf[n++] = *p++;

    v = x;
    if (v < 0) { buf[n++] = '-'; v = -v; }
    t = 0;
    do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (t) buf[n++] = tmp[--t];

    buf[n++] = ',';
    buf[n++] = ' ';

    v = y;
    if (v < 0) { buf[n++] = '-'; v = -v; }
    t = 0;
    do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (t) buf[n++] = tmp[--t];

    buf[n++] = '\r';
    buf[n++] = '\n';

    (void)serv(SYS_WRITE, 1, (long)(uintptr_t)buf, n);

    /* The kernel echoed the line into the framebuffer console: repaint the
     * screen so the desktop stays clean. */
    dirty_add(0, 0, (int)s_width, (int)s_height);

    s_click_x = x;
    s_click_y = y;
    s_click_seen = 1;
}

/* A single physical click can be reported twice (once by the event queue,
 * once by the polled button state) - swallow the duplicate. */
static void request_click(int x, int y)
{
    if (s_frame_no - s_last_click_frame <= 1 &&
        (x - s_last_click_x) < 8 && (x - s_last_click_x) > -8 &&
        (y - s_last_click_y) < 8 && (y - s_last_click_y) > -8)
        return;

    s_last_click_x     = x;
    s_last_click_y     = y;
    s_last_click_frame = s_frame_no;
    s_wifi_click_ate   = 1;
    on_click(x, y);
}

/* ---------------------------------------------------------------- */
/* Dirty rectangles                                                  */
/*                                                                    */
/* The desktop is a stack of layers: wallpaper, desktop window, app   */
/* windows, Dock, tray menu, pointer.  Only the boxes that actually   */
/* changed are re-rendered into the back buffer (the clip rectangle   */
/* cuts the drawing to that box) and then blitted to the framebuffer. */
/* The wallpaper is painted once at start-up and never again.         */
/* ---------------------------------------------------------------- */
#define MAX_DIRTY 32

typedef struct { int x, y, w, h; } dirty_rect_t;

static dirty_rect_t s_dirty[MAX_DIRTY];
static int           s_dirty_count;
static int           s_dirty_full;
static int           s_need_full_paint = 1;   /* the first frame paints it all */

static void dirty_reset(void)
{
    s_dirty_count = 0;
    s_dirty_full  = 0;
}

static void dirty_add(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)s_width)  w = (int)s_width - x;
    if (y + h > (int)s_height) h = (int)s_height - y;
    if (w <= 0 || h <= 0)
        return;

    if (s_dirty_count >= MAX_DIRTY) {
        s_dirty_full = 1;        /* too many boxes: repaint everything */
        return;
    }
    s_dirty[s_dirty_count].x = x;
    s_dirty[s_dirty_count].y = y;
    s_dirty[s_dirty_count].w = w;
    s_dirty[s_dirty_count].h = h;
    s_dirty_count++;
}

/* The scene below the pointer, in Z-order. */
static void render_scene(void)
{
    draw_wallpaper_cached();
    draw_window();               /* the desktop window */
    draw_app_windows();          /* Calculator / Notes / System */
    draw_dock();
    draw_topbar();               /* the tray bar */
    draw_click_readout();
    if (s_menu_open)
        draw_wifi_menu();        /* the tray menu floats above everything */
}

/* Re-render one box of the scene into the back buffer. */
static void render_region(int x, int y, int w, int h)
{
    clip_set(x, y, w, h);
    if (!clip_empty())
        render_scene();
    clip_reset();
}

/* Copy one box from the back buffer to the framebuffer (one memcpy per
 * row) - the pixels outside the box are never touched. */
static void blit_region(int x, int y, int w, int h)
{
    volatile uint32_t* dst = (volatile uint32_t*)s_fb;
    const uint32_t* src = s_backbuf;
    int yy, xx;

    if (w <= 0 || h <= 0)
        return;

    if (s_bpe == 4u && s_pitch == s_width * 4u &&
        ((uintptr_t)s_fb & 3u) == 0u) {
        /* Fast path: 32-bit pixels, tight rows - a plain word copy. */
        for (yy = y; yy < y + h; yy++) {
            volatile uint32_t* drow = dst + (uint32_t)yy * s_width;
            const uint32_t* srow = src + (uint32_t)yy * s_width;
            for (xx = x; xx < x + w; xx++)
                drow[xx] = srow[xx];
        }
        return;
    }
    /* Generic path: byte-wise, honouring the real pitch. */
    for (yy = y; yy < y + h; yy++) {
        volatile uint8_t* drow = (volatile uint8_t*)s_fb +
                                 (size_t)yy * s_pitch;
        const uint8_t* srow = (const uint8_t*)src +
                              (size_t)yy * s_width * 4u;
        for (xx = x; xx < x + w; xx++) {
            drow[xx * 4u + 0u] = srow[xx * 4u + 0u];
            drow[xx * 4u + 1u] = srow[xx * 4u + 1u];
            drow[xx * 4u + 2u] = srow[xx * 4u + 2u];
            drow[xx * 4u + 3u] = srow[xx * 4u + 3u];
        }
    }
}

/* ---------------------------------------------------------------- */
/* main                                                              */
/* ---------------------------------------------------------------- */
static const char s_msg_map_fail[] =
    "gui.elf: SYS_MAP_FRAMEBUFFER failed; exiting.\n";
static const char s_msg_mode_fail[] =
    "gui.elf: unexpected GOP mode (need 1280x720 @ 32bpp, pitch 5120); exiting.\n";

void main(void)
{
    fb_info_t info;
    event_t   ev;
    mouse_state_t ms;

    /* 1) Map the GOP framebuffer into our address space. */
    long fb_va = serv(SYS_MAP_FRAMEBUFFER, (long)(uintptr_t)&info, 0, 0);
    if (fb_va <= 0) {
        dbg_msg(s_msg_map_fail, sizeof(s_msg_map_fail) - 1u);
        (void)serv(SYS_EXIT, 1, 0, 0);
        for (;;) __asm__ volatile ("hlt");
    }

    /* 2) Fixed mode contract: 1280x720 @ 32 bpp, Pitch = 5120. */
    if (info.width != SCREEN_W || info.height != SCREEN_H ||
        info.pitch != SCREEN_PITCH || info.bpp != 32 ||
        info.bytes_per_pixel != 4) {
        dbg_msg(s_msg_mode_fail, sizeof(s_msg_mode_fail) - 1u);
        (void)serv(SYS_EXIT, 2, 0, 0);
        for (;;) __asm__ volatile ("hlt");
    }

    s_fb         = (volatile uint8_t*)(uintptr_t)fb_va;
    s_width      = info.width;
    s_height     = info.height;
    s_pitch      = info.pitch;
    s_bpe        = info.bytes_per_pixel;
    s_red_pos    = info.red_pos;   s_red_size   = info.red_size;
    s_green_pos  = info.green_pos; s_green_size = info.green_size;
    s_blue_pos   = info.blue_pos;  s_blue_size  = info.blue_size;

    /* Control-button brand colors (computed now that pixel format is known). */
    btn_color[0] = pack_rgb(0xff, 0x5f, 0x56); /* close  - red   #FF5F56  */
    btn_rim [0]  = pack_rgb(0x9d, 0x3a, 0x34);
    btn_color[1] = pack_rgb(0xff, 0xbd, 0x2e); /* minimize - yellow #FFBD2E */
    btn_rim [1]  = pack_rgb(0x9d, 0x74, 0x1b);
    btn_color[2] = pack_rgb(0x27, 0xc9, 0x3f); /* maximize - green #27C93F */
    btn_rim [2]  = pack_rgb(0x14, 0x78, 0x22);

    /* Start the window centered on screen. */
    s_win_x = ((int)s_width - WIN_W) / 2;
    s_win_y = ((int)s_height - WIN_H) / 2;

    /* 3) Take exclusive input (keyboard goes to the event queue). */
    (void)serv(SYS_SET_GUI_MODE, 1, 0, 0);

    /* Calibrate the TSC rate - it drives the 2-second "Connecting..." phase. */
    s_tsc_hz        = detect_tsc_hz();
    s_connect_ticks = s_tsc_hz * 2ull;

    /* The wallpaper gradients are computed exactly once, here. */
    bake_wallpaper();

    /* The very first frame paints the whole screen; after that only the
     * boxes that change are touched. */
    s_need_full_paint = 1;

    /* 4) Main loop - dirty rectangles.  Every frame starts with an empty
     *    dirty list; the input code marks the boxes that changed, only
     *    those are re-rendered into the back buffer and blitted to the
     *    screen.  The wallpaper is painted once at start-up and the
     *    pointer only repaints the two boxes around itself, so moving the
     *    mouse costs a couple of hundred pixels instead of 921600. */
    for (;;) {
        s_frame_no++;
        s_wifi_click_ate = 0;
        dirty_reset();

        while (serv(SYS_GET_EVENT, (long)(uintptr_t)&ev, 0, 0) == 0) {
            if (ev.type == EV_QUIT)
                goto quit;
            if (ev.type == EV_MOUSE_BTN) {
                /* The payload holds the button state AFTER the change, so a
                 * rising edge on bit 0 is a fresh left click.  Catching it
                 * here means a quick click is never lost between frames. */
                uint8_t prev = s_event_buttons;
                s_event_buttons = ev.data.mouse.buttons;
                if ((s_event_buttons & BTN_LEFT) && !(prev & BTN_LEFT))
                    request_click(s_cur_x, s_cur_y);
            }
            if (ev.type == EV_KEY_PRESS) {
                if (ev.data.key.scancode == SCAN_ESC)
                    goto quit;
                if (ev.data.key.scancode == SCAN_D) {
                    /* Fault-injection hook for crash-recovery testing:
                     * deliberate ring-3 #PF on a bad address. */
                    volatile uint32_t* bad = (volatile uint32_t*)0xDEADBEEFULL;
                    *bad = 0x41414141u;
                }
                /* The Notes app takes the printable keys. */
                if (s_app[APP_NOTES].visible &&
                    ev.data.key.scancode < sizeof(s_keymap)) {
                    char c = s_keymap[ev.data.key.scancode];
                    if (c >= 32 && c < 127) {
                        notes_type(c);
                        dirty_add(s_app[APP_NOTES].x, s_app[APP_NOTES].y,
                                  s_app[APP_NOTES].w, s_app[APP_NOTES].h);
                    }
                }
            }
        }

        (void)serv(SYS_GET_MOUSE_STATE, (long)(uintptr_t)&ms, 0, 0);

        /* Accelerate the pointer: the kernel reports 1:1 PS/2 deltas and
         * they are multiplied here.  5x (CURSOR_GAIN) crosses the
         * 1280x720 desktop in two swipes - 2.5x felt sluggish because every
         * frame also repainted the whole screen. */
        if (!s_cursor_seeded) {
            s_cur_x = ms.x;
            s_cur_y = ms.y;
            s_raw_prev_x = ms.x;
            s_raw_prev_y = ms.y;
            s_cursor_seeded = 1;
        } else {
            int dx = ms.x - s_raw_prev_x;
            int dy = ms.y - s_raw_prev_y;
            s_raw_prev_x = ms.x;
            s_raw_prev_y = ms.y;
            dx = dx * CURSOR_GAIN;
            dy = dy * CURSOR_GAIN;
            s_cur_x += dx;
            s_cur_y += dy;
        }

        /* Clamp into the screen so the arrow is always fully on-screen. */
        if (s_cur_x < 0) s_cur_x = 0;
        if (s_cur_y < 0) s_cur_y = 0;
        if ((uint32_t)s_cur_x >= s_width)  s_cur_x = (int32_t)s_width - 1;
        if ((uint32_t)s_cur_y >= s_height) s_cur_y = (int32_t)s_height - 1;

        /* The pointer moved: only the box it leaves and the box it enters
         * have to be repainted - the rest of the screen is untouched. */
        if (s_cur_x != s_cur_drawn_x || s_cur_y != s_cur_drawn_y) {
            if (s_cur_drawn_x >= 0)
                dirty_add(s_cur_drawn_x - 2, s_cur_drawn_y - 2,
                          CURSOR_BOX_W, CURSOR_BOX_H);
            dirty_add(s_cur_x - 2, s_cur_y - 2, CURSOR_BOX_W, CURSOR_BOX_H);
            s_cur_drawn_x = s_cur_x;
            s_cur_drawn_y = s_cur_y;
        }

        {
            const int cx = s_cur_x;
            const int cy = s_cur_y;

        /* ---------- Window control & input logic ---------- */
        {
            int  left  = ms.buttons & BTN_LEFT;
            int  left_press  = left  && !(s_prev_buttons & BTN_LEFT);
            int  left_release = !left && (s_prev_buttons & BTN_LEFT);
            int  i;

            /* Which control button (if any) is under the cursor? */
            s_hovered_btn = -1;
            if (s_win_visible) {
                for (i = 0; i < 3; i++) {
                    int bx = s_win_x + 22 + i * 22;
                    int by = s_win_y + TITLE_H / 2;
                    int dx = cx - bx, dy = cy - by;
                    if (dx * dx + dy * dy <= BTN_RAD_HIT * BTN_RAD_HIT) {
                        s_hovered_btn = i;
                        break;
                    }
                }
            }

            /* Button clicks take priority over dragging. */
            if (s_win_visible && left_press && s_hovered_btn >= 0) {
                if (s_hovered_btn == 0) {
                    /* Close -> return to shell. */
                    (void)serv(SYS_SET_GUI_MODE, 0, 0, 0);
                    (void)serv(SYS_EXIT, 0, 0, 0);
                    for (;;) __asm__ volatile ("hlt");
                } else if (s_hovered_btn == 1) {
                    /* Minimize -> hide the window (repaint its box). */
                    dirty_add(s_win_x, s_win_y, s_win_w, s_win_h);
                    s_win_visible = 0;
                } else {
                    /* Maximize <-> restore normal size.  The window fills the
                     * screen BELOW the top bar, so the Wi-Fi tray (and the
                     * traffic lights) always stay reachable. */
                    if (!s_maximized) {
                        s_normal_x = s_win_x;  s_normal_y  = s_win_y;
                        s_normal_w = s_win_w;  s_normal_h = s_win_h;
                        s_win_x = 0; s_win_y = TOPBAR_H;
                        s_win_w = (int)s_width;
                        s_win_h = (int)s_height - TOPBAR_H;
                        s_maximized = 1;
                    } else {
                        s_win_x = s_normal_x; s_win_y = s_normal_y;
                        s_win_w = s_normal_w; s_win_h = s_normal_h;
                        s_maximized = 0;
                    }
                    /* the window changed size: repaint the screen */
                    dirty_add(0, 0, (int)s_width, (int)s_height);
                }
            }

            /* The Wi-Fi tray owns the top bar: while its menu is open, or
             * when the click landed on the tray icon, the desktop must not
             * also start a window drag. */
            if (left_press && !s_wifi_click_ate &&
                (s_menu_open ||
                 pt_in_circle(cx, cy, WIFI_ICON_CX, WIFI_ICON_CY, WIFI_HIT_R)))
                request_click(cx, cy);

            /* Application windows: dragging by the title bar. */
            if (left_press && !s_wifi_click_ate && s_drag_app < 0) {
                for (i = 0; i < APP_COUNT; i++) {
                    app_win_t* w = &s_app[i];
                    if (!w->visible)
                        continue;
                    /* the X button wins over the title bar */
                    if (cx >= w->x + w->w - 28 && cx < w->x + w->w - 12 &&
                        cy >= w->y + 8 && cy < w->y + TITLE_H - 8)
                        continue;
                    if (cx >= w->x && cx < w->x + w->w &&
                        cy >= w->y && cy < w->y + TITLE_H) {
                        s_drag_app = i;
                        s_drag_ox = cx - w->x;
                        s_drag_oy = cy - w->y;
                        break;
                    }
                }
            }
            if (s_drag_app >= 0 && left) {
                app_win_t* w = &s_app[s_drag_app];
                int nx = cx - s_drag_ox;
                int ny = cy - s_drag_oy;

                if (nx < 0) nx = 0;
                if (ny < TOPBAR_H) ny = TOPBAR_H;
                if (nx + w->w > (int)s_width)  nx = (int)s_width - w->w;
                if (ny + w->h > (int)s_height) ny = (int)s_height - w->h;
                if (nx != w->x || ny != w->y) {
                    /* the old box and the new box have to be repainted */
                    dirty_add(w->x, w->y, w->w, w->h);
                    w->x = nx;
                    w->y = ny;
                    dirty_add(w->x, w->y, w->w, w->h);
                }
            }
            if (left_release)
                s_drag_app = -1;

            /* Window dragging: left press on the title bar, not on a button. */
            if (s_win_visible && !s_maximized && left_press &&
                s_hovered_btn < 0 && !s_wifi_click_ate && s_drag_app < 0) {
                int in_title = (cx >= s_win_x && cx < s_win_x + s_win_w &&
                                cy >= s_win_y && cy < s_win_y + TITLE_H);
                if (in_title) {
                    s_dragging = 1;
                    s_drag_ox = cx - s_win_x;
                    s_drag_oy = cy - s_win_y;
                }
            }
            if (s_dragging && left) {
                int nx = cx - s_drag_ox;
                int ny = cy - s_drag_oy;

                /* Keep the window fully on-screen (and below the top bar). */
                if (nx < 0)                        nx = 0;
                if (ny < TOPBAR_H)                 ny = TOPBAR_H;
                if (nx + s_win_w > (int)s_width)   nx = (int)s_width - s_win_w;
                if (ny + s_win_h > (int)s_height)  ny = (int)s_height - s_win_h;

                if (nx != s_win_x || ny != s_win_y) {
                    /* the box the window leaves and the one it enters */
                    dirty_add(s_win_x, s_win_y, s_win_w, s_win_h);
                    s_win_x = nx;
                    s_win_y = ny;
                    dirty_add(s_win_x, s_win_y, s_win_w, s_win_h);
                }
            }
            if (left_release)
                s_dragging = 0;

            s_prev_buttons = ms.buttons;
        }

        /* ---------- Wi-Fi tray : hover + connection timer ---------- */
        update_hover(cx, cy);

        /* Lease renewal: the click arms it, the next frame shows
         * "Renewing...", the frame after that performs the syscall. */
        if (s_renew_pending) {
            s_renew_pending = 0;
            s_renew_state   = 1;      /* "Renewing..." */
        } else if (s_renew_state == 1) {
            dhcp_renew_now();
        } else if (s_renew_state == 2 || s_renew_state == 3) {
            /* Keep the result on screen for three seconds, then back to
             * the buttons. */
            if (rdtsc() - s_renew_t0 >= s_tsc_hz * 3ull)
                s_renew_state = 0;
        }

        if (s_conn_state == 1) {
            s_conn_frames++;
            /* Two seconds of TSC ticks, or a frame-count safety net in case
             * the TSC rate could not be determined. */
            if (rdtsc() - s_conn_tsc0 >= s_connect_ticks ||
                s_conn_frames >= 120u) {
                s_conn_state = 2;              /* "Connected" */
                if (s_rescan_pending) {
                    s_rescan_pending = 0;
                    wifi_scan_now();   /* pull the renewed link state */
                }
            }
        }

        /* ---------- render: only the boxes that changed ---------- */
        if (s_dirty_full || s_need_full_paint) {
            dirty_reset();
            dirty_add(0, 0, (int)s_width, (int)s_height);
            s_need_full_paint = 0;
        }
        if (s_dirty_count) {
            int i;

            /* 1) re-render the scene inside each dirty box */
            for (i = 0; i < s_dirty_count; i++)
                render_region(s_dirty[i].x, s_dirty[i].y,
                              s_dirty[i].w, s_dirty[i].h);

            /* 2) the pointer sits on top of every layer */
            draw_arrow(cx, cy);

            /* 3) copy just those boxes to the framebuffer */
            for (i = 0; i < s_dirty_count; i++)
                blit_region(s_dirty[i].x, s_dirty[i].y,
                            s_dirty[i].w, s_dirty[i].h);
        }
        }

        /* Yield the core: PS/2 IRQs feed the mouse, PIT preempts us. */
        for (volatile unsigned i = 0; i < 1500u; i++)
            __asm__ volatile ("pause");
    }

quit:
    (void)serv(SYS_SET_GUI_MODE, 0, 0, 0);
    (void)serv(SYS_EXIT, 0, 0, 0);
    for (;;) __asm__ volatile ("hlt");
}
