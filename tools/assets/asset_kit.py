#!/usr/bin/env python3
"""Validate a luminumbra asset kit manifest (v1 and v2) offline.

Mirrors LoadParts and LoadAssetKit in src/luminumbra_client/app/WorldContentKit.cpp: the
same closed field sets, identifier rules, limits and refusal messages, so a kit that passes
here passes the engine loader's manifest checks. Biome binding needs the atlas and is left to
the engine. Standard library only.

Usage:
    asset_kit.py MANIFEST.json [--admission POLICY] [--glb-dir DIR]
                 [--materials FILE] [--variations FILE]
    asset_kit.py --merge BUNDLE1.json BUNDLE2.json ... [--materials ...]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
import warnings
from collections import Counter
from pathlib import Path
from typing import Any

if not hasattr(globals().get("__loader__"), "archive"):
    sys.path[:0] = [str(Path(__file__).resolve().parent), str(Path(__file__).resolve().parents[1] / "blender")]
import kit_contract  # noqa: E402
from kit_contract import detail_budget, valid_deviation
import physical_materials  # noqa: E402

SCHEMA_V1 = "luminumbra.asset_kit.v1"
SCHEMA_V2 = "luminumbra.asset_kit.v2"
ID_RE = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
SLOT_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")
SEGMENT_RE = re.compile(r"^[a-z0-9][a-z0-9_.-]{0,63}$")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")

COORDINATE_LIMIT = 100.0
FRAME_TOLERANCE = 1e-4
MIN_LENGTH = 1e-3
MIN_FOOTPRINT_AREA = 1e-6
MIN_HULL_VOLUME = 1e-9
POINT_EPSILON = 1e-9
MAX_BUNDLES = 16
ADMISSIONS = ("mod", "first-party", "official-server-list")
UNTINTED_PART_LIMIT = 4
LOD4_MAX_TRIANGLES = 600
MAX_FOOTPRINT_VERTICES = 32
MAX_PROXIES = 8
MAX_HULL_POINTS = 32
MAX_SOCKETS = 16
MAX_MATERIAL_SLOTS = 16
MAX_MASS_GRAMS = 10_000_000
MAX_CONTAINER_BYTES = 16 * 1024
MAX_FRACTURE_BYTES = 256 * 1024

V1_MANIFEST_KEYS = ("schema", "kit_id", "material_version", "acoustic_version", "glbs", "parts")
PROP_KEYS = (
    "bench_frame", "item_origin", "footprint", "contact_centroid", "support_normal", "mass_g",
    "material_id", "proxies", "sockets",
)
VARIATION_LIMITS = {"tint": 0.25, "dirt": 1, "edge_wear": 1}
PROP_OPTIONAL = ("material_slots", "fracture", "container", "morph", "variation")


class KitError(ValueError):
    """Raised on the first violation, with the loader's wording."""


def require(condition: bool, message: str) -> None:
    if not condition:
        raise KitError(message)


def fields(obj: Any, keys: tuple[str, ...], optional: tuple[str, ...] = ()) -> None:
    require(isinstance(obj, dict), "unexpected kit fields")
    if not optional:
        require(len(obj) == len(keys), "unexpected kit fields")  # The loader checks the count first.
    for key in keys:
        require(key in obj, f"missing field {key}")
    require(all(key in keys or key in optional for key in obj), "unexpected kit fields")


def is_unsigned(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def identifier(value: Any) -> bool:
    return isinstance(value, str) and ID_RE.fullmatch(value) is not None


def ident(obj: dict, field: str) -> str:
    value = obj[field]
    require(identifier(value), f"invalid {field}")
    return value


def glb_path(path: Any) -> bool:
    if not isinstance(path, str) or len(path) > 255 or not path.endswith(".glb"):
        return False
    segments = path.split("/")
    if len(segments) > 8:
        return False
    *directories, name = segments
    return identifier(name[:-4]) and all(SEGMENT_RE.fullmatch(d) for d in directories)


def number(value: Any, lo: float, hi: float, what: str) -> float:
    require(isinstance(value, (int, float)) and not isinstance(value, bool), f"{what} must be a number")
    require(math.isfinite(value) and lo <= value <= hi, f"{what} out of range")
    return float(value)


def vec3(value: Any, lo: float, hi: float, what: str) -> tuple[float, float, float]:
    require(isinstance(value, list) and len(value) == 3, f"{what} must have 3 numbers")
    return tuple(number(v, lo, hi, what) for v in value)  # type: ignore[return-value]


def dot(a, b) -> float:
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def frame(obj: dict, what: str) -> None:
    vec3(obj["origin"], -COORDINATE_LIMIT, COORDINATE_LIMIT, what)
    axes = obj["axes"]
    require(isinstance(axes, list) and len(axes) == 3, f"{what} needs 3 axes")
    basis = [vec3(axis, -1.0, 1.0, what) for axis in axes]
    for i in range(3):
        require(abs(dot(basis[i], basis[i]) - 1.0) <= FRAME_TOLERANCE, f"{what} axis is not unit length")
        for j in range(i + 1, 3):
            require(abs(dot(basis[i], basis[j])) <= FRAME_TOLERANCE, f"{what} axes are not orthogonal")
    require(dot(cross(basis[0], basis[1]), basis[2]) >= 1.0 - FRAME_TOLERANCE, f"{what} is not right-handed")


def turn(a, b, c) -> float:
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])


