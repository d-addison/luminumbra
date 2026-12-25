#!/usr/bin/env python3
"""Admit an exact, independently pinned luminumbra.matlib.v1 directory."""
from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import math
import tarfile
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
if not hasattr(globals().get("__loader__"), "archive"):
    sys.path[:0] = [str(HERE), str(HERE.parent / "blender")]
import physical_materials
from kit_contract import fields, identifier, integer, require
from kit_finish import CLASS_KEY, GRAINS, TABLE, linear, rank

KEY = "luminumbra_matlib"
SCHEMA = "luminumbra.matlib.v1"
LINEAR = tuple(linear(i) for i in range(256))


def read_member(path, size, pin, rule):
    try:
        require(not path.is_symlink() and path.is_file() and path.stat().st_size <= size, rule)
        with path.open("rb") as stream:
            data = stream.read(size + 1)
    except OSError as error:
        raise ValueError(f"{rule}: {path.name}") from error
    require(len(data) <= size and hashlib.sha256(data).hexdigest() == pin, rule)
    return data


def measure(maps, start, count, physical, limits):
    rgb, normal, orm = (maps[key] for key in ("base_color", "normal", "orm"))
    total = 0.
    greens, blues = [0] * 256, [0] * 256
    threshold = limits.get("luminance_when_metallic_above", -1)
    low, high = limits["luminance_min"], limits.get("luminance_max", 1.)
    for i in range(3 * start, 3 * (start + count), 3):
        require(normal[i + 2] >= 128, "matlib.normal")
        metallic = orm[i + 2]
        greens[orm[i + 1]] += 1
        blues[metallic] += 1
        y = .2126 * LINEAR[rgb[i]] + .7152 * LINEAR[rgb[i + 1]] + .0722 * LINEAR[rgb[i + 2]]
        total += y
        if metallic / 255 > threshold:
            require(low - 1e-12 <= y <= high + 1e-12, "matlib.luminance")
    median = (rank(greens, (count + 1) // 2) + rank(greens, count // 2 + 1)) / 2
    require(median >= limits["roughness_median_min"]
            and rank(greens, (5 * count + 99) // 100) >= limits["roughness_p5_min"], "matlib.roughness")
    require(rank(blues, (99 * count + 99) // 100) <= limits.get("metallic_texture_p99_max", 1),
            "matlib.metallic")
    lo, hi = physical["albedo_linear_luminance"]
    require(lo - 1e-7 <= total / count <= hi + 1e-7, "matlib.albedo")


def positive(value):
    if type(value) not in (int, float) or value <= 0:
        return False
    try:
        return math.isfinite(value)
    except OverflowError:
        return False


def load(root, pin, registry):
    root = Path(root)
    raw = read_member(root / "matlib.json", 1 << 20, pin, "matlib.pin")
    doc = physical_materials.strict_loads(raw.decode("utf-8"))
    fields(doc, "schema version edge materials", "matlib.fields")
    require(doc["schema"] == SCHEMA and isinstance(doc["version"], str) and
            re.fullmatch(r"(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}", doc["version"]), "matlib.version")
    edge, rows = doc["edge"], doc["materials"]
    require(integer(edge, 4, 2048) and not edge & (edge - 1) and isinstance(rows, list)
            and 1 <= len(rows) <= 63 and len(rows) * edge * edge <= 1 << 24, "matlib.extent")
    physical = physical_materials.load_registry(Path(registry))
    entries = {}
    names = {"matlib.json"}
    for row in rows:
        require(isinstance(row, dict), "matlib.fields")
        fields(row, "id family finish_class physical_material_id texels_per_m repeat_m maps",
               "matlib.fields", optional=("strips", "macro_amplitude", "grain"))
        require("grain" not in row or row["grain"] in GRAINS, "matlib.grain")
        amplitude = row.get("macro_amplitude", 0)
        require(type(amplitude) in (int, float) and 0 <= amplitude <= 0.5, "matlib.macro_amplitude")
        name = identifier(row["id"], "matlib.id")
        require(not entries or name > next(reversed(entries)), "matlib.id")
        identifier(row["family"], "matlib.family")
        kind = identifier(row["finish_class"], "matlib.finish")
        limits = TABLE["classes"].get(kind, {})
        require("roughness_p5_min" in limits, "matlib.finish")
        material = physical.get(identifier(row["physical_material_id"], "matlib.physical"))
        require(material and not material["transparent"], "matlib.physical")
        density, repeat = row["texels_per_m"], row["repeat_m"]
        require(positive(density) and positive(repeat)
                and abs(float(density) * float(repeat) - edge) <= edge * .01, "matlib.density")
        hashes = row["maps"]
        require(isinstance(hashes, dict), "matlib.map")
        fields(hashes, "base_color normal orm" + (" height" if "height" in hashes else ""), "matlib.map")
        maps = {}
        for role, sha in hashes.items():
            extension, channels = ("r8", 1) if role == "height" else ("rgb8", 3)
            member = f"{name}.{role}.{extension}"
            size = edge * edge * channels
            maps[role] = read_member(root / member, size, sha, "matlib.map")
            require(len(maps[role]) == size, "matlib.map")
            names.add(member)
        if "strips" in row:
            strips = row["strips"]
            require(isinstance(strips, list) and 1 <= len(strips) <= 32, "matlib.strip")
            seen, first = set(), 0
            for strip in strips:
                fields(strip, "id first_row rows", "matlib.strip")
                key = identifier(strip["id"], "matlib.strip")
                require(key not in seen and integer(strip["first_row"], first, first)
                        and integer(strip["rows"], 2, edge - first), "matlib.strip")
                measure(maps, first * edge, strip["rows"] * edge, material, limits)
                first += strip["rows"]
                seen.add(key)
            require(first == edge, "matlib.strip")
        else:
            measure(maps, 0, edge * edge, material, limits)
        entries[name] = row
    require({p.name for p in root.iterdir()} == names, "matlib.inventory")
    return doc["version"], entries


def references(materials):
    return isinstance(materials, list) and any(
        isinstance(m, dict) and isinstance(m.get("extras"), dict)
        and KEY in m["extras"] for m in materials)


def validate_part(validator, materials):
    require(validator.profile == "kit" and validator.matlib is not None, "matlib.required")
    pin, entries = validator.matlib
    doc = validator.document
    require(not any(doc.get(key) for key in ("skins", "animations", "textures", "images",
                                             "extensionsUsed", "extensionsRequired")), "matlib.profile")
    pending = [doc]
    while pending:
        node = pending.pop()
        if isinstance(node, dict):
            require("extensions" not in node, "matlib.profile")
            pending.extend(node.values())
        elif isinstance(node, list):
            pending.extend(node)
    trims = set()
    for index, material in enumerate(materials):
        require(isinstance(material, dict) and isinstance(material.get("name"), str)
                and material["name"] and material["name"] != "glass"
                and not material["name"].startswith("glass_") and material.get("alphaMode", "OPAQUE") == "OPAQUE"
                and material.keys() <= {"name", "extras", "alphaMode"}, "matlib.material")
        extras = material.get("extras")
        fields(extras, f"{CLASS_KEY} {KEY}", "matlib.material")
        ref = extras[KEY]
        require(isinstance(ref, dict) and ref.get("sha256") == pin, "matlib.pin")
        row = entries.get(identifier(ref.get("id"), "matlib.id"))
        require(row, "matlib.id")
        require(extras[CLASS_KEY] == row["finish_class"], "matlib.finish")
        fields(ref, "id sha256" + (" strip" if "strips" in row else ""), "matlib.strip")
        if "strips" in row:
            require(any(ref["strip"] == band["id"] for band in row["strips"]), "matlib.strip")
            trims.add(index)
    for _, _, primitive in validator.mesh_primitives:
        index = primitive.get("material")
        require(integer(index, 0, len(materials) - 1), "matlib.material")
        if index in trims and not validator.findings:
            uvs = validator.read_accessor(primitive["attributes"]["TEXCOORD_0"])
            require(all(0 <= v <= 1 for _, v in uvs), "matlib.uv")


def archive(root, output, *, fixture=False):
    """Pack a previously admitted directory. Return measurements for independent review."""
    import acquire
    tar = io.BytesIO()
    files = []
    with tarfile.open(fileobj=tar, mode="w", format=tarfile.USTAR_FORMAT, encoding="utf-8") as stream:
        for path in sorted(root.iterdir()):
            data = path.read_bytes()
            info = tarfile.TarInfo(path.name)
            info.size = len(data)
            stream.addfile(info, io.BytesIO(data))
            files.append(dict(path=path.name, size=len(data), sha256=hashlib.sha256(data).hexdigest()))
    version = json.loads((root / "matlib.json").read_bytes())["version"]
    url = ("fixture:matlib-seed" if fixture else acquire.matlib_url(version))
    with output.open("xb") as stream:
        with gzip.GzipFile(filename="", fileobj=stream, mode="wb", compresslevel=0, mtime=0) as zipped:
            zipped.write(tar.getbuffer())
    packed = output.read_bytes()
    return dict(kind=SCHEMA, version=version, files=files,
                install_dir=("build/matlib-seed" if fixture else f"game-assets/matlib/{version}"),
                archive=dict(url=url, size=len(packed), uncompressed_size=tar.tell(),
                             sha256=hashlib.sha256(packed).hexdigest()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("sha256")
    parser.add_argument("registry", type=Path)
    parser.add_argument("--pack", type=Path, help="write a new release candidate tar.gz")
    args = parser.parse_args()
    try:
        version, entries = load(args.directory, args.sha256, args.registry)
        if args.pack:
            print(json.dumps(archive(args.directory, args.pack), indent=2))
        else:
            print(f"Verified {version} with {len(entries)} materials")
    except (OSError, ValueError, RecursionError) as error:
        sys.exit(f"Library refused: {error}")
