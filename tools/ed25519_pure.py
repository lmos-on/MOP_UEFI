#!/usr/bin/env python3
"""Dependency-free Ed25519 (RFC 8032) key derivation + detached signing.

Only the Python standard library is used (hashlib, secrets).  This exists
because this host's Application Control policy blocks every native crypto
backend (_cffi_backend for PyNaCl, _rust for cryptography, openssl.exe).

Verification is NOT implemented here: the kernel verifies with TweetNaCl
(kernel/ed25519_tweetnacl.c via kernel/ed25519.c).  This module only needs to
produce RFC 8032 signatures that TweetNaCl accepts.
"""

import hashlib
import secrets

Q = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
D = (-121665 * pow(121666, Q - 2, Q)) % Q
I = pow(2, (Q - 1) // 4, Q)


def _xrecover_even(y):
    """Recover the even x for a given y on -x^2 + y^2 = 1 + d*x^2*y^2."""
    xx = ((y * y - 1) * pow(D * y * y + 1, Q - 2, Q)) % Q
    x = pow(xx, (Q + 3) // 8, Q)
    if (x * x - xx) % Q != 0:
        x = (x * I) % Q
    if x & 1:
        x = Q - x
    return x


_BY = (4 * pow(5, Q - 2, Q)) % Q
_BX = _xrecover_even(_BY)
# Extended coordinates (X : Y : Z : T) with T = X*Y/Z; Z = 1 for the base point.
_B = (_BX, _BY, 1, (_BX * _BY) % Q)


def _add(p, r):
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = r
    a = (y1 - x1) * (y2 - x2) % Q
    b = (y1 + x1) * (y2 + x2) % Q
    c = 2 * D * t1 * t2 % Q
    dd = 2 * z1 * z2 % Q
    e = (b - a) % Q
    f = (dd - c) % Q
    g = (dd + c) % Q
    h = (b + a) % Q
    return (e * f % Q, g * h % Q, f * g % Q, e * h % Q)


def _double(p):
    x1, y1, z1, _ = p
    a = x1 * x1 % Q
    b = y1 * y1 % Q
    c = 2 * z1 * z1 % Q
    dd = (-a) % Q
    e = ((x1 + y1) * (x1 + y1) - a - b) % Q
    g = (dd + b) % Q
    f = (g - c) % Q
    h = (dd - b) % Q
    return (e * f % Q, g * h % Q, f * g % Q, e * h % Q)


def _scalarmult(k, p):
    acc = (0, 1, 1, 0)
    while k:
        if k & 1:
            acc = _add(acc, p)
        p = _double(p)
        k >>= 1
    return acc


def _encode(p):
    x, y, z, _ = p
    zinv = pow(z, Q - 2, Q)
    x = x * zinv % Q
    y = y * zinv % Q
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def _clamp(h):
    a = bytearray(h[:32])
    a[0] &= 248
    a[31] &= 127
    a[31] |= 64
    return int.from_bytes(a, "little")


def generate_seed():
    """Return a fresh 32-byte RFC 8032 seed suitable for Ed25519."""
    return secrets.token_bytes(32)


def public_key(seed):
    """Derive the 32-byte compressed public key from a raw 32-byte seed."""
    if len(seed) != 32:
        raise ValueError("Ed25519 seed must be exactly 32 bytes")
    a = _clamp(hashlib.sha512(seed).digest())
    return _encode(_scalarmult(a, _B))


def sign_detached(seed, msg):
    """Return the 64-byte detached Ed25519 signature R || S over msg."""
    if len(seed) != 32:
        raise ValueError("Ed25519 seed must be exactly 32 bytes")
    h = hashlib.sha512(seed).digest()
    a = _clamp(h)
    prefix = h[32:]
    enc_a = _encode(_scalarmult(a, _B))
    r = int.from_bytes(hashlib.sha512(prefix + msg).digest(), "little") % L
    enc_r = _encode(_scalarmult(r, _B))
    k = int.from_bytes(hashlib.sha512(enc_r + enc_a + msg).digest(), "little") % L
    s = (r + k * a) % L
    return enc_r + s.to_bytes(32, "little")
