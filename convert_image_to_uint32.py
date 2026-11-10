#!/usr/bin/env python3
import sys
from PIL import Image

def main():
    if len(sys.argv) < 3:
        print("Usage: python convert_image_to_uint32.py <input.png> <output.h>")
        sys.exit(1)
    img = Image.open(sys.argv[1]).convert("RGB")
    w, h = img.size
    pixels = list(img.getdata())
    ident = sys.argv[2].replace(".", "_").replace("-", "_").upper()
    base = ident.split("_")[0]
    print(f"#ifndef {ident}")
    print(f"#define {ident}")
    print(f"#define {base}_WIDTH  {w}")
    print(f"#define {base}_HEIGHT {h}")
    print(f"static const uint32_t {base}_pixels[] = {{")
    for y in range(h):
        row = []
        for x in range(w):
            r, g, b = pixels[y * w + x]
            row.append(f"0x{(r << 16) | (g << 8) | b:08X}")
        print("    " + ", ".join(row) + ",")
    print("};")
    print(f"#endif /* {ident} */")

if __name__ == "__main__":
    main()