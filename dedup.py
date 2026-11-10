s = open('kernel.c').read()
dup = """static void draw_logo(void)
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

static void draw_logo(void)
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
"""
single = """static void draw_logo(void)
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
"""
assert dup in s, "dup not found"
s = s.replace(dup, single, 1)
open('kernel.c','w').write(s)
print("done")
PYEOF