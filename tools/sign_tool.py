#!/usr/bin/env python3
"""sign_tool.py - append an Ed25519 signature block to a module.

Usage: sign_tool.py <input.ko> <output.ko.signed> [--key ed25519_priv.key]

Output layout (little-endian; matches lkm_verify_signature):

    [elf_size: u64][sig_size=88: u64][ELF bytes]["ED25"][sig:64][reserved:20]

The Ed25519 signature covers the ELF bytes ONLY (not the header, not the
signature block).  Prints "<basename> <sig_hex_prefix(8 bytes)> <elf_size>"
on stdout for the manifest.  All paths come from argv - works from any dir.

Backend: PyNaCl or cryptography.hazmat when their native libraries load;
otherwise tools/ed25519_pure.py (stdlib-only RFC 8032).  On this host the
Application Control policy blocks _cffi_backend / _rust / openssl.exe, so the
pure-Python backend is used; it is byte-for-byte identical to RFC 8032 TEST 1
and is verified in-kernel by TweetNaCl.
"""
import struct
import sys
from pathlib import Path

SIG_BLOCK = 88
MAGIC = b"ED25"


def _signer():
    """Return sign(seed32, message) -> detached 64-byte Ed25519 signature."""
    try:
        from nacl.signing import SigningKey
        return lambda seed, msg: SigningKey(seed).sign(msg).signature
    except Exception:
        pass
    try:
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
        return lambda seed, msg: Ed25519PrivateKey.from_private_bytes(seed).sign(msg)
    except Exception:
        pass
    from ed25519_pure import sign_detached
    return sign_detached


def main(argv):
    key_path = Path("ed25519_priv.key")
    if "--key" in argv:
        i = argv.index("--key")
        if i + 1 >= len(argv):
            print("sign_tool: --key requires a path", file=sys.stderr)
            return 2
        key_path = Path(argv[i + 1])
        argv = argv[:i] + argv[i + 2:]

    if len(argv) != 3:
        print("usage: sign_tool.py <input.ko> <output.ko.signed> "
              "[--key <ed25519_priv.key>]", file=sys.stderr)
        return 2

    src = Path(argv[1])
    dst = Path(argv[2])

    if not key_path.is_file():
        print("sign_tool: private key %s not found" % key_path, file=sys.stderr)
        return 1
    seed = key_path.read_bytes()
    if len(seed) != 32:
        print("sign_tool: %s must be exactly 32 raw bytes" % key_path,
              file=sys.stderr)
        return 1

    elf = src.read_bytes()
    if len(elf) < 64 or elf[:4] != b"\x7fELF":
        print("sign_tool: %s is not an ELF file" % src, file=sys.stderr)
        return 1

    signature = _signer()(seed, elf)
    if len(signature) != 64:
        print("sign_tool: unexpected signature length %d" % len(signature),
              file=sys.stderr)
        return 1

    header = struct.pack("<QQ", len(elf), SIG_BLOCK)          # elf_size, sig_size=88
    block = MAGIC + signature + bytes(SIG_BLOCK - 4 - 64)     # ED25 + sig + zeros(20)
    dst.write_bytes(header + elf + block)

    print("%s %s %d" % (src.name, signature[:8].hex(), len(elf)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
