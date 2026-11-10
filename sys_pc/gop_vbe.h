#ifndef MOP_SYS_PC_H
#define MOP_SYS_PC_H

#include <stdint.h>

/* sys_pc - x86_64 Native Drivers */

/* Filled by the VESA boot stage and mapped by gop_vbe_init(). */
typedef struct {
    uintptr_t base;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint8_t  bpp;
    uint8_t  bytes_per_pixel;
    uint8_t  enabled;
    uint8_t  red_size;
    uint8_t  red_position;
    uint8_t  green_size;
    uint8_t  green_position;
    uint8_t  blue_size;
    uint8_t  blue_position;
} gop_framebuffer_t;

#define GOP_BOOT_INFO_ADDR 0x518u
#define GOP_BOOT_INFO_MAGIC 0x56424531u
#define GOP_BOOT_FONT_ADDR 0x6000u
#define GOP_CELL_SIZE 2u

/* Semi-transparent alpha blending: 0x00 = fully transparent,
 * 0x80 = 50% semi-transparent, 0xFF = fully opaque. */
#define GOP_ALPHA_DEFAULT 0x80u

/* RGBA color for desktop canvas blending. */
#define GOP_BG_R 0x0A
#define GOP_BG_G 0x0A
#define GOP_BG_B 0x14

int gop_vbe_init(void);

/* BGA mode switching removed for universal VESA VBE support. */
int gop_vbe_boot_requested(void);
gop_framebuffer_t* gop_vbe_get_framebuffer(void);
int gop_vbe_is_enabled(void);
void gop_vbe_put_pixel(int x, int y, uint32_t argb);
void gop_vbe_draw_glyph(int x, int y, uint8_t glyph, uint32_t fg, uint32_t bg);
void gop_vbe_draw(const char* text, int x, int y);
void gop_vbe_draw_alpha(const char* text, int x, int y, unsigned char alpha);
void gop_vbe_clear(void);
void gop_vbe_set_alpha(unsigned char alpha);
void gop_vbe_blend_pixel(int x, int y, uint8_t fg_r, uint8_t fg_g, uint8_t fg_b);
void gop_vbe_fill_rect(int x, int y, int w, int h, uint32_t argb);

/* Native x86_64 driver set */
int x86_64_drivers_init(void);
void x86_64_drivers_shutdown(void);

#define ENVIRONMENT_LABEL "sys_pc"
#define ENVIRONMENT_MODE "LIVE-USB (RAM-EXECUTION ONLY)"

#endif /* MOP_SYS_PC_H */