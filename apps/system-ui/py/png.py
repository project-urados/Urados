"""Minimal PNG encoder for RGBA screenshots (no third-party dependencies)."""

import struct
import zlib


_SIGNATURE = b"\x89PNG\r\n\x1a\n"


def _chunk(kind, payload):
    crc = zlib.crc32(kind + payload) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", crc)


def encode_rgba_png(width, height, rgba, level=6):
    """Encode tightly packed top-first RGBA bytes as an 8-bit RGBA PNG."""
    if width <= 0 or height <= 0:
        raise ValueError("PNG dimensions must be positive")
    row_bytes = width * 4
    if len(rgba) != row_bytes * height:
        raise ValueError("RGBA data must be exactly width * height * 4 bytes")
    # Filter type 0 (None) for every scanline keeps encoding simple and fast.
    filtered = bytearray((row_bytes + 1) * height)
    view = memoryview(rgba)
    for row in range(height):
        start = row * (row_bytes + 1)
        filtered[start] = 0
        filtered[start + 1:start + 1 + row_bytes] = view[row * row_bytes:(row + 1) * row_bytes]
    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (_SIGNATURE + _chunk(b"IHDR", header) +
            _chunk(b"IDAT", zlib.compress(bytes(filtered), level)) +
            _chunk(b"IEND", b""))
