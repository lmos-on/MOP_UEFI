import math

W, H = 128, 128
pixels = []
cx, cy = W // 2, H // 2
for y in range(H):
    for x in range(W):
        dx = x - cx
        dy = y - cy
        r = math.hypot(dx, dy)
        # Dark blue background
        R, G, B = 0x0A, 0x0A, 0x1E
        # Outer ring
        if 40 <= r <= 52:
            R, G, B = 0x3A, 0x7B, 0xFF
        # Inner ring
        if 20 <= r <= 28:
            R, G, B = 0xFF, 0xFF, 0xFF
        # Center dot
        if r <= 8:
            R, G, B = 0xFF, 0x55, 0x00
        # Simple "L" shape in top-left quadrant
        if (x >= 30 and x <= 42 and y >= 30 and y <= 80) or \
           (x >= 30 and x <= 70 and y >= 68 and y <= 80):
            R, G, B = 0x00, 0xCC, 0xFF
        pixels.append((R, G, B))

lines = []
lines.append("#ifndef LOGO_DATA_H")
lines.append("#define LOGO_DATA_H")
lines.append("")
lines.append("#include <stdint.h>")
lines.append("")
lines.append("#define LOGO_WIDTH  %d" % W)
lines.append("#define LOGO_HEIGHT %d" % H)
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

with open("logo_data.h", "w") as f:
    f.write("\n".join(lines))
print("generated logo_data.h %dx%d" % (W, H))