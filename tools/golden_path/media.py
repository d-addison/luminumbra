"""Check review media before pinning it. The reviewer assesses the actual content."""

import struct
import wave
import zlib

from .common import require


def png(data):
    require(data.startswith(b"\x89PNG\r\n\x1a\n"), "not a PNG")
    pos, pixels = 8, bytearray()
    while pos < len(data):
        size, tag = struct.unpack_from(">I4s", data, pos)
        end = pos + 8 + size
        checksum, = struct.unpack_from(">I", data, end)
        require(zlib.crc32(data[pos + 4:end]) == checksum, "bad PNG checksum")
        body = data[pos + 8:end]
        if pos == 8:
            require(tag == b"IHDR" and size == 13, "missing image header")
            w, h, depth, kind, comp, filt, interlace = struct.unpack(">IIBBBBB", body)
            allowed = {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}
            require(w and h and depth in allowed.get(kind, ()) and not (comp or filt or interlace),
                    "use a non-interlaced PNG with valid dimensions and colour type")
            channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[kind]
            stride = 1 + (w * depth * channels + 7) // 8
            require(h * stride <= 512 * 1024 * 1024, "review image too large")
        if tag == b"IDAT":
            pixels.extend(body)
        pos = end + 4
        if tag == b"IEND":
            stream = zlib.decompressobj()
            raw = stream.decompress(pixels, h * stride + 1)
            require(not size and pos == len(data) and stream.eof and not stream.unused_data
                    and len(raw) == h * stride and max(raw[::stride]) <= 4,
                    "invalid scanlines or truncated image")
            return
    raise ValueError("incomplete PNG")


def wav(path):
    with wave.open(str(path), mode="rb") as sound:
        width = sound.getnchannels() * sound.getsampwidth()
        count = sound.getnframes()
        first = sound.readframes(1)
        require(len(first) == width, "empty WAV")
        changed = False
        while count > 1:
            n = min(8192, count - 1)
            block = sound.readframes(n)
            require(len(block) == n * width, "truncated WAV")
            changed |= block != first * n
            count -= n
        require(changed, "no variation in WAV")
