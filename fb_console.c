#include "fb_console.h"
#include "font8x16.h"

/* Forward declaration: fb_putc() re-anchors the cursor through this after
 * every emitted character (clamps into the screen). */
void fb_console_cursor_set(int col, int row);

/*
 * fb_console.c - Software text mode on the UEFI GOP framebuffer.
 *
 * Pure Ring-0 driver.  No GUI, no Ring-3, no window manager.
 * Renders text directly into the graphics framebuffer using the embedded
 * 8x16 bitmap font from font8x16.h.
 *
 * All pixel memory offset calculations use s_fb_pitch (bytes per scanline)
 * and NOT (width * bpp / 8), because pitch may include padding.
 */

/* ---------------------------------------------------------------------------
 *  Framebuffer state
 * ------------------------------------------------------------------------- */

static uintptr_t  s_fb_base;     /* physical/virtual address of framebuffer   */
static uint32_t   s_fb_width;    /* pixels                                    */
static uint32_t   s_fb_height;   /* pixels                                    */
static uint32_t   s_fb_pitch;    /* bytes per scanline                        */
static uint8_t    s_fb_bpp;      /* bits per pixel                            */
static uint8_t    s_fb_bpe;      /* bytes per pixel (bpp/8)                   */

/* Color channel positions and sizes (for packing pixels). */
static uint8_t    s_red_pos;
static uint8_t    s_red_size;
static uint8_t    s_green_pos;
static uint8_t    s_green_size;
static uint8_t    s_blue_pos;
static uint8_t    s_blue_size;

/* Derived text geometry. */
static uint32_t   s_cols;        /* characters across                         */
static uint32_t   s_rows;        /* characters down                           */

/* Cursor. */
static uint32_t   s_cur_row;
static uint32_t   s_cur_col;

/* Current attribute. */
static uint32_t   s_fg = FB_DEF_FG;
static uint32_t   s_bg = FB_DEF_BG;

static int        s_initialized = 0;

/* ---------------------------------------------------------------------------
 *  Internal helpers
 * ------------------------------------------------------------------------- */

/* Pack an ARGB color into the framebuffer's native pixel format.
 * Returns the 32-bit pixel value to write (little-endian in memory). */
static inline uint32_t fb_pack_color(uint32_t argb)
{
    uint8_t r = (uint8_t)((argb >> 16) & 0xFFu);
    uint8_t g = (uint8_t)((argb >> 8)  & 0xFFu);
    uint8_t b = (uint8_t)( argb        & 0xFFu);

    uint32_t rr = r;
    uint32_t gg = g;
    uint32_t bb = b;

    /* Scale 8-bit channel to the channel's bit depth. */
    if (s_red_size   < 8u)   rr = (rr * ((1u << s_red_size)   - 1u) + 127u) / 255u;
    if (s_green_size < 8u)   gg = (gg * ((1u << s_green_size) - 1u) + 127u) / 255u;
    if (s_blue_size  < 8u)   bb = (bb * ((1u << s_blue_size)  - 1u) + 127u) / 255u;

    return (rr << s_red_pos) | (gg << s_green_pos) | (bb << s_blue_pos);
}

/* Write one pixel at (x, y) using the framebuffer's native format.
 * Offset is always y * pitch + x * bpe. */
static inline void fb_put_pixel(int x, int y, uint32_t argb)
{
    if (x < 0 || y < 0 ||
        (uint32_t)x >= s_fb_width || (uint32_t)y >= s_fb_height)
        return;

    uint32_t color = fb_pack_color(argb);
    volatile uint8_t* p = (volatile uint8_t*)s_fb_base +
                          (size_t)y * s_fb_pitch + (size_t)x * s_fb_bpe;

    for (uint8_t i = 0; i < s_fb_bpe; i++)
        p[i] = (uint8_t)(color >> (i * 8u));
}

/* Fill a rectangular block with a single color. */
static void fb_fill_rect(int x, int y, int w, int h, uint32_t argb)
{
    if (w <= 0 || h <= 0)
        return;
    int x_end = x + w;
    int y_end = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x_end > (int)s_fb_width)  x_end = (int)s_fb_width;
    if (y_end > (int)s_fb_height) y_end = (int)s_fb_height;
    uint32_t color = fb_pack_color(argb);
    for (int dy = y; dy < y_end; dy++) {
        volatile uint8_t* row = (volatile uint8_t*)s_fb_base +
                                (size_t)dy * s_fb_pitch + (size_t)x * s_fb_bpe;
        for (int dx = x; dx < x_end; dx++) {
            for (uint8_t i = 0; i < s_fb_bpe; i++)
                row[(size_t)(dx - x) * s_fb_bpe + i] =
                    (uint8_t)(color >> (i * 8u));
        }
    }
}

/* Clear a range of character cells [start_col, end_col) on a given row
 * to the background color.  Uses pitch for all row offsets. */
