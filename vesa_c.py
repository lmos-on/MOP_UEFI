s = open('kernel.c').read()
old_logo = '''static void draw_logo(void)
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
}'''
new_logo = '''static void draw_logo(void)
{
    volatile unsigned char* fb = (volatile unsigned char*)(uintptr_t)(*BOOT_INFO_VBE_LFB);
    int width  = (int)(*BOOT_INFO_VBE_WIDTH);
    int height = (int)(*BOOT_INFO_VBE_HEIGHT);
    int pitch  = (int)(*BOOT_INFO_VBE_PITCH);
    if (pitch <= 0)
        pitch = width * 3;

    int x0 = (width  - LOGO_WIDTH) / 2;
    int y0 = (height - LOGO_HEIGHT) / 2;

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
}'''
assert old_logo in s
s = s.replace(old_logo, new_logo)

old_test = '''static void draw_test_screen(void)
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
}'''
new_test = '''static void draw_test_screen(void)
{
    volatile unsigned char* fb = (volatile unsigned char*)(uintptr_t)(*BOOT_INFO_VBE_LFB);
    int width  = (int)(*BOOT_INFO_VBE_WIDTH);
    int height = (int)(*BOOT_INFO_VBE_HEIGHT);
    int pitch  = (int)(*BOOT_INFO_VBE_PITCH);
    if (pitch <= 0)
        pitch = width * 3;

    /* Clear screen with sleek dark gray */
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            int i = (y * pitch) + (x * 3);
            fb[i + 0] = 0x10;  /* Blue  */
            fb[i + 1] = 0x10;  /* Green */
            fb[i + 2] = 0x10;  /* Red   */
        }
    }

    /* Draw the embedded boot logo in the center */
    draw_logo();
}'''
assert old_test in s
s = s.replace(old_test, new_test)

# Remove bga function from gop_vbe.c and header
open('kernel.c','w').write(s)
print("done")
PYEOF