#ifndef FB_CONSOLE_H
#define FB_CONSOLE_H

#include <stdint.h>
#include <stddef.h>

/*
 * fb_console - Software text mode on the UEFI GOP framebuffer.
 *
 * Renders text directly into the graphics framebuffer using an embedded
 * 8x16 bitmap font.  This is a pure Ring-0 driver: no GUI, no Ring-3,
 * no window manager.  It is the text console equivalent of Linux's efifb.
 *
 * Character cell geometry: 8 pixels wide x 16 pixels tall.
 * Screen dimensions are derived from the GOP framebuffer:
 *     columns = fb_width / 8
 *     rows    = fb_height / 16
 */

/* Default colors (ARGB, 0xAARRGGBB). */
#define FB_COLOR_BLACK   0xFF000000u
#define FB_COLOR_BLUE    0xFF0000AAu
#define FB_COLOR_GREEN   0xFF00AA00u
#define FB_COLOR_CYAN    0xFF00AAAAu
#define FB_COLOR_RED     0xFFAA0000u
#define FB_COLOR_MAGENTA 0xFFAA00AAu
#define FB_COLOR_BROWN   0xFFAA5500u
#define FB_COLOR_LTGRAY  0xFFAAAAAAu
#define FB_COLOR_DKGRAY  0xFF555555u
#define FB_COLOR_LTBLUE  0xFF5555FFu
#define FB_COLOR_LTGREEN 0xFF55FF55u
#define FB_COLOR_LTCYAN  0xFF55FFFFu
#define FB_COLOR_LTRED   0xFFFF5555u
#define FB_COLOR_LTMAG   0xFFFF55FFu
#define FB_COLOR_YELLOW  0xFFFFFF55u
#define FB_COLOR_WHITE   0xFFFFFFFFu

#define FB_DEF_FG  FB_COLOR_WHITE
#define FB_DEF_BG  FB_COLOR_BLACK

/* Initialize the framebuffer console from GOP framebuffer parameters.
 * Returns 0 on success, -1 if the framebuffer is unsuitable (< 8x16 px). */
int fb_console_init(uintptr_t fb_base, uint32_t width, uint32_t height,
                    uint32_t pitch, uint8_t bpp,
                    uint8_t red_pos, uint8_t red_size,
                    uint8_t green_pos, uint8_t green_size,
                    uint8_t blue_pos, uint8_t blue_size);

/* Shutdown / clear the console. */
void fb_console_shutdown(void);

/* Write a single character with explicit foreground/background colors.
 * Handles '\n' and '\r' internally. */
void fb_putc(char c, uint32_t fg, uint32_t bg);

/* Render a single glyph at cell (col, row) without advancing the cursor.
 * Used by backspace handling. */
void fb_console_glyph_at(uint32_t col, uint32_t row, uint8_t ch,
                         uint32_t fg, uint32_t bg);

/* Write a NUL-terminated string using default colors. */
void fb_puts(const char *s);

/* Clear the entire screen to the default background color. */
void fb_console_clear(void);

/* Query whether the console has been initialized. */
int fb_console_is_initialized(void);

/* Query current geometry. */
int fb_console_columns(void);
int fb_console_rows(void);

/* Get the current cursor position (row, col). */
void fb_console_cursor(int* row, int* col);

/* Set the current cursor position (col, row), clamped into the screen.
 * Used by the line editor's backspace to retreat the software cursor
 * one cell after erasing the glyph before it. */
void fb_console_cursor_set(int col, int row);

#endif /* FB_CONSOLE_H */
