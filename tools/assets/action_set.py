"""Admission checks shared by the character pack publisher and standalone checker."""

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
    return hashlib.sha256(path.read_bytes()).hexdigest()


def read(path):
    def unique(pairs):
        result = dict(pairs)
        require(len(pairs) == len(result), "duplicate action field")
        return result

    return json.loads(path.read_bytes(), object_pairs_hook=unique)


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


def timeline(row, path):
    first, last, rate = row["first"], row["last"], row["rate"]
    require(all(type(i) is int for i in (first, last, rate)) and
            0 < rate <= 480 and 0 <= first < last <= 28800 and last - first <= 60 * rate,
            "invalid action rate or frame range")
    with path.open("rb") as stream:
        header = stream.read(16)
    require(len(header) == 16, "truncated action clip")
    magic, version, tracks, duration = struct.unpack("<4sIIf", header)
    require(magic == b"LANM" and version in (2, 3) and tracks > 0 and
            math.isfinite(duration) and duration * rate + 0.001 >= last,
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


def validate(document, manifest_path, hand):
    require(set(document) == {"schema", "entries", "manifest_sha256"} and
            document["schema"] == "luminumbra.actions.v1", "invalid action schema")
    require(document["manifest_sha256"] == digest(manifest_path), "stale action generation")
    entries = document["entries"]
    require(isinstance(entries, list) and 0 < len(entries) <= 256, "invalid action entries")
    manifest = json.loads(manifest_path.read_bytes())
    directory = manifest_path.parent
    companion = json.loads(listed(directory, manifest["companion"]).read_bytes())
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
    paths = {}
    families = {}
    for row in entries:
        require(set(row) == FIELDS, "unexpected or missing action fields")
        require(all(identifier(row[k]) for k in ("item", "action")),
                "invalid action id")
        require(row["style"] in STYLES and row["variant"] in VARIANTS,
                "invalid action style or variant")
        require(isinstance(row["clip"], str) and row["clip"], "invalid action clip name")
        name = prefix + row["clip"] + ".lanim"
        require(name in clips, "missing action clip")
        if name not in paths:
            paths[name] = listed(directory, clips[name])
        timeline(row, paths[name])
        curves(row)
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
        for (style, variant), row in family.items():
            require(all(row[k] == first[k] for k in ("rate", "first", "last", "markers", "grip",
                                                     "contact", "pivots")) and
                    row["mask"] == family["realistic", variant]["mask"],
                    "action timing, masks or contact geometry disagree")


def publish(directory: Path, stem: str, source: Path, previous: str, hand: str):
    """Rebind only after the publisher has reordered the head triangles."""
    path = directory / (stem + ".actions.json")
    manifest = directory / (stem + ".body_rig.manifest.json")
    document = read(path)
    require(document.pop("manifest_sha256") == previous, "stale action generation")
    require(document == read(source), "compiled action metadata changed")
    document["manifest_sha256"] = digest(manifest)
    validate(document, manifest, hand)
    content = json.dumps(document, separators=(",", ":"), allow_nan=False).encode()
    require(len(content) <= 4 << 20, "action set too large")
    path.write_bytes(content)
    return {"file": path.name, "sha256": digest(path)}