static void fb_clear_cells(uint32_t row, uint32_t start_col, uint32_t end_col,
                           uint32_t bg)
{
    if (!s_initialized || row >= s_rows)
        return;
    if (start_col >= s_cols)
        return;
    if (end_col > s_cols)
        end_col = s_cols;
    if (start_col >= end_col)
        return;

    int x0 = (int)start_col * 8;
    int x1 = (int)end_col * 8;          /* exclusive */
    int y0 = (int)row * 16;

    if (x1 > (int)s_fb_width)
        x1 = (int)s_fb_width;
    if (y0 + 16 > (int)s_fb_height)
        return;

    uint32_t bg_px = fb_pack_color(bg);

    for (int y = y0; y < y0 + 16; y++) {
        volatile uint8_t* dst = (volatile uint8_t*)s_fb_base +
                                (size_t)y * s_fb_pitch + (size_t)x0 * s_fb_bpe;
        for (int x = x0; x < x1; x++) {
            volatile uint8_t* p = dst + (size_t)(x - x0) * s_fb_bpe;
            for (uint8_t i = 0; i < s_fb_bpe; i++)
                p[i] = (uint8_t)(bg_px >> (i * 8u));
        }
    }
}

/* Render one glyph from the embedded font at cell (col, row).
 * Overwrites the full 8x16 cell (fg + bg pixels). */
static void fb_render_glyph(uint32_t col, uint32_t row, uint8_t ch,
                            uint32_t fg, uint32_t bg)
{
    int x0 = (int)col * 8;
    int y0 = (int)row * 16;

    if (x0 < 0 || y0 < 0 ||
        (uint32_t)(x0 + 8) > s_fb_width ||
        (uint32_t)(y0 + 16) > s_fb_height)
        return;

    uint32_t fg_px = fb_pack_color(fg);
    uint32_t bg_px = fb_pack_color(bg);

    const uint8_t* font = font8x16[(uint8_t)ch];
    for (uint32_t r = 0; r < 16u; r++) {
        uint8_t bits = font[r];
        volatile uint8_t* dst = (volatile uint8_t*)s_fb_base +
                                (size_t)(y0 + r) * s_fb_pitch +
                                (size_t)x0 * s_fb_bpe;
        for (uint32_t c = 0; c < 8u; c++) {
            uint32_t color = (bits & (0x80u >> c)) ? fg_px : bg_px;
            for (uint8_t i = 0; i < s_fb_bpe; i++)
                dst[(size_t)c * s_fb_bpe + i] =
                    (uint8_t)(color >> (i * 8u));
        }
    }
}

/* Scroll the screen up by one character row.
 *
 * Copies exactly pitch * (height - 16) bytes: every scanline from
 * row 16 upward is shifted up by 16 scanlines.  Then the very last
 * text row (bottom 16 scanlines) is completely overwritten with the
 * background color using pitch for the row stride.
 */
static void fb_scroll(void)
{
    if (s_rows == 0u || s_fb_height < 16u)
        return;

    /* Copy exactly pitch * (height - 16) bytes upward by one char row. */
    uint32_t scroll_bytes = s_fb_pitch * (s_fb_height - 16u);
    volatile uint8_t* dst = (volatile uint8_t*)s_fb_base;
    volatile uint8_t* src = (volatile uint8_t*)s_fb_base +
                            (size_t)s_fb_pitch * 16u;

    for (uint32_t i = 0; i < scroll_bytes; i++)
        dst[i] = src[i];

    /* Clear the very last text row (bottom 16 scanlines) to background.
     * Stride is pitch; covers the full row width. */
    uint32_t bg_px = fb_pack_color(s_bg);
    volatile uint8_t* last_row =
        (volatile uint8_t*)s_fb_base +
        (size_t)(s_fb_height - 16u) * s_fb_pitch;

    for (uint32_t r = 0; r < 16u; r++) {
        volatile uint8_t* row = last_row + (size_t)r * s_fb_pitch;
        for (uint32_t i = 0; i < s_fb_pitch; i += s_fb_bpe) {
            for (uint8_t b = 0; b < s_fb_bpe; b++)
                row[i + b] = (uint8_t)(bg_px >> (b * 8u));
        }
    }
}

/* ---------------------------------------------------------------------------
 *  Public API
 * ------------------------------------------------------------------------- */

