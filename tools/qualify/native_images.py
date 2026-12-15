#!/usr/bin/env python3
"""Bounded P6 reading, PNG thumbnails and strict before/after pairing.

Raw originals stay authoritative. Thumbnails are lossless PNGs made with `struct`
and `zlib` only, sampled from a bounded decode, and exist for the static review
index. A pair is accepted only when both images decode exactly, match the planned
size and camera, sit in their own before/after slot and come from different builds.
"""

from __future__ import annotations

import math
import os
import re
import stat
import struct
import sys
import zlib
from pathlib import Path
from typing import Any, Callable, Mapping

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
from native_plan import NativeBatchError, canonical_digest, expect_mapping, file_sha256, is_sha256  # noqa: E402

MAX_PIXELS = 33_177_600          # 7680 x 4320
MAX_HEADER_BYTES = 256
THUMB_EDGE = 320
PAIRS_SCHEMA = "luminumbra.native_pairs.v1"
SLOTS = ("before", "after")
DECISIONS = ("pending", "approved", "rejected")
KEY_FIELDS = ("issue", "seed", "scene", "station", "pose", "fov", "time", "weather",
              "width", "height", "quality", "platform")
CAMERA_FIELDS = ("pose", "fov")
CAPTURE_FIELDS = ("frame", "side", "sidecar") + KEY_FIELDS
IMAGE_ROLE = "image"


class ImageError(NativeBatchError):
    """An image or pair violates the pairing contract. `.reason` is the code."""


# --------------------------------------------------------------------------
# P6
# --------------------------------------------------------------------------

def _regular_size(path: Path) -> int:
    try:
        status = os.lstat(path)
    except OSError as error:
        raise ImageError("image-unreadable", type(error).__name__) from error
    if not stat.S_ISREG(status.st_mode):
        raise ImageError("image-not-a-regular-file", path.name)
    return status.st_size


def parse_p6_header(data: bytes) -> tuple[int, int, int]:
    """Return `(width, height, offset)` for an 8-bit binary PPM; raise on anything else."""
    head = data[:MAX_HEADER_BYTES]
    position = 0
    fields: list[bytes] = []
    while len(fields) < 4:
        while position < len(head) and head[position:position + 1].isspace():
            position += 1
        if position < len(head) and head[position:position + 1] == b"#":
            while position < len(head) and head[position:position + 1] not in (b"\n", b"\r"):
                position += 1
            continue
        start = position
        while position < len(head) and not head[position:position + 1].isspace():
            position += 1
        if start == position or position >= len(head):
            raise ImageError("bad-p6-header", "header is truncated or too long")
        fields.append(head[start:position])
    position += 1  # exactly one whitespace byte separates the header from the pixels
    if fields[0] != b"P6":
        raise ImageError("bad-p6-header", "not a binary P6 image")
    numbers = []
    for raw in fields[1:]:
        if not re.fullmatch(rb"[0-9]{1,9}", raw):
            raise ImageError("bad-p6-header", "malformed number")
        numbers.append(int(raw))
    width, height, maxval = numbers
    if width < 1 or height < 1 or maxval != 255:
        raise ImageError("bad-p6-header", "needs positive size and maxval 255")
    if width * height > MAX_PIXELS:
        raise ImageError("image-too-large", f"{width}x{height}")
    return width, height, position


def read_p6(path: Path | str) -> tuple[int, int, bytes]:
    """Decode a P6 exactly: truncated data and trailing bytes are both refused."""
    path = Path(path)
    size = _regular_size(path)
    if size > MAX_PIXELS * 3 + MAX_HEADER_BYTES:
        raise ImageError("image-too-large", path.name)
    with open(path, "rb") as handle:
        data = handle.read(size + 1)
    width, height, offset = parse_p6_header(data)
    pixels = data[offset:]
    if len(pixels) < width * height * 3:
        raise ImageError("truncated-p6", f"{len(pixels)} of {width * height * 3} bytes")
    if len(pixels) > width * height * 3:
        raise ImageError("trailing-p6-bytes", path.name)
    return width, height, pixels


