"""Check review media and binary assets before pinning them."""

import hashlib
import json
import struct
import wave
import zlib

from .common import pairs, require


def glb(data):
    """Validate a GLB v2 container (header, JSON chunk, optional BIN chunk)."""
    require(len(data) >= 20, "truncated GLB")
    magic, version, total = struct.unpack_from("<4sII", data, 0)
    require(magic == b"glTF" and version == 2 and total == len(data), "not a valid GLB v2 file")
    pos = 12
    length, kind = struct.unpack_from("<II", data, pos)
    end = pos + 8 + length
    require(kind == 0x4E4F534A and length > 0 and length % 4 == 0 and end <= total,
            "missing or malformed GLB JSON chunk")
    doc = json.loads(data[pos + 8:end].decode("utf-8"), object_pairs_hook=pairs)
    asset = doc.get("asset") if isinstance(doc, dict) else None
    require(isinstance(asset, dict) and str(asset.get("version", "")).startswith("2."),
            "GLB asset version must be 2.x")
    pos = end
    if pos < total:
        require(pos + 8 <= total, "truncated GLB binary chunk")
        blen, bkind = struct.unpack_from("<II", data, pos)
        bend = pos + 8 + blen
        require(bkind == 0x004E4942 and blen > 0 and blen % 4 == 0 and bend == total,
                "malformed GLB binary chunk")
        pos = bend
    require(pos == total, "trailing bytes in GLB")
    return total


def _lines(raw, height, depth, channels, stride):
    """Yield each scanline with its row filter undone."""
    unit = max(1, depth * channels // 8)
    size = stride - 1
    above = bytearray(size)
    for y in range(height):
        kind, line = raw[y * stride], bytearray(raw[y * stride + 1:(y + 1) * stride])
        for x in range(size):
            left = line[x - unit] if x >= unit else 0
            up = above[x]
            corner = above[x - unit] if x >= unit else 0
            if kind == 1:
                line[x] = (line[x] + left) & 255
            elif kind == 2:
                line[x] = (line[x] + up) & 255
            elif kind == 3:
                line[x] = (line[x] + (left + up) // 2) & 255
            elif kind == 4:
                guess = left + up - corner
                near = min((abs(guess - left), 0, left), (abs(guess - up), 1, up),
                           (abs(guess - corner), 2, corner))[2]
                line[x] = (line[x] + near) & 255
        yield line
        above = line


def _varies(raw, width, height, depth, channels):
    """True when decoded pixels differ anywhere. Undo the row filters first: a flat image
    is not flat in its filtered bytes."""
    stride = len(raw) // height
    unit = max(1, depth * channels // 8)
    whole = stride - 1 if (width * depth * channels) % 8 == 0 else stride - 2
    first = None
    for line in _lines(raw, height, depth, channels, stride):
        body = bytes(line[:whole])
        if body != body[:unit] * (len(body) // unit) or (first is not None and body != first):
            return True
        first = body if first is None else first
    return False


def _unfiltered(raw, width, height, depth, channels):
    """The decoded rows without their filter bytes or the unused bits of a short last byte."""
    stride = len(raw) // height
    spare = (width * depth * channels) % 8
    keep = (0xFF << (8 - spare)) & 0xFF if spare else 0xFF
    rows = []
    for line in _lines(raw, height, depth, channels, stride):
        line[-1] &= keep
        rows.append(bytes(line))
    return b"".join(rows)


_DECODED = {}


def png_parts(data):
    """Validate a PNG; return its pixel count and a key for the picture itself.

    The key covers the header, palette, transparency and the decoded scanlines. Text and
    other ancillary chunks, chunk sizes and compression level do not change it. A file is
    decoded once per process: the answer is kept by the digest of its bytes."""
    file_digest = hashlib.sha256(data).digest()
    if file_digest not in _DECODED:
        _DECODED[file_digest] = _decode(data)
    return _DECODED[file_digest]


def _decode(data):
    require(data.startswith(b"\x89PNG\r\n\x1a\n"), "not a PNG")
    pos, pixels = 8, bytearray()
    picture = hashlib.sha256()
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
        if tag in {b"IHDR", b"PLTE", b"tRNS"}:
            picture.update(tag + body)
        if tag == b"IDAT":
            pixels.extend(body)
        pos = end + 4
        if tag == b"IEND":
            stream = zlib.decompressobj()
            raw = stream.decompress(pixels, h * stride + 1)
            require(not size and pos == len(data) and stream.eof and not stream.unused_data
                    and len(raw) == h * stride and max(raw[::stride]) <= 4,
                    "invalid scanlines or truncated image")
            require(min(w, h) >= 16, "supply a review image at least 16 pixels on each side")
            require(_varies(raw, w, h, depth, channels), "no variation in image")
            picture.update(_unfiltered(raw, w, h, depth, channels))
            return w * h, picture.hexdigest()
    raise ValueError("incomplete PNG")


def png(data):
    return png_parts(data)[0]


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
        require(sound.getframerate() > 0 and sound.getnframes() * 100 >= sound.getframerate(),
                "supply at least 10 ms of WAV")
        return sound.getnframes()
