#!/usr/bin/env python3
"""Convert an image file into a C header containing an RGB pixel array.

Usage:
    python image_to_c.py input.png logo_data.h

Requires Pillow (pip install pillow). The output header defines:
    LOGO_WIDTH, LOGO_HEIGHT, and logo_pixels[] (RGB, 3 bytes per pixel).
"""
import sys


def main():
    if len(sys.argv) < 3:
        print("Usage: image_to_c.py <input_image> <output_header>")
        sys.exit(1)

    in_path = sys.argv[1]
    out_path = sys.argv[2]

    try:
        from PIL import Image
    except ImportError:
        print("Pillow is required: pip install pillow")
        sys.exit(1)

    img = Image.open(in_path).convert("RGB")
    w, h = img.size
    pixels = list(img.getdata())

    lines = []
    lines.append("#ifndef LOGO_DATA_H")
    lines.append("#define LOGO_DATA_H")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append("#define LOGO_WIDTH  %d" % w)
    lines.append("#define LOGO_HEIGHT %d" % h)
    lines.append("")
    lines.append("static const unsigned char logo_pixels[] = {")
    row = []
    for (r, g, b) in pixels:
        row.append("0x%02X, 0x%02X, 0x%02X" % (r, g, b))
    chunk = 8
    for i in range(0, len(row), chunk):
        lines.append("    " + ", ".join(row[i:i+chunk]) + ",")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* LOGO_DATA_H */")
    lines.append("")

    with open(out_path, "w") as f:
        f.write("\n".join(lines))
    print("Wrote %s (%dx%d, %d bytes)" % (out_path, w, h, len(pixels) * 3))


if __name__ == "__main__":
    main()
PYEOF