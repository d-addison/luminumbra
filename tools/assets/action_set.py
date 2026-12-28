"""Admission checks shared by the character pack publisher, item checker and standalone checker."""

import hashlib
import json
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
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(65536), b""):
            hasher.update(block)
    return hasher.hexdigest()


def read(path, limit=4 << 20):
    def unique(pairs):
        result = dict(pairs)
        require(len(pairs) == len(result), "duplicate action field")
        return result

    with path.open("rb") as stream:
        content = stream.read(limit + 1)
    require(len(content) <= limit, "document too large")
    return json.loads(content, object_pairs_hook=unique)


def scalar(value):
    return type(value) in (int, float) and math.isfinite(value) and abs(value) <= 3.4e38


def vector(value, length):
    return isinstance(value, list) and len(value) == length and all(map(scalar, value))


def identifier(value):
    return isinstance(value, str) and re.fullmatch(r"[a-z0-9_]{1,32}", value)


def curves(row, extended=False):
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
    require(isinstance(row["pivots"], list) and len(row["pivots"]) <= (32 if extended else 3),
            "invalid pivots")
    seen = set()
    for part in row["pivots"]:
        require(isinstance(part, dict), "invalid pivot")
        fields = {"id", "parent", "point_m", "axis", "keys"}
        if extended and "motion" in part:
            fields.add("motion")
            require(part["motion"] in ("rotate", "translate"), "invalid pivot motion")
        require(set(part) == fields, "invalid pivot")
        require(identifier(part["id"]) and part["id"] not in seen and
                (part["parent"] is None or part["parent"] in seen),
                "duplicate pivot, missing parent or pivot cycle")
        seen.add(part["id"])
        require(vector(part["point_m"], 3) and vector(part["axis"], 3) and
                abs(sum(x*x for x in part["axis"]) - 1) < 1e-4, "invalid pivot axis or point")
        check(part["keys"], 2)
    if extended:
        tip = row["tip"]
        require(isinstance(tip, dict) and set(tip) == {"point_m", "pivot"} and
                vector(tip["point_m"], 3) and
                (tip["pivot"] is None or tip["pivot"] in seen), "invalid item tip")


def clip_duration(path):
    """Read the LANM channels once per referenced clip, in bounded blocks."""
    def take(count):
        nonlocal remaining
        require(count <= remaining, "truncated action clip")
        data = stream.read(count)
        require(len(data) == count, "truncated action clip")
        remaining -= count
        return data

    def records(count, width):
        layout = struct.Struct(f"<{width}f")
        while count:
            batch = min(count, 1024)
            yield from layout.iter_unpack(take(batch * layout.size))
            count -= batch

    remaining = path.stat().st_size
    require(remaining <= 256 << 20, "oversized action clip")
    with path.open("rb") as stream:
        magic, version, tracks, duration = struct.unpack("<4sIIf", take(16))
        require(magic == b"LANM" and version in (2, 3) and
                0 < tracks <= 3 * 256 + (version == 3) and
                math.isfinite(duration) and duration >= 0, "invalid action clip")
        seen = set()
        morph = False
        for _ in range(tracks):
            joint, kind, keys, width, mode = struct.unpack("<5I", take(20))
            require((joint, kind) not in seen and keys and mode in (1, 2, 3) and
                    (mode != 3 or keys >= 2), "invalid action track")
            seen.add((joint, kind))
            if kind == 3:
                require(version == 3 and not morph and mode != 3 and 1 <= width <= 4,
                        "invalid action weights")
                morph = True
            else:
                require(kind in (0, 1, 2) and width == (4 if kind == 1 else 3),
                        "invalid action track shape")
            previous = -1
            for (time,) in records(keys, 1):
                require(0 <= time <= duration and time > previous, "invalid action key time")
                previous = time
            for values in records(keys, width * (3 if mode == 3 else 1)):
                require(all(map(math.isfinite, values)), "invalid action key value")
                if kind == 1:
                    q = values[4:8] if mode == 3 else values
                    require(abs(sum(v * v for v in q) - 1) <= 1e-3, "invalid action rotation")
                if kind == 3:
                    require(all(0 <= v <= 1 for v in values), "invalid action weights")
        require(morph == (version == 3) and not remaining and not stream.read(1),
                "invalid action clip tail")
    return duration


def timeline(row, duration_or_path, extended=False, *, clip=None):
    first, last, rate = row["first"], row["last"], row["rate"]
    require(all(type(i) is int for i in (first, last, rate)) and
            0 < rate <= 480 and 0 <= first < last <= 28800 and last - first <= 60 * rate,
            "invalid action rate or frame range")
    if isinstance(duration_or_path, (int, float)) and not isinstance(duration_or_path, bool):
        require(duration_or_path * rate + 0.001 >= last, "invalid action clip or range")
    elif clip is None:
        with duration_or_path.open("rb") as stream:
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
        require(isinstance(marker, dict), "invalid marker")
        fields = {"kind", "frame"}
        if extended and "name" in marker:
            fields.add("name")
            require(identifier(marker["name"]), "invalid marker name")
        require(set(marker) == fields, "invalid marker")
        frame, kind = marker["frame"], marker["kind"]
        key = (frame, kind, marker.get("name"))
        require(type(frame) is int and previous <= frame <= last and kind in EVENTS and
                key not in seen, "unordered, invalid or duplicate marker")
        previous = frame
        seen.add(key)


