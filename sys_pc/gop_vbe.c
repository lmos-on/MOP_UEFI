#include "gop_vbe.h"
#include "vmm.h"
#include "kprintf.h"
#include <stdint.h>
#include <stddef.h>

#define PAGE_MASK 0xFFFu
#define FRAMEBUFFER_PAGE_FLAGS \
    (PAGE_WRITABLE | PAGE_WRITE_THROUGH | PAGE_CACHE_DISABLE)
#define FRAMEBUFFER_BOOT_INFO ((volatile uint8_t*)(uintptr_t)GOP_BOOT_INFO_ADDR)

static unsigned char s_alpha = GOP_ALPHA_DEFAULT;
static gop_framebuffer_t s_fb;

static uint32_t gop_scale_channel(uint8_t value, uint8_t bits)
{
    uint32_t max_value;

    if (bits == 8u)
        return value;
    if (bits == 0u || bits > 8u)
        return 0u;
    max_value = (1u << bits) - 1u;
    return ((uint32_t)value * max_value + 127u) / 255u;
}

static uint32_t gop_encode_color(uint32_t argb)
{
    uint32_t r = (argb >> 16) & 0xFFu;
    uint32_t g = (argb >> 8) & 0xFFu;
    uint32_t b = argb & 0xFFu;

    return (gop_scale_channel((uint8_t)r, s_fb.red_size) << s_fb.red_position) |
           (gop_scale_channel((uint8_t)g, s_fb.green_size) << s_fb.green_position) |
           (gop_scale_channel((uint8_t)b, s_fb.blue_size) << s_fb.blue_position);
}

static volatile uint8_t* gop_pixel_address(int x, int y)
{
    return (volatile uint8_t*)s_fb.base +
           (size_t)y * s_fb.pitch + (size_t)x * s_fb.bytes_per_pixel;
}

static uint32_t gop_blend_argb(uint32_t dst, uint32_t src, uint8_t alpha)
{
    uint8_t a = alpha ? alpha : 0x80u;
    uint8_t inv = (uint8_t)(255u - a);
    uint8_t dr = (uint8_t)((dst >> 16) & 0xFFu);
    uint8_t dg = (uint8_t)((dst >> 8) & 0xFFu);
    uint8_t db = (uint8_t)(dst & 0xFFu);
    uint8_t sr = (uint8_t)((src >> 16) & 0xFFu);
    uint8_t sg = (uint8_t)((src >> 8) & 0xFFu);
    uint8_t sb = (uint8_t)(src & 0xFFu);
    uint8_t br = (uint8_t)(((sr * a) + (dr * inv)) / 255u);
    uint8_t bg = (uint8_t)(((sg * a) + (dg * inv)) / 255u);
    uint8_t bb = (uint8_t)(((sb * a) + (db * inv)) / 255u);

    return ((uint32_t)0xFFu << 24) | ((uint32_t)br << 16) |
           ((uint32_t)bg << 8) | (uint32_t)bb;
}

static uint32_t gop_boot_u32(unsigned offset)
{
    const volatile uint32_t* value =
        (const volatile uint32_t*)(uintptr_t)(GOP_BOOT_INFO_ADDR + offset);
    return *value;
}

int gop_vbe_boot_requested(void)
{
    return gop_boot_u32(28u) == GOP_BOOT_INFO_MAGIC;
}

