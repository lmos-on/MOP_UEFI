import re
s = open('kernel.c').read()
start = s.index('static void draw_test_screen(void)')
end = s.index('__attribute__((section(".text.entry")))', start)
new_func = """static void draw_logo(void)
{
    volatile unsigned char* fb = (volatile unsigned char*)0xFD000000ULL;
    int pitch = (int)(*BOOT_INFO_VBE_PITCH);
    if (pitch <= 0)
        pitch = 1024 * 3;

    int x0 = (1024 - LOGO_WIDTH) / 2;
    int y0 = (768 - LOGO_HEIGHT) / 2;

    for (int y = 0; y < LOGO_HEIGHT; y++) {
        for (int x = 0; x < LOGO_WIDTH; x++) {
            int idx = (y * LOGO_WIDTH + x) * 3;
            int i   = (y0 + y) * pitch + (x0 + x) * 3;
            /* logo_pixels is RGB; framebuffer is BGR */
            fb[i + 0] = logo_pixels[idx + 2];  /* Blue  */
            fb[i + 1] = logo_pixels[idx + 1];  /* Green */
            fb[i + 2] = logo_pixels[idx + 0];  /* Red   */
        }
    }
}

static void draw_test_screen(void)
{
    volatile unsigned char* fb = (volatile unsigned char*)0xFD000000ULL;
    int pitch = (int)(*BOOT_INFO_VBE_PITCH);
    if (pitch <= 0)
        pitch = 1024 * 3;

    /* Clear screen with sleek dark gray */
    for (int y = 0; y < 768; y++) {
        for (int x = 0; x < 1024; x++) {
            int i = (y * pitch) + (x * 3);
            fb[i + 0] = 0x10;  /* Blue  */
            fb[i + 1] = 0x10;  /* Green */
            fb[i + 2] = 0x10;  /* Red   */
        }
    }

    /* Draw the embedded boot logo in the center */
    draw_logo();
}

"""
s = s[:start] + new_func + s[end:]
open('kernel.c','w').write(s)
print("done")