def p6_size(path: Path | str) -> tuple[int, int]:
    """Header-only size check that still refuses a truncated file."""
    path = Path(path)
    size = _regular_size(path)
    with open(path, "rb") as handle:
        head = handle.read(MAX_HEADER_BYTES)
    width, height, offset = parse_p6_header(head)
    if size < offset + width * height * 3:
        raise ImageError("truncated-p6", path.name)
    if size > offset + width * height * 3:
        raise ImageError("trailing-p6-bytes", path.name)
    return width, height


# --------------------------------------------------------------------------
# Thumbnails
# --------------------------------------------------------------------------

def downsample(width: int, height: int, pixels: bytes, max_edge: int = THUMB_EDGE) -> tuple[int, int, bytes]:
    """Sample at most `max_edge` pixels per side; each output pixel is a 2x2 mean at a block centre."""
    if max_edge < 1:
        raise ImageError("bad-thumbnail-size")
    step = max(1, math.ceil(max(width, height) / max_edge))
    out_w, out_h = (width + step - 1) // step, (height + step - 1) // step
    rows = bytearray()
    for oy in range(out_h):
        y0 = min(height - 1, oy * step + step // 2)
        y1 = min(height - 1, y0 + 1)
        upper, lower = y0 * width * 3, y1 * width * 3
        for ox in range(out_w):
            x0 = min(width - 1, ox * step + step // 2)
            x1 = min(width - 1, x0 + 1)
            a, b = upper + x0 * 3, upper + x1 * 3
            c, d = lower + x0 * 3, lower + x1 * 3
            for channel in range(3):
                rows.append((pixels[a + channel] + pixels[b + channel] + pixels[c + channel]
                             + pixels[d + channel] + 2) >> 2)
    return out_w, out_h, bytes(rows)


def _chunk(kind: bytes, payload: bytes) -> bytes:
    return (struct.pack(">I", len(payload)) + kind + payload
            + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def png_bytes(width: int, height: int, rgb: bytes) -> bytes:
    """Encode 8-bit RGB as a lossless PNG (filter 0 on every row)."""
    if len(rgb) != width * height * 3:
        raise ImageError("png-size-mismatch")
    raw = bytearray()
    stride = width * 3
    for row in range(height):
        raw.append(0)
        raw += rgb[row * stride:(row + 1) * stride]
    compressor = zlib.compressobj(6)
    packed = compressor.compress(bytes(raw)) + compressor.flush()
    return (b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + _chunk(b"IDAT", packed) + _chunk(b"IEND", b""))


def png_size(data: bytes) -> tuple[int, int]:
    """Read the IHDR of a PNG made here and verify every chunk CRC."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ImageError("not-a-png")
    offset, size = 8, None
    while offset < len(data):
        if offset + 8 > len(data):
            raise ImageError("png-truncated")
        length, kind = struct.unpack(">I4s", data[offset:offset + 8])
        end = offset + 8 + length
        if end + 4 > len(data):
            raise ImageError("png-truncated")
        if struct.unpack(">I", data[end:end + 4])[0] != zlib.crc32(data[offset + 4:end]) & 0xFFFFFFFF:
            raise ImageError("png-bad-crc")
        if kind == b"IHDR":
            size = struct.unpack(">II", data[offset + 8:offset + 16])
        offset = end + 4
    if size is None:
        raise ImageError("png-no-ihdr")
    return size


def thumbnail_png(path: Path | str, max_edge: int = THUMB_EDGE) -> bytes:
    width, height, pixels = read_p6(path)
    return png_bytes(*downsample(width, height, pixels, max_edge))


# --------------------------------------------------------------------------
# Pairing
# --------------------------------------------------------------------------

def validate_key(key: Any) -> dict:
    expect_mapping(key, "pair key", KEY_FIELDS, KEY_FIELDS)
    for name, value in key.items():
        if isinstance(value, float) and not math.isfinite(value):
            raise ImageError("bad-pair-key", name)
        if isinstance(value, (list, dict)) and name not in CAMERA_FIELDS:
            raise ImageError("bad-pair-key", name)
    for name in ("width", "height", "issue"):
        if isinstance(key[name], bool) or not isinstance(key[name], int) or key[name] < 1:
            raise ImageError("bad-pair-key", name)
    return dict(key)


def pair_id(key: Mapping[str, Any]) -> str:
    return "p" + canonical_digest(dict(key))[:16]


def _side(spec: Mapping[str, Any], slot: str, key: Mapping[str, Any], resolve: Callable[[str], Path]) -> dict:
    expect_mapping(spec, f"{slot} image", ("path", "job", "build", "capture", "sidecar_path"),
                   ("path", "job", "build", "capture"))
    path = spec["path"]
    if not isinstance(path, str) or not path.startswith(f"images/{slot}/"):
        raise ImageError("swapped-frames", f"{slot} image is not in its own slot")
    if not isinstance(spec["build"], str) or not spec["build"]:
        raise ImageError("missing-build-identity", slot)
    capture = spec["capture"]
    expect_mapping(capture, f"{slot} capture", CAPTURE_FIELDS, ("side",))
    if capture["side"] != slot:
        raise ImageError("swapped-frames", f"capture says {capture['side']!r} in the {slot} slot")
    for name in KEY_FIELDS:
        if name in capture and capture[name] != key[name]:
            raise ImageError("mismatched-camera" if name in CAMERA_FIELDS else "pair-key-mismatch",
                             f"{slot}.{name}")
    file = resolve(path)
    width, height = p6_size(file)
    if (width, height) != (key["width"], key["height"]):
        raise ImageError("wrong-dimensions", f"{slot} is {width}x{height}, planned {key['width']}x{key['height']}")
    return {"build": spec["build"], "capture": dict(capture), "height": height, "job": spec["job"],
            "length": file.stat().st_size, "path": path, "sha256": file_sha256(file), "width": width,
            **({"sidecar_path": spec["sidecar_path"]} if "sidecar_path" in spec else {})}


def pair_images(spec: Mapping[str, Any], resolve: Callable[[str], Path]) -> dict:
    """Validate one planned pair and return its record, pending until a person decides.

    `spec` carries `key` (the planned scene identity), `expected_component`, and the
    `before` and `after` image descriptions. `resolve(path)` maps a slot path to a
    file. Refused: wrong dimensions, truncated or padded P6, a frame in the wrong
    slot or describing the other side, a camera that differs from the key or between
    the images, and two images from the same build.
    """
    expect_mapping(spec, "pair", ("key", "expected_component", "before", "after", "required"),
                   ("key", "expected_component", "before", "after"))
    key = validate_key(spec["key"])
    if not isinstance(spec["expected_component"], str) or not spec["expected_component"]:
        raise ImageError("missing-expected-component")
    sides = {slot: _side(spec[slot], slot, key, resolve) for slot in SLOTS}
    if sides["before"]["build"] == sides["after"]["build"]:
        raise ImageError("same-build", "before and after must come from different builds")
    return {"after": sides["after"], "before": sides["before"],
            "decision": {"decision": "pending", "reason": "", "reviewer": ""},
            "expected_component": spec["expected_component"],
            "id": pair_id(key), "identical": sides["before"]["sha256"] == sides["after"]["sha256"],
            "issue": key["issue"], "key": key, "required": bool(spec.get("required", True))}


def check_decision(decision: Any) -> dict:
    expect_mapping(decision, "decision", ("decision", "reason", "reviewer"), ("decision", "reason"))
    if decision["decision"] not in DECISIONS:
        raise ImageError("bad-decision", str(decision["decision"]))
    if decision["decision"] != "pending" and not (isinstance(decision["reason"], str)
                                                  and decision["reason"].strip()):
        raise ImageError("decision-without-reason")
    if decision["decision"] == "pending" and decision["reason"]:
        raise ImageError("pending-with-reason")
    return {"decision": decision["decision"], "reason": decision["reason"],
            "reviewer": decision.get("reviewer", "")}


def pair_state(record: Mapping[str, Any]) -> str:
    """`pending_review` until an explicit decision exists; rejection is a hard failure."""
    decision = record["decision"]["decision"]
    return {"pending": "pending_review", "approved": "pass", "rejected": "fail"}[decision]


def check_record_shape(record: Any) -> None:
    expect_mapping(record, "pair record", ("after", "before", "decision", "expected_component", "id",
                                           "identical", "issue", "key", "required"),
                   ("after", "before", "decision", "expected_component", "id", "identical",
                    "issue", "key", "required"))
    for slot in SLOTS:
        if not is_sha256(record[slot].get("sha256")):
            raise ImageError("bad-pair-record", slot)
    check_decision(record["decision"])
    if record["id"] != pair_id(validate_key(record["key"])):
        raise ImageError("pair-id-mismatch")
