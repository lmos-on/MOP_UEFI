# =============================================================================
#  MOP OS - ELF64 -> flat binary converter (objcopy -O binary subset)
#
#  Flattens a freestanding kernel ELF into the raw blob start64 copies to
#  0x100000: every PT_LOAD segment is placed at (p_paddr - lowest_p_paddr),
#  gaps are zero-filled, and NOBITS tails (.bss, via p_memsz) are emitted as
#  zeros - the same contract linker.ld documents for objcopy -O binary.
#
#  Used by build.ps1 because `zig objcopy` cannot spawn its backend in this
#  environment (and no system objcopy/llvm-objcopy exists).
#
#  Usage: python flatbin.py <in.elf> <out.bin>
# =============================================================================
import struct
import sys


def main():
    src, dst = sys.argv[1], sys.argv[2]
    with open(src, "rb") as f:
        img = f.read()

    magic, cls, endian, ver = img[0:4], img[4], img[5], img[6]
    assert magic == b"\x7fELF" and cls == 2 and endian == 1 and ver == 1, \
        "not a 64-bit little-endian ELF"
    (e_type, e_machine) = struct.unpack_from("<HH", img, 16)
    assert e_machine == 62, "not x86-64"
    (e_phoff,) = struct.unpack_from("<Q", img, 32)
    (e_phentsize, e_phnum) = struct.unpack_from("<HH", img, 54, )
    assert e_phentsize == 56, "unexpected Phdr size"

    loads = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        (p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz,
         p_align) = struct.unpack_from("<IIQQQQQQ", img, off)
        if p_type == 1:  # PT_LOAD
            loads.append((p_paddr, p_offset, p_filesz, p_memsz))
    assert loads, "no PT_LOAD segments"

    base = min(p for p, _, _, _ in loads)
    end = max(p + m for p, _, _, m in loads)
    blob = bytearray(end - base)
    for p_paddr, p_offset, p_filesz, _ in loads:
        blob[p_paddr - base:p_paddr - base + p_filesz] = \
            img[p_offset:p_offset + p_filesz]

    with open(dst, "wb") as f:
        f.write(blob)
    print("flatbin      : %s -> %s (%d bytes, base 0x%x)" %
          (src, dst, len(blob), base))


if __name__ == "__main__":
    main()
