"""Read published action curves, event timelines and manifest pins."""

import hashlib
import math
from pathlib import Path
import re
import struct


STYLES = ("realistic", "animated")
VARIANTS = ("upper", "full")
FIELDS = {"item", "action", "style", "variant", "clip", "rate", "first", "last", "mask",
          "grip", "contact", "pivots", "camera", "response", "markers"}
EVENTS = ("hit", "link", "sound", "flame")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def scalar(value):
    return type(value) in (int, float) and math.isfinite(value) and abs(value) <= 3.4e38


def vector(value, length):
    return isinstance(value, list) and len(value) == length and all(map(scalar, value))


def identifier(value):
    return isinstance(value, str) and re.fullmatch(r"[a-z0-9_]{1,32}", value)


def curves(row):
    def check(keys, length):
        require(isinstance(keys, list) and len(keys) <= 4096, "invalid curve")
        previous = row["first"] - 1
        for key in keys:
            require(vector(key, length) and type(key[0]) is int and
                    previous < key[0] <= row["last"], "invalid curve key")
            previous = key[0]

    check(row["camera"], 4)
    for _, pitch, yaw, roll in row["camera"]:
        require(max(abs(pitch), abs(yaw)) <= 2 and abs(roll) <= 1.5, "camera limit")
    require(vector(row["response"], 3) and min(row["response"]) >= 0, "invalid response")
    require(isinstance(row["pivots"], list) and len(row["pivots"]) <= 3, "invalid pivots")
    seen = set()
    for part in row["pivots"]:
        require(set(part) == {"id", "parent", "point_m", "axis", "keys"}, "invalid pivot")
        require(identifier(part["id"]) and part["id"] not in seen and
                (part["parent"] is None or part["parent"] in seen),
                "duplicate pivot, missing parent or pivot cycle")
        seen.add(part["id"])
        require(vector(part["point_m"], 3) and vector(part["axis"], 3) and
                abs(sum(x*x for x in part["axis"]) - 1) < 1e-4, "invalid pivot axis or point")
        check(part["keys"], 2)


def timeline(row, path, *, clip=None):
    first, last, rate = row["first"], row["last"], row["rate"]
    require(all(type(i) is int for i in (first, last, rate)) and
            0 < rate <= 480 and 0 <= first < last <= 28800 and last - first <= 60 * rate,
            "invalid action rate or frame range")
    if clip is None:
        with path.open("rb") as stream:
            header = stream.read(16)
        require(len(header) == 16, "truncated action clip")
        magic, version, tracks, duration = struct.unpack("<4sIIf", header)
        require(magic == b"LANM" and version in (2, 3) and tracks > 0 and
                math.isfinite(duration) and duration * rate + 0.001 >= last,
                "invalid action clip or range")
    else:
        require(clip.version in (2, 3) and clip.track_count > 0 and
                math.isfinite(clip.duration) and clip.duration * rate + 0.001 >= last,
                "invalid action clip or range")
    markers = row["markers"]
    require(isinstance(markers, list) and len(markers) <= 32, "invalid markers")
    previous = first
    seen = set()
    for marker in markers:
        require(set(marker) == {"kind", "frame"}, "invalid marker")
        frame, kind = marker["frame"], marker["kind"]
        require(type(frame) is int and previous <= frame <= last and kind in EVENTS and
                (frame, kind) not in seen, "unordered, invalid or duplicate marker")
        previous = frame
        seen.add((frame, kind))


def listed(directory, entry):
    name = entry["file"]
    require(name and Path(name).name == name and not any(c in name for c in "\\:/\0"),
            "invalid action asset path")
    path = directory / name
    require(digest(path) == entry["sha256"] and path.stat().st_size == entry["bytes"],
            "action asset hash or size mismatch")
    return path
