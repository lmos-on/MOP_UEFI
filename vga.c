#include "vga.h"
#include "gop_vbe.h"
#include "fb_console.h"

#define VGA_FB_MAX_COLUMNS 128u
#define VGA_FB_MAX_ROWS    48u

/* Persistent driver state. Stored in the driver's private .data/.bss so the
 * buffer is fully owned by the VGA layer; no global cursor needed anywhere
 * else. s_row/s_col track the next free cell, s_attr the cell colour. */
static uint16_t s_row = 0;
static uint16_t s_col = 0;
static uint16_t s_cols = VGA_WIDTH;
static uint16_t s_rows = VGA_HEIGHT;
static uint8_t  s_attr = VGA_ATTR(VGA_DEF_FG, VGA_DEF_BG);
static uint8_t  s_framebuffer_console;
static uint8_t  s_vga_hardware_disabled;
static int      s_graphics_mode_active = 0;
static int      s_initialized_fb = 0;
static uint16_t s_cells[VGA_FB_MAX_COLUMNS * VGA_FB_MAX_ROWS];

static const uint32_t s_vga_colors[16] = {
    0xFF000000u, 0xFF0000AAu, 0xFF00AA00u, 0xFF00AAAAu,
    0xFFAA0000u, 0xFFAA00AAu, 0xFFAA5500u, 0xFFAAAAAAu,
    0xFF555555u, 0xFF5555FFu, 0xFF55FF55u, 0xFF55FFFFu,
    0xFFFF5555u, 0xFFFF55FFu, 0xFFFFFF55u, 0xFFFFFFFFu
};

/* Hardware cursor address port pair (VGA CRTC registers 0x0E/0x0F). */
#define VGA_CRTC_ADDR  0x3D4
#define VGA_CRTC_DATA  0x3D5
#define VGA_CURSOR_HI  0x0E
#define VGA_CURSOR_LO  0x0F

/* ------------------------------------------------------------------------- */
/*  Internal helpers                                                          */
/* ------------------------------------------------------------------------- */

static void vga_outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

void vga_set_graphics_mode(int active)
{
    s_graphics_mode_active = active;
    if (active) {
        /* Silence the framebuffer text console so neither vga_putc nor
         * kprintf (which calls fb_putc directly) can scribble over the GUI.
         * Serial (COM1) output is unaffected. */
        fb_console_shutdown();
    }
}

static void vga_render_cell(uint16_t row, uint16_t col)
{
    if (s_graphics_mode_active)
        return;
    uint16_t cell = s_cells[(size_t)row * s_cols + col];
    uint8_t ch = (uint8_t)(cell & 0xFFu);
    uint8_t attr = (uint8_t)(cell >> 8);
    uint32_t fg = s_vga_colors[attr & 0x0Fu];
    uint32_t bg = s_vga_colors[(attr >> 4) & 0x07u];
    int x0 = (int)col * 8;
    int y0 = (int)row * 16;

    if (ch == ' ') {
        gop_vbe_fill_rect(x0, y0, 8, 16, bg);
        return;
    }
    gop_vbe_draw_glyph(x0, y0, ch, fg, bg);
}

static void vga_render_all(void)
{
    if (s_graphics_mode_active)
        return;
    uint16_t row;
    uint16_t col;
    if (!s_framebuffer_console)
        return;
    for (row = 0; row < s_rows; row++)
        for (col = 0; col < s_cols; col++)
            vga_render_cell(row, col);
}

static void vga_update_cursor(void)
{
    const uint16_t pos = (uint16_t)(s_row * s_cols + s_col);
    if (s_vga_hardware_disabled)
        return;
    /* The 14-bit cursor position spans two CRTC registers: high (0x0E) then
     * low (0x0F). I/O instructions are unavailable below long mode entry but
     * we run ring-0 long mode here, so OUT is legal. */
    vga_outb(VGA_CRTC_ADDR, VGA_CURSOR_HI);
    vga_outb(VGA_CRTC_DATA, (uint8_t)(pos >> 8));
    vga_outb(VGA_CRTC_ADDR, VGA_CURSOR_LO);
    vga_outb(VGA_CRTC_DATA, (uint8_t)(pos & 0xFF));
}

