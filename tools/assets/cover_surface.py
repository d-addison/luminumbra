#!/usr/bin/env python3
"""Validate the surface of a kit's ground cover (cover_kit_surface.v1) offline.

Mirrors LoadCoverSurface in src/luminumbra_client/rendering/CoverSurface.cpp: the same closed
field sets and limits. A kit without a cover surface is valid and keeps the
engine's procedural blades, so nothing here applies to it.

Each page belongs to one scatter part (a ground cover part of the kit) and carries three KTX2
images: base colour with cut-out alpha, tangent normal, and occlusion/roughness/metallic with the
optional leaf thickness in alpha. Standard library only.
"""

from __future__ import annotations

import hashlib
import json
import math
import re
from pathlib import Path
from typing import Any, Callable

MAPS = ("base_color", "normal", "orm")
SCHEMA = "cover_kit_surface.v1"
MAX_PAGES = 16
MIN_SIDE = 4
MAX_SIDE = 1024
MAX_IMAGE_BYTES = 8 << 20  # An uncompressed 1024 chain is 5.5 MiB.
KTX2_MAGIC = bytes([0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A])
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
PART_RE = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
REQUIRED = ("part", *MAPS)
OPTIONAL = ("transmitted_light", "transmitted_tint", "back_tint", "alpha_cutoff", "thickness", "double_sided")
CUTOFF_RANGE = (0.05, 0.95)
THICKNESS = ("none", "orm_alpha")


class SurfaceError(ValueError):
    """Raised on the first violation."""


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SurfaceError(message)


def fields(obj: Any, required: tuple[str, ...], optional: tuple[str, ...] = ()) -> None:
    require(isinstance(obj, dict), "unexpected surface fields")
    for key in required:
        require(key in obj, f"missing field {key}")
    require(all(key in required or key in optional for key in obj), "unexpected surface fields")


def number(value: Any, lo: float, hi: float, what: str) -> float:
    require(isinstance(value, (int, float)) and not isinstance(value, bool), f"{what} must be a number")
    require(math.isfinite(value) and lo <= value <= hi, f"{what} out of range")
    return float(value)


def vec3(value: Any, what: str) -> tuple[float, float, float]:
    require(isinstance(value, list) and len(value) == 3, f"{what} must have 3 numbers")
    return tuple(number(v, 0, 1, what) for v in value)  # type: ignore[return-value]


def relative_path(path: Any) -> bool:
    if not isinstance(path, str) or not path or len(path) > 255 or "\\" in path or ":" in path:
        return False
    if path.startswith("/"):
        return False
    return all(part not in ("", ".", "..") for part in path.split("/"))


def word(data: bytes, at: int) -> int:
    return int.from_bytes(data[at:at + 4], "little")


def image(entry: Any, read: Callable[[str], bytes], what: str) -> tuple[int, int, bytes]:
    """Check one KTX2 image. Returns its side, mip count and bytes."""
    fields(entry, ("path", "sha256"))
    path, digest = entry["path"], entry["sha256"]
    require(relative_path(path), f"{what} has an invalid path")
    require(isinstance(digest, str) and SHA_RE.fullmatch(digest) is not None, f"{what} does not match its sha256")
    try:
        data = read(path)
    except OSError:
        data = b""
    require(80 <= len(data) <= MAX_IMAGE_BYTES, f"{what} is missing or oversized")
    require(hashlib.sha256(data).hexdigest() == digest, f"{what} does not match its sha256")
    require(data[:12] == KTX2_MAGIC, f"{what} is not a KTX2 image")
    width, height, levels = word(data, 20), word(data, 24), word(data, 40)
    size = f"{width}x{height}"
    require(width == height and width & (width - 1) == 0 and MIN_SIDE <= width <= MAX_SIDE,
            f"{what} is {size}; it must be a square power of two from {MIN_SIDE} to {MAX_SIDE} pixels")
    require(levels == width.bit_length(), f"{what} has {levels} of {width.bit_length()} mip levels")
    return width, levels, data


RGBA8_FORMATS = (37, 43)  # VK_FORMAT_R8G8B8A8_UNORM and _SRGB.
MIN_COVERAGE_SIDE = 8     # Below this a mip holds too few texels for the share to mean much.
COVERAGE_DRIFT = 0.2      # Share of the full-size coverage a mip may gain or lose.
COVERAGE_SLACK = 0.01     # Of the whole image, for leaves that cover almost nothing.


def coverage(data: bytes, width: int, levels: int, cutoff: float) -> list[float] | None:
    """Share of texels at or above the cut-off alpha in every mip of a plain RGBA8 image.

    None when the bytes cannot be read here: block-compressed or supercompressed images keep
    their coverage in the encoder, so only plain RGBA8 is measured.
    """
    if word(data, 12) not in RGBA8_FORMATS or word(data, 44) != 0:
        return None
    limit = round(cutoff * 255)
    shares: list[float] = []
    for level in range(levels):
        side = max(width >> level, 1)
        entry = 80 + level * 24
        if entry + 24 > len(data):
            return None
        offset = int.from_bytes(data[entry:entry + 8], "little")
        size = int.from_bytes(data[entry + 8:entry + 16], "little")
        if size != side * side * 4 or offset + size > len(data):
            return None
        alphas = data[offset + 3:offset + size:4]
        shares.append(sum(1 for a in alphas if a >= limit) / (side * side))
    return shares