int fb_console_init(uintptr_t fb_base, uint32_t width, uint32_t height,
                    uint32_t pitch, uint8_t bpp,
                    uint8_t red_pos, uint8_t red_size,
                    uint8_t green_pos, uint8_t green_size,
                    uint8_t blue_pos, uint8_t blue_size)
{
    if (width < 8u || height < 16u || pitch == 0u ||
        (bpp != 24u && bpp != 32u))
        return -1;

    s_fb_base      = fb_base;
    s_fb_width     = width;
    s_fb_height    = height;
    s_fb_pitch     = pitch;
    s_fb_bpp       = bpp;
    s_fb_bpe       = (uint8_t)((bpp + 7u) / 8u);
    s_red_pos      = red_pos;
    s_red_size     = red_size;
    s_green_pos    = green_pos;
    s_green_size   = green_size;
    s_blue_pos     = blue_pos;
    s_blue_size    = blue_size;

    s_cols = width / 8u;
    s_rows = height / 16u;

    s_cur_row = 0;
    s_cur_col = 0;
    s_fg = FB_DEF_FG;
    s_bg = FB_DEF_BG;

    s_initialized = 1;

    fb_console_clear();
    return 0;
}

void fb_console_shutdown(void)
{
    s_initialized = 0;
}

void fb_console_clear(void)
{
    if (!s_initialized)
        return;
    /* Clear entire framebuffer to background. */
    uint32_t total = s_fb_pitch * s_fb_height;
    volatile uint8_t* p = (volatile uint8_t*)s_fb_base;
    uint32_t bg_px = fb_pack_color(s_bg);
    for (uint32_t i = 0; i < total; i += s_fb_bpe) {
        for (uint8_t b = 0; b < s_fb_bpe; b++)
            p[i + b] = (uint8_t)(bg_px >> (b * 8u));
    }
    s_cur_row = 0;
    s_cur_col = 0;
}

void fb_console_glyph_at(uint32_t col, uint32_t row, uint8_t ch,
                         uint32_t fg, uint32_t bg)
{
    if (!s_initialized)
        return;
    fb_render_glyph(col, row, ch, fg, bg);
}

void fb_putc(char c, uint32_t fg, uint32_t bg)
{
    if (!s_initialized)
        return;

    if (c == '\n') {
        /* Advance to column 0 of the next row.  The remainder of the
         * current line (from the cursor to Max_Cols) is cleared first ONLY
         * when the cursor is past column 0.  When s_cur_col == 0 a '\r'
         * (or a fresh line) just reset the pen - erasing [0, s_cols) here
         * would wipe the line that was just printed (this was erasing every
         * "\r\n"-terminated line off the GOP screen). */
        if (s_cur_col > 0u && s_cur_col < s_cols) {
            fb_clear_cells(s_cur_row, s_cur_col, s_cols, s_bg);
        }
        s_cur_col = 0;
        if (++s_cur_row == s_rows) {
            fb_scroll();
            s_cur_row = s_rows - 1;
        }
        /* Re-anchor the (col,row) state through the clamp helper so the
         * cursor can never sit outside the screen after a newline. */
        fb_console_cursor_set((int)s_cur_col, (int)s_cur_row);
        return;
    }
    if (c == '\r') {
        s_cur_col = 0;
        fb_console_cursor_set((int)s_cur_col, (int)s_cur_row);
        return;
    }

    /* Printable: render glyph (full 8x16 cell, fg+bg) and advance. */
    fb_render_glyph(s_cur_col, s_cur_row, (uint8_t)c, fg, bg);

    if (++s_cur_col == s_cols) {
        s_cur_col = 0;
        if (++s_cur_row == s_rows) {
            fb_scroll();
            s_cur_row = s_rows - 1;
        }
    }
    /* Every normal character bumps the cursor forward by exactly one cell;
     * re-anchor through the clamp helper so callers always see a cursor
     * that is inside the screen. */
    fb_console_cursor_set((int)s_cur_col, (int)s_cur_row);
}

/* Write a NUL-terminated string using default colors.  Every character goes
 * through fb_putc() one at a time - never a bulk write - so the software
 * cursor advances cell by cell and the caller always knows where the next
 * glyph will land. */
void fb_puts(const char* s)
{
    if (!s_initialized)
        return;
    while (*s)
        fb_putc(*s++, s_fg, s_bg);
}

int fb_console_is_initialized(void)
{
    return s_initialized;
}

int fb_console_columns(void)
{
    return (int)s_cols;
}

int fb_console_rows(void)
{
    return (int)s_rows;
}

void fb_console_cursor(int* row, int* col)
{
    if (row) *row = (int)s_cur_row;
    if (col) *col = (int)s_cur_col;
}

void fb_console_cursor_set(int col, int row)
{
    if (!s_initialized)
        return;
    if (col < 0) col = 0;
    if (row < 0) row = 0;
    /* Pin the column into the last valid cell.  Note fb_putc() never parks
     * the pen at col == s_cols: the moment it reaches Max_Cols it wraps
     * (col = 0, row++, scrolling at the bottom) before anyone can observe
     * the end-of-line state, so this clamp only ever sees col < s_cols. */
    if ((uint32_t)col >= s_cols) col = (int)s_cols - 1;
    if ((uint32_t)row >= s_rows) row = (int)s_rows - 1;
    s_cur_col = (uint32_t)col;
    s_cur_row = (uint32_t)row;
}