static void vga_scroll(void)
{
    /* Scroll the cell buffer up one row and clear the last row. */
    size_t i;
    size_t cells = (size_t)s_cols * s_rows;
    for (i = 0; i < cells - s_cols; i++)
        s_cells[i] = s_cells[i + s_cols];
    for (i = cells - s_cols; i < cells; i++)
        s_cells[i] = (uint16_t)(0x20 | (s_attr << 8));
    if (s_framebuffer_console) {
        vga_render_all();
    } else if (!s_vga_hardware_disabled) {
        for (i = 0; i < cells; i++)
            VGA_MEM[i] = s_cells[i];
    }
}

/* ------------------------------------------------------------------------- */
/*  Public API                                                                */
/* ------------------------------------------------------------------------- */

void vga_initialize(void)
{
    gop_framebuffer_t* fb = gop_vbe_get_framebuffer();

    s_framebuffer_console = 0;
    s_vga_hardware_disabled = (uint8_t)gop_vbe_boot_requested();
    s_cols = VGA_WIDTH;
    s_rows = VGA_HEIGHT;
    if (gop_vbe_is_enabled() && fb) {
        uint32_t cols = fb->width / 8u;
        uint32_t rows = fb->height / 16u;

        if (cols > VGA_FB_MAX_COLUMNS)
            cols = VGA_FB_MAX_COLUMNS;
        if (rows > VGA_FB_MAX_ROWS)
            rows = VGA_FB_MAX_ROWS;
        if (cols > 0u && rows > 0u) {
            s_cols = (uint16_t)cols;
            s_rows = (uint16_t)rows;
        }
    }

    /* Phase 12.5: if the GOP framebuffer console is live, route VGA output
     * to it instead of legacy 0xB8000 text RAM. */
    s_initialized_fb = fb_console_is_initialized() ? 1 : 0;
    if (s_initialized_fb) {
        s_framebuffer_console = 1;
        s_cols = (uint16_t)fb_console_columns();
        s_rows = (uint16_t)fb_console_rows();   /* match the GOP console, not 80x25 */
    }

    s_attr = VGA_ATTR(VGA_DEF_FG, VGA_DEF_BG);
    s_row = 0;
    s_col = 0;
    vga_clear();
    vga_update_cursor();
}

void vga_use_framebuffer(void)
{
    if (!gop_vbe_is_enabled())
        return;
    s_framebuffer_console = 1;
    vga_render_all();
}

void vga_set_attr(uint8_t attr)
{
    s_attr = attr;
}

void vga_clear(void)
{
    if (s_graphics_mode_active) {
        return;
    }
    if (s_initialized_fb) {
        fb_console_clear();
        s_row = 0;
        s_col = 0;
        return;
    }

    size_t i;
    size_t cells = (size_t)s_cols * s_rows;
    const uint16_t blank = (uint16_t)(0x20 | (s_attr << 8));
    for (i = 0; i < cells; i++) {
        s_cells[i] = blank;
        if (!s_framebuffer_console && !s_vga_hardware_disabled)
            VGA_MEM[i] = blank;
    }
    if (s_framebuffer_console)
        gop_vbe_clear();
    s_row = 0;
    s_col = 0;
    vga_update_cursor();
}

void vga_putc(char c)
{
    if (s_graphics_mode_active) {
        return;
    }
    /* Phase 12.5: If the software framebuffer console is active, render
     * directly to the GOP framebuffer instead of legacy VGA text RAM. */
    if (s_initialized_fb) {
        uint32_t fg = s_vga_colors[s_attr & 0x0Fu];
        uint32_t bg = s_vga_colors[(s_attr >> 4) & 0x07u];
        fb_putc(c, fg, bg);
        /* Keep the legacy shadow cursor in lock-step with the framebuffer
         * console so vga_backspace() (which syncs s_row/s_col itself) and
         * vga_update_cursor() never disagree with where fb_putc() actually
         * drew the glyph. */
        {
            int row = 0, col = 0;
            fb_console_cursor(&row, &col);
            s_row = (uint16_t)row;
            s_col = (uint16_t)col;
        }
        vga_update_cursor();
        return;
    }

    if (c == '\n')
    {
        /* LF: new line at column 0. */
        s_col = 0;
        if (++s_row == s_rows)
        {
            vga_scroll();
            s_row = (uint16_t)(s_rows - 1);
        }
    }
    else if (c == '\r')
    {
        /* CR: carriage to column 0 only (BIOS semantics). */
        s_col = 0;
    }
    else
    {
        /* Printable: store the cell {char, attribute} and advance. */
        s_cells[s_row * s_cols + s_col] =
            (uint16_t)((uint8_t)c | (s_attr << 8));
        if (s_framebuffer_console) {
            vga_render_cell(s_row, s_col);
        } else if (!s_vga_hardware_disabled) {
            VGA_MEM[s_row * s_cols + s_col] = s_cells[s_row * s_cols + s_col];
        }
        if (++s_col == s_cols)
        {
            s_col = 0;
            if (++s_row == s_rows)
            {
                vga_scroll();
                s_row = (uint16_t)(s_rows - 1);
            }
        }
    }
    vga_update_cursor();
}

