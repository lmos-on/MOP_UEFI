#ifndef VGA_H
#define VGA_H

#include <stdint.h>
#include <stddef.h>

/* VGA text-mode frame buffer (colour display, 80x25). */
#define VGA_MEM     ((volatile uint16_t*)0xB8000)
#define VGA_WIDTH   80
#define VGA_HEIGHT  25

/* VGA palette indexes (foreground/background colour codes). */
#define VGA_BLACK        0
#define VGA_BLUE         1
#define VGA_GREEN        2
#define VGA_CYAN         3
#define VGA_RED          4
#define VGA_MAGENTA      5
#define VGA_BROWN        6
#define VGA_LIGHT_GREY   7
#define VGA_DARK_GREY    8
#define VGA_LIGHT_BLUE   9
#define VGA_LIGHT_GREEN  10
#define VGA_LIGHT_CYAN   11
#define VGA_LIGHT_RED    12
#define VGA_LIGHT_MAGENTA 13
#define VGA_YELLOW       14
#define VGA_WHITE        15

/* Default foreground/background: white on black. */
#define VGA_DEF_FG  VGA_WHITE
#define VGA_DEF_BG  VGA_BLACK

/* Combined attribute byte: (background << 4) | foreground. */
#define VGA_ATTR(fg, bg) ((uint8_t)(((bg) << 4) | (fg)))

void vga_initialize(void);
void vga_use_framebuffer(void);
void vga_set_graphics_mode(int active);
void vga_clear(void);
void vga_set_attr(uint8_t attr);
void vga_putc(char c);
void vga_puts(const char* s);
void vga_backspace(void);
void vga_puthex(uint64_t value);
void vga_putdec(uint64_t value);

#endif