def between(a, b, p) -> bool:
    return min(a[0], b[0]) <= p[0] <= max(a[0], b[0]) and min(a[1], b[1]) <= p[1] <= max(a[1], b[1])


def segments_meet(a, b, c, d) -> bool:
    d1, d2, d3, d4 = turn(a, b, c), turn(a, b, d), turn(c, d, a), turn(c, d, b)
    if ((d1 > 0 and d2 < 0) or (d1 < 0 and d2 > 0)) and ((d3 > 0 and d4 < 0) or (d3 < 0 and d4 > 0)):
        return True
    return ((d1 == 0 and between(a, b, c)) or (d2 == 0 and between(a, b, d))
            or (d3 == 0 and between(c, d, a)) or (d4 == 0 and between(c, d, b)))


def convex_hull(points: list[tuple[float, float]]) -> list[tuple[float, float]]:
    points = sorted(points)
    hull: list[tuple[float, float]] = []
    for _ in range(2):
        start = len(hull)
        for point in points:
            while len(hull) >= start + 2 and turn(hull[-2], hull[-1], point) <= 0:
                hull.pop()
            hull.append(point)
        hull.pop()
        points.reverse()
    return hull


def check_footprint(footprint: Any, centroid: Any) -> None:
    require(isinstance(footprint, list) and 3 <= len(footprint) <= MAX_FOOTPRINT_VERTICES,
            "footprint needs 3 to 32 vertices")
    poly = []
    for vertex in footprint:
        require(isinstance(vertex, list) and len(vertex) == 2, "footprint vertex must have 2 numbers")
        poly.append((number(vertex[0], -COORDINATE_LIMIT, COORDINATE_LIMIT, "footprint"),
                     number(vertex[1], -COORDINATE_LIMIT, COORDINATE_LIMIT, "footprint")))
    n = len(poly)
    area2 = 0.0
    for i in range(n):
        a, b = poly[i], poly[(i + 1) % n]
        require(math.hypot(b[0] - a[0], b[1] - a[1]) >= MIN_LENGTH, "footprint edge too short")
        area2 += a[0] * b[1] - b[0] * a[1]
    require(area2 * 0.5 >= MIN_FOOTPRINT_AREA, "footprint must have positive area (x,z shoelace)")
    for i in range(n):
        for j in range(i + 1, n):
            if j == i + 1 or (i == 0 and j == n - 1):
                continue
            require(not segments_meet(poly[i], poly[(i + 1) % n], poly[j], poly[(j + 1) % n]),
                    "footprint polygon self-intersects")
    require(isinstance(centroid, list) and len(centroid) == 2, "contact_centroid needs 2 numbers")
    point = (number(centroid[0], -COORDINATE_LIMIT, COORDINATE_LIMIT, "contact_centroid"),
             number(centroid[1], -COORDINATE_LIMIT, COORDINATE_LIMIT, "contact_centroid"))
    hull = convex_hull(poly)
    for i in range(len(hull)):
        require(turn(hull[i], hull[(i + 1) % len(hull)], point) >= -POINT_EPSILON,
                "contact_centroid lies outside the footprint hull")


def check_proxy(value: Any) -> None:
    require(isinstance(value, dict) and isinstance(value.get("shape"), str), "proxy needs a shape")
    shape = value["shape"]
    half = COORDINATE_LIMIT / 2
    if shape == "box":
        fields(value, ("shape", "center", "half_extents"))
        vec3(value["center"], -COORDINATE_LIMIT, COORDINATE_LIMIT, "proxy center")
        vec3(value["half_extents"], MIN_LENGTH, half, "half_extents")
    elif shape == "sphere":
        fields(value, ("shape", "center", "radius"))
        vec3(value["center"], -COORDINATE_LIMIT, COORDINATE_LIMIT, "proxy center")
        number(value["radius"], MIN_LENGTH, half, "radius")
    elif shape == "capsule":
        fields(value, ("shape", "center", "radius", "half_height"))
        vec3(value["center"], -COORDINATE_LIMIT, COORDINATE_LIMIT, "proxy center")
        number(value["radius"], MIN_LENGTH, half, "radius")
        number(value["half_height"], MIN_LENGTH, half, "half_height")
    elif shape == "hull":
        fields(value, ("shape", "points"))
        raw = value["points"]
        require(isinstance(raw, list) and 4 <= len(raw) <= MAX_HULL_POINTS, "hull needs 4 to 32 points")
        points = [vec3(p, -COORDINATE_LIMIT, COORDINATE_LIMIT, "hull point") for p in raw]
        for i in range(len(points)):
            for j in range(i + 1, len(points)):
                delta = sub(points[i], points[j])
                require(dot(delta, delta) > 1e-12, "hull has duplicate points")
        p0 = points[0]

        def farthest(metric) -> tuple[float, float, float]:
            best = 0
            for i in range(1, len(points)):
                if metric(points[i]) > metric(points[best]):
                    best = i
            return points[best]

        p1 = farthest(lambda p: dot(sub(p, p0), sub(p, p0)))
        edge = sub(p1, p0)
        p2 = farthest(lambda p: dot(cross(edge, sub(p, p0)), cross(edge, sub(p, p0))))
        normal = cross(edge, sub(p2, p0))
        volume = max(abs(dot(normal, sub(p, p0))) / 6.0 for p in points)
        require(volume >= MIN_HULL_VOLUME, "hull is degenerate")
    else:
        raise KitError(f"unknown proxy shape {shape}")