def listed(directory, entry):
    require(isinstance(entry, dict), "invalid action asset entry")
    name = entry.get("file")
    require(isinstance(name, str) and name and Path(name).name == name and
            not any(c in name for c in "\\:/\0"),
            "invalid action asset path")
    path = directory / name
    require(digest(path) == entry.get("sha256") and path.stat().st_size == entry.get("bytes"),
            "action asset hash or size mismatch")
    return path


def canonical_pivots(pivots):
    return [{**part, "motion": part.get("motion", "rotate")} for part in pivots]


def validate(document, manifest_path, hand):
    require(isinstance(document, dict), "invalid action schema")
    schema = document.get("schema")
    extended = schema == "luminumbra.actions.v2"
    require(set(document) == {"schema", "entries", "manifest_sha256"} and
            (extended or schema == "luminumbra.actions.v1"), "invalid action schema")
    require(document["manifest_sha256"] == digest(manifest_path), "stale action generation")
    entries = document["entries"]
    require(isinstance(entries, list) and 0 < len(entries) <= 256, "invalid action entries")
    manifest = read(manifest_path, 1 << 20)
    directory = manifest_path.parent
    companion = read(listed(directory, manifest["companion"]), 1 << 20)
    rig = companion["authority"]
    roles = rig["roles"]
    bound = {b["role"] for b in companion["visual"]["bindings"]}
    sockets = {s["id"]: s for s in rig["sockets"] if s["role"] in bound}
    forbidden = {0}
    supports = set()
    for chain in rig["chains"]:
        if chain["support"]:
            role = chain["roles"][-1]
            supports.add(role)
            for _ in roles:
                if role < 0:
                    break
                forbidden.add(role)
                role = roles[role]["parent"]
    for index, role in enumerate(roles):
        if role.get("parent") in supports:
            supports.add(index)
    forbidden.update(supports)
    allowed = {roles[i]["id"] for i in bound - forbidden}
    prefix = Path(manifest["mesh"]["file"]).stem + "."
    clips = {e["file"]: e for e in manifest["clips"]}
    durations = {}
    fields = FIELDS | {"tip"} if extended else FIELDS
    families = {}
    for row in entries:
        require(isinstance(row, dict) and set(row) == fields, "unexpected or missing action fields")
        require(all(identifier(row[k]) for k in ("item", "action")),
                "invalid action id")
        require(row["style"] in STYLES and row["variant"] in VARIANTS,
                "invalid action style or variant")
        require(isinstance(row["clip"], str) and row["clip"], "invalid action clip name")
        name = prefix + row["clip"] + ".lanim"
        require(name in clips, "missing action clip")
        if name not in durations:
            durations[name] = clip_duration(listed(directory, clips[name]))
        timeline(row, durations[name], extended)
        curves(row, extended)
        require(row["grip"] == hand and hand in sockets and sockets[hand]["kind"] == "grip"
                and row["contact"] in sockets, "missing or invalid action socket")
        mask = row["mask"]
        if row["variant"] == "upper":
            grip = roles[sockets[hand]["role"]]["id"]
            require(isinstance(mask, dict) and mask.get(grip) == 1 and set(mask) <= allowed
                    and all(scalar(v) and 0 < v <= 1 for v in mask.values()), "invalid upper mask")
        else:
            require(mask == "full", "invalid full mask")
        family = families.setdefault((row["item"], row["action"]), {})
        key = (row["style"], row["variant"])
        require(key not in family, "duplicate action variant")
        family[key] = row
    for family in families.values():
        require(len(family) == 4, "missing action variant")
        first = next(iter(family.values()))
        first_pivots = canonical_pivots(first["pivots"])
        for (style, variant), row in family.items():
            require(row.get("tip") == first.get("tip") and
                    canonical_pivots(row["pivots"]) == first_pivots and
                    all(row[k] == first[k] for k in ("rate", "first", "last", "markers", "grip",
                                                     "contact")) and
                    row["mask"] == family["realistic", variant]["mask"],
                    "action timing, masks or contact geometry disagree")


def publish(directory: Path, stem: str, source: Path, previous: str, hand: str):
    """Rebind only after the publisher has reordered the head triangles."""
    path = directory / (stem + ".actions.json")
    manifest = directory / (stem + ".body_rig.manifest.json")
    document = read(path)
    require(isinstance(document, dict) and "manifest_sha256" in document, "invalid action schema")
    require(document.pop("manifest_sha256") == previous, "stale action generation")
    require(document == read(source), "compiled action metadata changed")
    document["manifest_sha256"] = digest(manifest)
    validate(document, manifest, hand)
    content = json.dumps(document, separators=(",", ":"), allow_nan=False).encode()
    require(len(content) <= 4 << 20, "action set too large")
    path.write_bytes(content)
    return {"file": path.name, "sha256": digest(path)}