int gop_vbe_init(void)
{
    uint64_t base;
    uint64_t bytes;
    uint64_t map_start;
    uint64_t map_end;
    uint64_t addr;

    s_fb.enabled = 0u;
    if (!gop_vbe_boot_requested())
        return -1;

    base = (uint64_t)gop_boot_u32(0u) |
           ((uint64_t)gop_boot_u32(4u) << 32);
    s_fb.width = gop_boot_u32(8u);
    s_fb.height = gop_boot_u32(12u);
    s_fb.pitch = gop_boot_u32(16u);
    s_fb.bpp = FRAMEBUFFER_BOOT_INFO[20u];
    s_fb.red_size = FRAMEBUFFER_BOOT_INFO[21u];
    s_fb.red_position = FRAMEBUFFER_BOOT_INFO[22u];
    s_fb.green_size = FRAMEBUFFER_BOOT_INFO[23u];
    s_fb.green_position = FRAMEBUFFER_BOOT_INFO[24u];
    s_fb.blue_size = FRAMEBUFFER_BOOT_INFO[25u];
    s_fb.blue_position = FRAMEBUFFER_BOOT_INFO[26u];
    s_fb.bytes_per_pixel = (uint8_t)((s_fb.bpp + 7u) / 8u);
    s_fb.base = (uintptr_t)base;

    if (base == 0u || s_fb.width == 0u || s_fb.height == 0u ||
        (s_fb.bpp != 24u && s_fb.bpp != 32u) ||
        s_fb.bytes_per_pixel < 3u ||
        (uint64_t)s_fb.pitch <
            (uint64_t)s_fb.width * s_fb.bytes_per_pixel ||
        s_fb.red_size == 0u || s_fb.red_size > 8u ||
        s_fb.green_size == 0u || s_fb.green_size > 8u ||
        s_fb.blue_size == 0u || s_fb.blue_size > 8u ||
        (unsigned)s_fb.red_position + s_fb.red_size > s_fb.bpp ||
        (unsigned)s_fb.green_position + s_fb.green_size > s_fb.bpp ||
        (unsigned)s_fb.blue_position + s_fb.blue_size > s_fb.bpp)
        return -1;

    bytes = (uint64_t)s_fb.pitch * s_fb.height;
    if (bytes == 0u || base + bytes < base || base + bytes > 0x0000800000000000ULL)
        return -1;

    map_start = base & ~(uint64_t)PAGE_MASK;
    map_end = (base + bytes + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
    for (addr = map_start; addr < map_end; addr += 0x1000u)
        vmm_map_page(addr, addr, FRAMEBUFFER_PAGE_FLAGS);

    s_fb.enabled = 1u;
    s_alpha = GOP_ALPHA_DEFAULT;
    gop_vbe_clear();
    return 0;
}

gop_framebuffer_t* gop_vbe_get_framebuffer(void)
{
    return &s_fb;
}

int gop_vbe_is_enabled(void)
{
    return s_fb.enabled != 0u;
}

void gop_vbe_put_pixel(int x, int y, uint32_t argb)
{
    volatile uint8_t* pixel;
    uint32_t color;
    unsigned i;

    if (!s_fb.enabled || x < 0 || y < 0 ||
        (uint32_t)x >= s_fb.width || (uint32_t)y >= s_fb.height)
        return;

    pixel = gop_pixel_address(x, y);
    if (s_fb.red_size == 8u && s_fb.green_size == 8u &&
        s_fb.blue_size == 8u && s_fb.red_position % 8u == 0u &&
        s_fb.green_position % 8u == 0u && s_fb.blue_position % 8u == 0u) {
        pixel[s_fb.red_position / 8u] = (uint8_t)(argb >> 16);
        pixel[s_fb.green_position / 8u] = (uint8_t)(argb >> 8);
        pixel[s_fb.blue_position / 8u] = (uint8_t)argb;
        if (s_fb.bytes_per_pixel == 4u)
            pixel[3] = 0u;
        return;
    }
    color = gop_encode_color(argb);
    for (i = 0; i < s_fb.bytes_per_pixel; i++)
        pixel[i] = (uint8_t)(color >> (i * 8u));
}

void gop_vbe_draw_glyph(int x, int y, uint8_t glyph, uint32_t fg, uint32_t bg)
{
    const uint8_t* font = (const uint8_t*)(uintptr_t)GOP_BOOT_FONT_ADDR;
    volatile uint8_t* pixel;
    uint32_t fg_pixel;
    uint32_t bg_pixel;
    unsigned row;

    if (!s_fb.enabled || x < 0 || y < 0 ||
        (uint32_t)(x + 8) > s_fb.width || (uint32_t)(y + 16) > s_fb.height)
        return;

    pixel = gop_pixel_address(x, y);
    fg_pixel = gop_encode_color(fg);
    bg_pixel = gop_encode_color(bg);
    for (row = 0; row < 16u; row++) {
        uint8_t bits = font[(size_t)glyph * 16u + row];
        volatile uint8_t* dst = pixel + (size_t)row * s_fb.pitch;
        unsigned col;
        for (col = 0; col < 8u; col++) {
            uint32_t color = (bits & (0x80u >> col)) ? fg_pixel : bg_pixel;
            unsigned byte;
            for (byte = 0; byte < s_fb.bytes_per_pixel; byte++)
                dst[(size_t)col * s_fb.bytes_per_pixel + byte] =
                    (uint8_t)(color >> (byte * 8u));
        }
    }
}

void gop_vbe_draw(const char* text, int x, int y)
{
    gop_vbe_draw_alpha(text, x, y, s_alpha);
}

void gop_vbe_draw_alpha(const char* text, int x, int y, unsigned char alpha)
{
    uint8_t* font = (uint8_t*)(uintptr_t)GOP_BOOT_FONT_ADDR;
    uint32_t fg = gop_blend_argb(0xFF0A0A14u, 0xFFFFFFFFu, alpha);
    int origin_x = x;

    if (!text || !gop_vbe_is_enabled())
        return;

    while (*text) {
        unsigned char ch = (unsigned char)*text++;
        unsigned row;
        if (ch == '\r') {
            x = origin_x;
            continue;
        }
        if (ch == '\n') {
            x = origin_x;
            y += 16;
            continue;
        }
        if (x + 8 > (int)s_fb.width) {
            x = origin_x;
            y += 16;
        }
        if (y + 16 > (int)s_fb.height)
            break;
        for (row = 0; row < 16u; row++) {
            uint8_t bits = font[(size_t)ch * 16u + row];
            unsigned col;
            for (col = 0; col < 8u; col++) {
                uint32_t color = (bits & (0x80u >> col)) ? fg : 0xFF000000u;
                gop_vbe_put_pixel(x + (int)col, y + (int)row, color);
            }
        }
        x += 8;
    }
}

void gop_vbe_clear(void)
{
    volatile uint8_t* row;
    uint32_t y;
    uint32_t x;

    if (!s_fb.enabled)
        return;
    for (y = 0; y < s_fb.height; y++) {
        row = (volatile uint8_t*)s_fb.base + (size_t)y * s_fb.pitch;
        for (x = 0; x < s_fb.pitch; x++)
            row[x] = 0u;
    }
}

void gop_vbe_set_alpha(unsigned char alpha)
{
    s_alpha = alpha ? alpha : GOP_ALPHA_DEFAULT;
}

void gop_vbe_blend_pixel(int x, int y, uint8_t fr, uint8_t fg, uint8_t fb)
{
    uint32_t src = ((uint32_t)0xFFu << 24) | ((uint32_t)fr << 16) |
                   ((uint32_t)fg << 8) | (uint32_t)fb;
    gop_vbe_put_pixel(x, y, gop_blend_argb(0xFF0A0A14u, src, s_alpha));
}

void gop_vbe_fill_rect(int x, int y, int w, int h, uint32_t argb)
{
    int dx;
    int dy;
    int x_end;
    int y_end;

    if (!s_fb.enabled || w <= 0 || h <= 0)
        return;
    x_end = x + w;
    y_end = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x_end > (int)s_fb.width) x_end = (int)s_fb.width;
    if (y_end > (int)s_fb.height) y_end = (int)s_fb.height;
    for (dy = y; dy < y_end; dy++)
        for (dx = x; dx < x_end; dx++)
            gop_vbe_put_pixel(dx, dy, argb);
}

int x86_64_drivers_init(void)
{
    return gop_vbe_init();
}

void x86_64_drivers_shutdown(void)
{
    gop_vbe_clear();
}