def known_material(value: Any, materials: set[str] | None, what: str) -> str:
    require(isinstance(value, str), f"{what} must be a string")
    require(identifier(value), f"invalid {what}")
    require(materials is not None, "prop parts need a physical material registry")
    require(value in materials, f"unknown physical material {value}")  # type: ignore[operator]
    return value


def check_prop(value: Any, materials: set[str] | None, files: set[str]) -> str:
    """Validate one prop object; returns its fracture GLB key or an empty string."""
    fields(value, PROP_KEYS, PROP_OPTIONAL)
    if "variation" in value:
        ranges = value["variation"]
        fields(ranges, (), tuple(VARIATION_LIMITS))
        for key, maximum in VARIATION_LIMITS.items():
            if key in ranges:
                number(ranges[key], 0, maximum, key)
    bench = value["bench_frame"]
    fields(bench, ("origin", "axes"))
    frame(bench, "bench_frame")
    vec3(value["item_origin"], -COORDINATE_LIMIT, COORDINATE_LIMIT, "item_origin")
    check_footprint(value["footprint"], value["contact_centroid"])
    normal = vec3(value["support_normal"], -1.0, 1.0, "support_normal")
    require(abs(dot(normal, normal) - 1.0) <= FRAME_TOLERANCE, "support_normal is not unit length")
    mass = value["mass_g"]
    require(is_unsigned(mass) and 1 <= mass <= MAX_MASS_GRAMS, "mass_g out of range")
    known_material(value["material_id"], materials, "material_id")
    if "material_slots" in value:
        slots = value["material_slots"]
        require(isinstance(slots, dict) and 1 <= len(slots) <= MAX_MATERIAL_SLOTS,
                "material_slots needs 1 to 16 entries")
        for slot, material in slots.items():
            require(SLOT_RE.fullmatch(slot) is not None, f"invalid material slot {slot}")
            known_material(material, materials, "material slot")
    proxies = value["proxies"]
    require(isinstance(proxies, list) and 1 <= len(proxies) <= MAX_PROXIES, "proxies needs 1 to 8 shapes")
    for proxy in proxies:
        check_proxy(proxy)
    sockets = value["sockets"]
    require(isinstance(sockets, list) and len(sockets) <= MAX_SOCKETS, "too many sockets")
    names: set[str] = set()
    for socket in sockets:
        fields(socket, ("name", "origin", "axes"))
        name = ident(socket, "name")
        frame(socket, "socket")
        require(name not in names, f"duplicate socket {name}")
        names.add(name)
    fracture = ""
    if "fracture" in value:
        fracture = value["fracture"]
        require(isinstance(fracture, str) and fracture in files, "unresolved fracture GLB")
    if "container" in value:
        container = value["container"]
        require(isinstance(container, dict), "container must be an object")
        dumped = json.dumps(container, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
        require(len(dumped.encode("utf-8")) <= MAX_CONTAINER_BYTES, "container too large")
    if "morph" in value:
        require(isinstance(value["morph"], bool), "morph must be a boolean")
    return fracture


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def check_fracture_bytes(name: str, data: bytes, pin: str, glb_digest: str) -> None:
    require(0 < len(data) <= MAX_FRACTURE_BYTES and sha256_hex(data) == pin,
            f"fracture sidecar digest mismatch {name}")
    try:
        sidecar = physical_materials.strict_loads(data.decode("utf-8"))
    except (ValueError, RecursionError) as error:
        raise KitError(f"invalid fracture sidecar {name}") from error
    require(isinstance(sidecar, dict) and sidecar.get("schema") == "luminumbra.fracture.v1"
            and sidecar.get("glb_sha256") == glb_digest, f"invalid fracture sidecar {name}")


def check_detail(part, level, triangles, edge):
    caps, limit = detail_budget(part)
    where = f"{part['id']} LOD{level}"
    if part["kind"] == "prop" or level == 4:
        require(triangles <= caps[level] and (level != 4 or triangles > 0),
                f"triangle budget exceeded {where} limit {caps[level]}")
    if limit is not None:
        require(edge <= limit, f"texture budget exceeded {where} limit {limit}")


def report_variety(messages, admission, warning_sink=None):
    require(admission in ADMISSIONS, "invalid kit admission")
    if messages and admission != "mod":
        raise KitError("\n".join(messages))
    if warning_sink is not None:
        warning_sink.extend(messages)
    else:
        for message in messages:
            warnings.warn(message, stacklevel=3)


STAGE_LIMITS = {
    "sprout": (1200, 1),
    "young": (4000, 2),
    "adult": (12000, 4),
    "old": (10000, 4),
    "dead": (6000, 3),
}


def check_lods(lods, part_id, v2, file_names, used, lod_files):
    require(isinstance(lods, list) and 1 <= len(lods) <= (5 if v2 else 4),
            f"invalid LOD count {part_id}")
    previous = 0
    seen: list[str] = []
    for lod in lods:
        require(not isinstance(lod, dict) or "sound_id" not in lod,
                f"per-LOD sound change {part_id}")
        fields(lod, ("level", "glb"), ("max_deviation_m",) if v2 else ())
        require(is_unsigned(lod["level"]) and lod["level"] == len(seen),
                f"non-contiguous LOD {part_id}")
        if "max_deviation_m" in lod:
            require(valid_deviation(lod["max_deviation_m"], previous),
                    f"invalid max_deviation_m {part_id} LOD{len(seen)}")
            previous = lod["max_deviation_m"]
        name = lod["glb"]
        require(isinstance(name, str), "unresolved GLB")
        require(name in file_names, f"unresolved GLB {name}")
        require(name not in seen, f"repeated LOD file {part_id}")
        seen.append(name)
        used.add(name)
        lod_files.add(name)
    return seen


def check_growth(part, file_names, used, lod_files):
    growth = part["plant_growth"]
    fields(growth, ("schema", "root", "up", "texture_page", "grows", "stages"))
    require(growth["schema"] == "luminumbra.plant_growth.v1", "invalid plant_growth schema")
    vec3(growth["root"], 0, 0, "plant root")
    require(growth["up"] == "+Y", "invalid plant up")
    ident(growth, "texture_page")
    require(isinstance(growth["grows"], bool), "grows must be a boolean")
    stages = growth["stages"]
    require(isinstance(stages, list) and len(stages) == len(STAGE_LIMITS),
            "expected five plant stages")
    seen = set()
    for name, row in zip(STAGE_LIMITS, stages):
        fields(row, ("stage", "lods"), ("closeup_triangles", "closeup_reason"))
        require(row["stage"] == name, f"expected plant stage {name}")
        if "closeup_triangles" in row or "closeup_reason" in row:
            require(name in ("adult", "old"), "closeup requires adult or old")
            cap = row.get("closeup_triangles")
            require(is_unsigned(cap) and 1 <= cap <= 20000, "invalid closeup_triangles")
            reason = row.get("closeup_reason")
            require(isinstance(reason, str) and reason.strip(" \t\r\n\f\v"),
                    "invalid closeup_reason")
        keys = check_lods(row["lods"], f"{part['id']} {name}", True, file_names, used, lod_files)
        require(len(keys) == len(part["lods"]), f"plant LOD count mismatch {name}")
        if name == "adult":
            require(row["lods"] == part["lods"], "adult LOD mismatch")
        require(seen.isdisjoint(keys), f"repeated plant GLB {name}")
        seen.update(keys)


def part_files(part):
    for row in part.get("plant_growth", {}).get("stages", [part]):
        for lod in row["lods"]:
            yield lod["glb"], lod["level"]
    fracture = part.get("prop", {}).get("fracture")
    if fracture:
        yield fracture, None


def plant_members(parts):
    """Return the declaration for each stage GLB and reject incompatible shared uses."""
    if not any("plant_growth" in part for part in parts):
        return {}
    plants = {}
    ordinary = set()
    for part in parts:
        growth = part.get("plant_growth")
        for name, _ in part_files(part):
            if growth is None:
                ordinary.add(name)
            else:
                require(plants.setdefault(name, growth["grows"]) == growth["grows"],
                        f"{name}: plant.order_forbidden")
    for name in sorted(ordinary.intersection(plants)):
        require(not plants[name], f"{name}: plant.order_forbidden")
    return plants


def has_growth_order(doc):
    return any("_GROWTH_ORDER" in row.get("attributes", {})
               for mesh in doc.get("meshes", []) for row in mesh.get("primitives", []))


def library_usage(parts, slots, library):
    """Join physical slots and count each untinted material once per part across strips and LODs."""
    counts = Counter()
    for part in parts:
        untinted = set()
        for name, level in part_files(part):
            for row in slots.get(name, ()):
                key = row["extras"]["luminumbra_matlib"]["id"]
                material = library[1][key]
                if part["kind"] == "prop" and level is not None:
                    prop = part["prop"]
                    require(not prop.get("morph"), "matlib.profile")
                    target = prop.get("material_slots", {}).get(row["name"], prop["material_id"])
                    require(material["physical_material_id"] == target,
                            f"matlib.physical {name} {row['name']}")
                if not material.get("macro_amplitude", 0):
                    untinted.add(key)
        counts.update(untinted)
    return counts


def material_warnings(counts):
    return [f"material {name} shared by {count} parts needs macro tint"
            for name, count in sorted(counts.items()) if count > UNTINTED_PART_LIMIT]


def check_plant_members(parts, read, library, warning_sink, *, processor=None):
    """Check each use against its stage budget even when variants share a member."""
    from kit_geometry import plant_matches, plant_model

    models = {}

    def load(name, growth, byte_limit, where):
        key = name, growth["grows"], growth["texture_page"]
        cached = models.get(key)
        data = None if cached else read(name)
        size = cached[1] if cached else len(data)
        if byte_limit is not None:
            require(size <= byte_limit, f"byte budget exceeded {where} limit {byte_limit}")
        if cached:
            return cached[0]
        try:
            model = plant_model(name, data, growth, library, processor=processor)
        except kit_contract.Refusal as error:
            raise KitError(f"{name}: {error.rule}") from error
        except (KeyError, IndexError, TypeError, ValueError, AttributeError,
                OverflowError, RecursionError) as error:
            raise KitError(f"invalid detail GLB {name}") from error
        models[key] = model, size
        return model

    for part in parts:
        if "plant_growth" not in part:
            continue
        growth = part["plant_growth"]
        reference = None
        previous = {}
        for stage in growth["stages"]:
            label = stage["stage"]
            normal, mib = STAGE_LIMITS[label]
            byte_limit = (6 if "closeup_triangles" in stage else mib) * kit_contract.MIB
            caps = (stage.get("closeup_triangles", normal), normal * 60 // 100,
                    normal * 35 // 100, normal * 20 // 100, LOD4_MAX_TRIANGLES)
            for lod in stage["lods"]:
                name, level = lod["glb"], lod["level"]
                where = f"{part['id']} {label} LOD{level}"
                model = load(name, growth, byte_limit if level == 0 else None, where)
                cap = caps[level]
                require(0 < model.triangles <= cap,
                        f"triangle budget exceeded {where} limit {cap}")
                check_detail(part, level, model.triangles, model.edge)
                if reference is None:
                    reference = model
                require(model.slots == reference.slots, f"plant material slots mismatch {where}")
                require(model.page == reference.page, f"plant texture page mismatch {where}")
                if growth["grows"] and level in previous:
                    if not plant_matches(previous[level], model.initial):
                        warning_sink.append(f"plant initial bounds differ by over 25% {where}")
                previous[level] = model.finished
    return {key[0]: model for key, (model, _) in models.items()}


def check_library_parts(parts, glbs, library, v2, warning_sink=None, *, processor=None):
    """Join each library slot to the owning prop, once per LOD, after inventory checks."""
    from kit_geometry import indexed_triangles, texture_edge

    advisories = []
    plants = check_plant_members(parts, glbs.__getitem__, library, advisories, processor=processor)
    cache = {name: model.library_rows for name, model in plants.items()}
    measurements = {name: (model.triangles, model.edge) for name, model in plants.items()}
    wind_glbs = set(plants)
    for part in parts:
        if "plant_growth" in part:
            continue
        for name, level in part_files(part):
            if name not in cache:
                data = glbs[name]
                cache[name] = []
                # Keep the byte-only inventory API for legacy opaque test members.
                if not data.startswith(b"glTF"):
                    continue
                import matlib
                from validate_glb import Validator, parse_glb_bytes
                # The inventory pins the encoded bytes. Only mixed deliveries need
                # kit decoding here, after the stages passed their own buffer checks.
                doc, binary = parse_glb_bytes(data, kit=bool(plants), processor=processor)
                require(not has_growth_order(doc), f"{name}: plant.order_forbidden")
                rows = doc.get("materials", [])
                bound = matlib.references(rows)
                has_custom_attr = any(
                    key.startswith("_") for mesh in doc.get("meshes", [])
                    for row in mesh.get("primitives", []) for key in row.get("attributes", {})
                )
                extras = doc["asset"].get("extras")
                body = (isinstance(extras, dict) and "body_role" in extras) or any(
                    isinstance(mesh.get("extras"), dict) and "body_lod" in mesh["extras"]
                    for mesh in doc.get("meshes", [])
                )
                if bound or (level is not None and has_custom_attr) or body:
                    validator = Validator(Path(name), doc, binary, "kit", library,
                                          processor=processor)
                    validator.validate()
                    if validator.findings:
                        raise KitError(f"{name}: {validator.findings[0]['rule_id']}")
                    if validator.has_wind:
                        wind_glbs.add(name)
                    if bound:
                        cache[name] = rows
                if v2 and level is not None:
                    try:
                        measurements[name] = indexed_triangles(doc), texture_edge(doc, binary)
                    except (KeyError, IndexError, TypeError, ValueError, AttributeError) as error:
                        raise KitError(f"invalid detail GLB {name}") from error
            if name in measurements:
                check_detail(part, level, *measurements[name])

    if wind_glbs:
        from validate_glb import validate_wind_lods
        try:
            validate_wind_lods(parts, wind_glbs)
        except ValueError as error:
            raise KitError(str(error)) from error
    if warning_sink is not None:
        warning_sink.extend(advisories)
    else:
        for message in advisories:
            warnings.warn(message, stacklevel=3)
    return library_usage(parts, cache, library)


def load_manifest(
    manifest: Any,
    glbs: dict[str, bytes] | None = None,
    materials: set[str] | None = None,
    library=None,
    *,
    strict: bool = False,
    admission: str = "mod",
    warning_sink: list[str] | None = None,
    processor: Path | None = None,
) -> dict[str, Any]:
    """Validate a parsed manifest. Returns a summary used by the bundle merge.

    When glbs is None the file inventory is checked for shape only (digests are well formed);
    otherwise the supplied bytes must match the manifest inventory exactly.
    """
    v2 = isinstance(manifest, dict) and manifest.get("schema") == SCHEMA_V2
    if v2:
        fields(manifest, V1_MANIFEST_KEYS, ("bundle", "species_variants", "fracture_sidecars", "tree_species"))
    else:
        fields(manifest, V1_MANIFEST_KEYS)
    require(v2 or manifest["schema"] == SCHEMA_V1, "unsupported kit schema")
    kit_id = ident(manifest, "kit_id")
    for key in ("material_version", "acoustic_version"):
        value = manifest[key]
        require(is_unsigned(value) and value == 1,
                "unsupported material version" if key == "material_version" else "unsupported acoustic version")
    bundle = {"index": 0, "count": 1}
    if "bundle" in manifest:
        record = manifest["bundle"]
        fields(record, ("index", "count"))
        index, count = record["index"], record["count"]
        require(is_unsigned(index) and is_unsigned(count) and 1 <= count <= MAX_BUNDLES and index < count,
                "invalid bundle record")
        bundle = {"index": index, "count": count}

    files = manifest["glbs"]
    require(isinstance(files, dict) and files, "GLB inventory mismatch")
    sidecars = manifest.get("fracture_sidecars", {})
    require(isinstance(sidecars, dict), "fracture sidecar inventory mismatch")
    if glbs is not None:
        require(len(files) + len(sidecars) == len(glbs), "GLB inventory mismatch")
    for name, digest in files.items():
        require(glb_path(name), f"invalid GLB name {name}")
        if glbs is None:
            require(isinstance(digest, str) and SHA_RE.fullmatch(digest) is not None, f"GLB digest mismatch {name}")
        else:
            data = glbs.get(name)
            require(data is not None and len(data) > 0 and digest == sha256_hex(data), f"GLB digest mismatch {name}")
    file_names = set(files)

    parts = manifest["parts"]
    require(isinstance(parts, list) and parts, "expected kit parts")
    sounds: set[str] = set()
    used: set[str] = set()
    lod_files: set[str] = set()
    fracture_files: set[str] = set()
    summary_parts: dict[str, str] = {}
    for part in parts:
        is_prop = (v2 and isinstance(part, dict) and part.get("kind") == "prop")
        if is_prop:
            require("prop" in part, "unexpected kit fields")
            fields(part, ("id", "kind", "lods", "prop"), ("detail_role", "detail_tier"))
        elif v2 and isinstance(part, dict) and "plant_growth" in part:
            fields(part, ("id", "kind", "sound_id", "lods", "plant_growth"))
            require(part["kind"] == "scatter", "plant_growth requires scatter")
        else:
            fields(part, ("id", "kind", "sound_id", "lods"))
        part_id = ident(part, "id")
        kind = ident(part, "kind")
        sound = "" if is_prop else ident(part, "sound_id")
        require(is_prop or kind in ("surface", "scatter"), f"unknown part kind {part_id}")
        if is_prop:
            require(part.get("detail_role", "placed") in ("placed", "held"), f"invalid detail_role {part_id}")
            require(part.get("detail_tier", "default") in ("default", "hero"), f"invalid detail_tier {part_id}")
        else:
            require(sound not in sounds, f"duplicate sound_id {sound}")
            sounds.add(sound)
        lods = part["lods"]
        check_lods(lods, part_id, v2, file_names, used, lod_files)
        if "plant_growth" in part:
            check_growth(part, file_names, used, lod_files)
        if is_prop:
            fracture = check_prop(part["prop"], materials, file_names)
            require(len(lods) < 5 or not part["prop"].get("morph"), f"invalid LOD count {part_id}")
            if fracture:
                require(fracture not in fracture_files, f"fracture GLB shared by two parts {fracture}")
                fracture_files.add(fracture)
                used.add(fracture)
        require(part_id not in summary_parts, f"duplicate part {part_id}")
        summary_parts[part_id] = sound
    for name in sorted(fracture_files):
        require(name not in lod_files, f"fracture GLB is also a LOD {name}")
    require(len(used) == len(files), "unused GLB")
    plant_members(parts)
    require(len(sidecars) == len(fracture_files), "fracture sidecar inventory mismatch")
    for glb in sorted(fracture_files):
        name = glb[:-4] + ".fracture.json"
        pin = sidecars.get(name)
        require(len(name) <= 255 and isinstance(pin, str), f"fracture sidecar pin missing {name}")
        require(SHA_RE.fullmatch(pin) is not None, f"invalid fracture sidecar pin {name}")
        if glbs is not None:
            check_fracture_bytes(name, glbs.get(name, b""), pin, files[glb])
    counts = Counter()
    if glbs is not None:
        counts = check_library_parts(parts, glbs, library, v2, warning_sink, processor=processor)
    try:
        messages = kit_contract.variant_warnings(manifest, strict)
    except kit_contract.Refusal as error:
        raise KitError(error.where["reason"]) from error
    if any("plant_growth" in part for part in parts):
        trees = {key for anchor in manifest.get("tree_species", [])
                 for key in manifest["species_variants"][anchor]}
        for part in parts:
            for row in part.get("plant_growth", {}).get("stages", []):
                require("closeup_triangles" not in row or part["id"] in trees,
                        "closeup requires tree_species")
    if bundle["count"] == 1:
        messages.extend(material_warnings(counts))
    report_variety(messages, admission, warning_sink)
    groups = manifest.get("species_variants", {})
    return {"schema": 2 if v2 else 1, "kit_id": kit_id, "bundle": bundle,
            "admission": admission, "untinted": counts,
            "tree_species": manifest.get("tree_species", list(groups)),
            "glbs": dict(files), "fracture_sidecars": dict(sidecars),
            "parts": summary_parts, "species_variants": groups}


def merge_bundles(summaries: list[dict[str, Any]]) -> dict[str, Any]:
    """Merge the summaries of every bundle of one split kit (mirrors MergeKitBundles)."""
    require(bool(summaries), "no bundles to merge")
    first = summaries[0]
    require(first["schema"] == 2, "only v2 kits can be split")
    require(len(summaries) == first["bundle"]["count"], "bundle count mismatch")
    indices: set[int] = set()
    merged: dict[str, Any] = {"schema": 2, "kit_id": first["kit_id"], "bundle": {"index": 0, "count": 1},
                              "admission": first["admission"], "untinted": Counter(),
                              "glbs": {}, "fracture_sidecars": {}, "parts": {}, "species_variants": {}, "tree_species": []}
    sounds: set[str] = set()
    for bundle in summaries:
        require(bundle["admission"] == first["admission"], "bundle admission mismatch")
        require(bundle["kit_id"] == first["kit_id"], "bundle kit_id mismatch")
        require(bundle["schema"] == 2 and bundle["bundle"]["count"] == first["bundle"]["count"],
                "bundle count mismatch")
        require(bundle["bundle"]["index"] not in indices, "duplicate bundle index")
        indices.add(bundle["bundle"]["index"])
        for name, digest in bundle["glbs"].items():
            require(merged["glbs"].setdefault(name, digest) == digest, f"bundle GLB digest conflict {name}")
        for name, digest in bundle["fracture_sidecars"].items():
            require(merged["fracture_sidecars"].setdefault(name, digest) == digest,
                    f"bundle fracture sidecar digest conflict {name}")
        for part_id, sound in bundle["parts"].items():
            require(part_id not in merged["parts"], f"duplicate part {part_id}")
            merged["parts"][part_id] = sound
            if sound:
                require(sound not in sounds, f"duplicate sound_id {sound}")
                sounds.add(sound)
        merged["species_variants"].update(bundle["species_variants"])
        merged["tree_species"].extend(bundle["tree_species"])
        merged["untinted"].update(bundle["untinted"])
    require(indices == set(range(first["bundle"]["count"])), "missing bundle index")
    if len(summaries) > 1:
        report_variety(material_warnings(merged["untinted"]), merged["admission"])
    return merged


VARIATION_GROUPS = ("cover", "canopy", "vignette_slots", "loot", "soundscape")


def _variation_json(text: str) -> Any:
    def unique(pairs):
        result = {}
        for key, value in pairs:
            require(key not in result, f"duplicate JSON key {key}")
            result[key] = value
        return result

    def finite(token):
        value = float(token)
        require(math.isfinite(value), "invalid variation JSON")
        return value

    def check_tree(value, depth=0):
        require(depth <= 32, "kit JSON nesting exceeds limit")
        if isinstance(value, dict):
            for key, child in value.items():
                key.encode("utf-8")
                check_tree(child, depth + 1)
        elif isinstance(value, list):
            for child in value:
                check_tree(child, depth + 1)
        elif isinstance(value, str):
            value.encode("utf-8")

    require("\x00" not in text, "embedded zero byte in kit JSON")
    try:
        data = json.loads(text.removeprefix("\ufeff"), object_pairs_hook=unique,
                          parse_int=finite, parse_float=finite, parse_constant=finite)
        check_tree(data)
        return data
    except RecursionError as error:
        raise KitError("kit JSON nesting exceeds limit") from error
    except (json.JSONDecodeError, UnicodeError) as error:
        raise KitError("invalid variation JSON") from error


def _check_variation(row: dict, parts: dict) -> None:
    pool = row["pool"]
    require(isinstance(pool, list) and pool, "expected variation pool")
    seen = set()
    total = 0.0
    for entry in pool:
        fields(entry, ("part", "weight"))
        part = ident(entry, "part")
        require(part in parts, f"unknown variation part {part}")
        require(part not in seen, f"duplicate variation part {part}")
        seen.add(part)
        total += number(entry["weight"], 0, sys.float_info.max, "variation weight")
        require(math.isfinite(total), "variation weight overflow")
    require(total > 0, "zero variation weight total")
    tint = row["tint_ramp"]
    require(isinstance(tint, list) and len(tint) == 2, "tint_ramp needs 2 colors")
    for color in tint:
        vec3(color, 0, 1, "tint_ramp")
    for key, lo, hi in (("wear_range", 0, 1), ("scale_range", 0.01, 10)):
        bounds = row[key]
        require(isinstance(bounds, list) and len(bounds) == 2, f"{key} needs 2 numbers")
        low, high = (number(v, lo, hi, key) for v in bounds)
        require(low <= high, f"{key} is reversed")
    season = row["season_ramp"]
    require(isinstance(season, list) and len(season) == 4, "season_ramp needs 4 numbers")
    for sample in season:
        number(sample, 0, 1, "season_ramp")


def variation_warnings(variations):
    messages = []
    counts = {name: sum(entry["weight"] > 0 for entry in row["pool"])
              for name, row in variations["sets"].items()}
    for group, minimum in (("cover", 2), ("canopy", 3), ("vignette_slots", 2)):
        for key, row in variations[group].items():
            if counts[row["id"]] < minimum:
                messages.append(f"{group} {key} needs at least {minimum} positive weights")
    for name, row in sorted(variations["sets"].items()):
        total = 0.0
        for entry in row["pool"]:
            total += entry["weight"]
        for entry in row["pool"]:
            share = entry["weight"] / total
            if share > 0.6:
                percent = int(share * 100 + 0.5)
                detail = f" (about {percent}%)" if percent > 60 else ""
                messages.append(
                    f"pool {name} part {entry['part']} exceeds 60% of total weight{detail}"
                )
    return messages


def load_variation_sets(kit: dict, text: str, *, warning_sink=None) -> dict[str, dict]:
    """Resolve a sidecar against a load_manifest or merge_bundles summary."""
    require(kit["bundle"]["count"] == 1, "merge bundles before variation binding")
    data = _variation_json(text)
    fields(data, ("schema", "kit_id", "sets", "bindings"))
    require(data["schema"] == "luminumbra.variation_set.v1", "unsupported variation schema")
    require(data["kit_id"] == kit["kit_id"], "variation kit_id mismatch")
    rows = data["sets"]
    require(isinstance(rows, list) and rows, "expected variation sets")
    sets = {}
    for row in rows:
        fields(row, ("id", "pool", "tint_ramp", "wear_range", "scale_range", "season_ramp"))
        name = ident(row, "id")
        require(name not in sets, f"duplicate variation set {name}")
        _check_variation(row, kit["parts"])
        sets[name] = row

    bindings = data["bindings"]
    fields(bindings, (), VARIATION_GROUPS)
    result = {"sets": sets}
    for group in VARIATION_GROUPS:
        refs = bindings.get(group, {})
        require(isinstance(refs, dict), "expected variation bindings")
        result[group] = {}
        for key, name in sorted(refs.items()):
            require(identifier(key), "invalid variation binding")
            require(identifier(name), "invalid variation set reference")
            require(name in sets, f"unknown variation set {name}")
            result[group][key] = sets[name]
    report_variety(variation_warnings(result), kit["admission"], warning_sink)
    return result


def select_variation(row: dict, seed: int) -> str:
    """Mirror VariationSet::selectIndex, including ordered binary64 addition."""
    mask = (1 << 64) - 1
    bits = (seed + 0x9E3779B97F4A7C15) & mask
    bits = ((bits ^ (bits >> 30)) * 0xBF58476D1CE4E5B9) & mask
    bits = ((bits ^ (bits >> 27)) * 0x94D049BB133111EB) & mask
    draw = ((bits ^ (bits >> 31)) >> 11) / (1 << 53)
    total = 0.0
    for entry in row["pool"]:
        total += entry["weight"]
    cumulative = 0.0
    for entry in row["pool"]:
        cumulative += entry["weight"]
        if draw < cumulative / total:
            return entry["part"]
    raise KitError("invalid variation weight total")


def read_manifest(path: Path) -> Any:
    return physical_materials.strict_loads(Path(path).read_text(encoding="utf-8"))


def read_glbs(manifest: Any, directory: Path) -> dict[str, bytes]:
    glbs: dict[str, bytes] = {}
    for name in manifest.get("glbs", {}) if isinstance(manifest, dict) else {}:
        require(glb_path(name), f"invalid GLB name {name}")
        target = directory / name
        require(target.is_file(), f"GLB digest mismatch {name}")
        glbs[name] = target.read_bytes()
    if isinstance(manifest, dict):
        sidecars = manifest.get("fracture_sidecars", {})
        require(isinstance(sidecars, dict), "fracture sidecar inventory mismatch")
        for name in sidecars:
            require(len(name) <= 255 and name.endswith(".fracture.json")
                    and name.removesuffix(".fracture.json") + ".glb" in glbs,
                    f"invalid fracture sidecar name {name}")
            target = directory / name
            require(target.is_file() and target.stat().st_size <= MAX_FRACTURE_BYTES,
                    f"fracture sidecar digest mismatch {name}")
            glbs[name] = target.read_bytes()
    return glbs


def material_ids(path: Path) -> set[str]:
    return set(physical_materials.load_registry(path))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifests", nargs="+", type=Path)
    parser.add_argument("--glb-dir", type=Path, help="directory holding kit GLBs and fracture sidecars, checked against the digests")
    parser.add_argument("--materials", type=Path, help="physical_materials.json; required for prop parts")
    parser.add_argument("--matlib", nargs=2, metavar=("DIR", "SHA256"))
    parser.add_argument("--strict", action="store_true", help="reject undersized species groups")
    parser.add_argument("--admission", choices=ADMISSIONS, default="mod")
    parser.add_argument("--variations", type=Path, help="variation_set.v1 sidecar for the complete kit")
    parser.add_argument("--processor", type=Path,
                        help="asset_processor executable that decodes KTX2 images; otherwise "
                             "LUMINUMBRA_ASSET_PROCESSOR or PATH")
    parser.add_argument("--merge", action="store_true", help="treat the manifests as every bundle of one split kit")
    parser.add_argument("--cover-surface", nargs=2, metavar=("DIR", "SHA256"),
                        help="validate the cover_kit_surface.v1 in DIR (surface.json and its images) against the kit parts")
    args = parser.parse_args(argv)
    try:
        materials = material_ids(args.materials) if args.materials else None
        library = None
        if args.matlib:
            import matlib
            require(args.glb_dir and args.materials, "--matlib needs --glb-dir and --materials")
            directory, pin = args.matlib
            library = pin, matlib.load(directory, pin, args.materials)[1]
        summaries = []
        kinds: dict[str, str] = {}
        for path in args.manifests:
            manifest = read_manifest(path)
            kinds.update({part["id"]: part["kind"] for part in (manifest.get("parts", []) if isinstance(manifest, dict) else [])
                          if isinstance(part, dict) and "id" in part and "kind" in part})
            glbs = read_glbs(manifest, args.glb_dir) if args.glb_dir else None
            summaries.append(load_manifest(manifest, glbs, materials, library, strict=args.strict,
                                           admission=args.admission, processor=args.processor))
        if args.merge:
            kit = merge_bundles(summaries)
        else:
            require(len(summaries) == 1, "pass --merge to validate several bundles together")
            kit = summaries[0]
        sidecar = args.variations
        if sidecar is None and args.glb_dir:
            candidate = args.glb_dir / "variation_sets.json"
            if candidate.exists():
                sidecar = candidate
        if sidecar:
            load_variation_sets(kit, sidecar.read_text(encoding="utf-8"))
        if args.cover_surface:
            import cover_surface
            try:
                cover_surface.load_directory(Path(args.cover_surface[0]), args.cover_surface[1], kinds)
            except cover_surface.SurfaceError as error:
                raise KitError(str(error)) from error
        if args.admission != "mod":
            require(kit["bundle"]["count"] == 1, "merge bundles before variety admission")
            require(args.glb_dir, "variety admission requires --glb-dir")
    except (ValueError, OSError, RecursionError) as error:
        print(f"asset kit: {error}", file=sys.stderr)
        return 1
    print("valid")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