void vga_puts(const char* s)
{
    while (*s)
        vga_putc(*s++);
}

/* Erase one glyph at the current cursor: move the cursor one cell back
 * (wrapping up to the right edge of the previous line), blank the cell,
 * and park the cursor there.  Bounds-checked: at (0,0) there is nothing
 * to erase.  The framebuffer software console owns the real cursor, so in
 * GOP mode we read it (fb_console_cursor), blank via fb_console_glyph_at,
 * and retreat it (fb_console_cursor_set).  The legacy 0xB8000 path keeps
 * its s_row/s_col bookkeeping.  Finally the VGA CRTC hardware cursor
 * (ports 0x3D4/0x3D5) is updated through vga_update_cursor(). */
void vga_backspace(void)
{
    if (s_graphics_mode_active) {
        return;
    }

    /* ---- GOP framebuffer console path ---- */
    if (s_initialized_fb) {
        int row, col;

        fb_console_cursor(&row, &col);
        if (col == 0 && row == 0)
            return;                     /* cursor_x == 0 && cursor_y == 0 */

        if (col > 0) {
            col--;
        } else {                        /* wrap to end of the previous row */
            row--;
            col = fb_console_columns() - 1;
        }
        fb_console_glyph_at((uint32_t)col, (uint32_t)row, ' ',
                            FB_DEF_FG, FB_DEF_BG);
        fb_console_cursor_set(col, row);
        s_row = (uint16_t)row;          /* keep the shadow copy in sync   */
        s_col = (uint16_t)col;
        vga_update_cursor();            /* CRTC 0x3D4/0x3D5               */
        return;
    }

    if (s_col == 0 && s_row == 0)
        return;                         /* cursor_x == 0 && cursor_y == 0 */

    /* ---- Legacy VGA text RAM path ---- */
    if (s_col > 0) {
        s_col--;
    } else {                            /* wrap to end of the previous row */
        s_row--;
        s_col = (uint16_t)(s_cols - 1);
    }
    s_cells[s_row * s_cols + s_col] = (uint16_t)(0x20 | (s_attr << 8));
    if (s_framebuffer_console) {
        vga_render_cell(s_row, s_col);
    } else if (!s_vga_hardware_disabled) {
        VGA_MEM[s_row * s_cols + s_col] = s_cells[s_row * s_cols + s_col];
    }
    vga_update_cursor();
}

void vga_puthex(uint64_t value)
{
    static const char hex[] = "0123456789ABCDEF";
    int shift;                      /* nibble position, 60 .. 0. */
    int started = 0;                /* suppress leading zeros.    */

    vga_putc('0');
    vga_putc('x');
    for (shift = 60; shift >= 0; shift -= 4)
    {
        const int nib = (int)((value >> (unsigned)shift) & 0xF);
        if (nib != 0)
            started = 1;
        if (started)
            vga_putc(hex[nib]);
    }
    if (!started)
        vga_putc('0');
}

void vga_putdec(uint64_t value)
{
    char buf[20];                   /* enough for any 64-bit decimal. */
    int n = 0;

    if (value == 0)
    {
        vga_putc('0');
        return;
    }
    while (value != 0)
    {
        buf[n++] = (char)('0' + (value % 10));
        value /= 10;
    }
    while (n > 0)
        vga_putc(buf[--n]);
}