def check_coverage(data: bytes, width: int, levels: int, cutoff: float, what: str) -> None:
    """A cut-out leaf must keep its coverage in the smaller mips, or it thins out with distance."""
    shares = coverage(data, width, levels, cutoff)
    if shares is None:
        return
    for level, share in enumerate(shares[1:], 1):
        if (width >> level) < MIN_COVERAGE_SIDE:
            break
        allowed = COVERAGE_DRIFT * shares[0] + COVERAGE_SLACK
        require(abs(share - shares[0]) <= allowed,
                f"{what} covers {share:.0%} at mip {level} but {shares[0]:.0%} at full size; "
                "rebuild the mips so the leaf keeps its coverage")


def memory_bytes(pages: int, side: int, *, block_compressed: bool = True) -> int:
    """Video memory of `pages` pages: three images of side x side with a full chain.

    BC7 takes one byte per texel, RGBA8 four. A full chain adds a third.
    """
    return pages * len(MAPS) * side * side * 4 // 3 * (1 if block_compressed else 4)


def load_cover_surface(document: str, expected_sha256: str, read: Callable[[str], bytes],
                       parts: dict[str, str]) -> dict[str, Any]:
    """Validate a cover surface document. `parts` maps every part id of the kit to its kind.

    Returns {"side": int, "pages": [{"part", "transmitted_light", ...}]} with defaults filled in.
    """
    require(hashlib.sha256(document.encode("utf-8")).hexdigest() == expected_sha256,
            "cover surface does not match its sha256")
    try:
        root = json.loads(document)
    except ValueError as error:
        raise SurfaceError("cover surface is not valid JSON") from error
    fields(root, ("schema", "pages"))
    require(root["schema"] == SCHEMA, "unsupported cover surface schema")
    entries = root["pages"]
    require(isinstance(entries, list) and 1 <= len(entries) <= MAX_PAGES,
            f"a cover surface needs 1 to {MAX_PAGES} pages")
    pages: list[dict[str, Any]] = []
    seen: set[str] = set()
    side = 0
    for entry in entries:
        fields(entry, REQUIRED, OPTIONAL)
        part = entry["part"]
        require(isinstance(part, str) and PART_RE.fullmatch(part) is not None, "invalid surface page part")
        name = f"cover surface page {part}"
        require(parts.get(part) == "scatter", f"{name} is not a scatter part of the kit")
        require(part not in seen, f"two {name}s")
        seen.add(part)
        page: dict[str, Any] = {
            "part": part,
            "transmitted_light": 0.0,
            "transmitted_tint": (1.0, 1.0, 1.0),
            "back_tint": (1.0, 1.0, 1.0),
            "alpha_cutoff": 0.5,
            "thickness": "none",
            "double_sided": True,
        }
        if "transmitted_light" in entry:
            page["transmitted_light"] = number(entry["transmitted_light"], 0, 1, f"{name} transmitted_light")
        if "transmitted_tint" in entry:
            page["transmitted_tint"] = vec3(entry["transmitted_tint"], f"{name} transmitted_tint")
        if "back_tint" in entry:
            page["back_tint"] = vec3(entry["back_tint"], f"{name} back_tint")
        if "alpha_cutoff" in entry:
            page["alpha_cutoff"] = number(entry["alpha_cutoff"], *CUTOFF_RANGE, f"{name} alpha_cutoff")
        if "thickness" in entry:
            require(entry["thickness"] in THICKNESS, f"{name} thickness must be none or orm_alpha")
            page["thickness"] = entry["thickness"]
        if "double_sided" in entry:
            require(isinstance(entry["double_sided"], bool), f"{name} double_sided must be a boolean")
            page["double_sided"] = entry["double_sided"]
        require(page["thickness"] == "none" or page["transmitted_light"] > 0,
                f"{name} has a thickness map but passes no light")
        for kind in MAPS:
            width, levels, data = image(entry[kind], read, f"{name} {kind}")
            if kind == "base_color":
                check_coverage(data, width, levels, page["alpha_cutoff"], f"{name} base_color")
            require(side in (0, width), f"{name} {kind} is {width} pixels wide; every page of a kit shares "
                                          f"one side ({side})")
            side = width
        pages.append(page)
    return {"side": side, "pages": pages}


def load_directory(directory: Path, expected_sha256: str, parts: dict[str, str]) -> dict[str, Any]:
    """Validate `directory/surface.json` and the images below it."""
    document = (directory / "surface.json").read_text(encoding="utf-8")
    return load_cover_surface(document, expected_sha256, lambda path: (directory / path).read_bytes(), parts)
