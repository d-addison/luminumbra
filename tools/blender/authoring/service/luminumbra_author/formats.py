"""Validate interchange containment and actual compiled geometry/clip bytes."""
import math
import struct

from .contracts import parse_json, require
from . import kit_finish_glass as glass


def select_glb_scene(document, scenes):
    """Select from validated scenes using the native importer's default rules."""
    require('scene' in document or len(scenes) <= 1, 'scene.ambiguous',
            'Select a default scene before exporting multiple scenes.')
    index = document.get('scene', 0)
    require(type(index) is int and 0 <= index < len(scenes), 'glb.bounds', 'Invalid scene.')
    return scenes[index]


FINISH_EXTENSIONS = frozenset("KHR_materials_" + name for name in (
    "specular", "ior", "clearcoat", "sheen", "iridescence", "diffuse_transmission", "anisotropy",
    "volume", "emissive_strength"))
FINISH_KEY = "luminumbra_material_class"
GRAIN_KEY = "luminumbra_grain"
GRAINS = ("none", "cloth", "wood", "leather", "stone")
LEGACY_FINISHES = ("matte_dielectric", "painted_worn_metal", "glass")


def has_kit_finishes(document):
    materials = document.get("materials")
    if not isinstance(materials, list):
        return False
    for material in materials:
        if not isinstance(material, dict):
            continue
        extras = material.get("extras")
        if isinstance(extras, dict) and ("luminumbra_emission" in extras or
                (FINISH_KEY in extras and extras[FINISH_KEY] not in LEGACY_FINISHES)):
            return True
        extensions = material.get("extensions")
        if isinstance(extensions, dict) and "KHR_materials_emissive_strength" in extensions:
            return True
    return False


def validate_glb(data, *, prefab=False):
    require(len(data) >= 20, "glb.header", "Truncated GLB header.")
    magic, version, length = struct.unpack_from("<4sII", data)
    require(magic == b"glTF" and version == 2 and length == len(data),
            "glb.header", "Expected a complete glTF 2.0 binary snapshot.")
    offset, chunks = 12, []
    while offset < len(data):
        require(offset + 8 <= len(data), "glb.chunk", "Truncated GLB chunk.")
        size, kind = struct.unpack_from("<II", data, offset)
        offset += 8
        require(size % 4 == 0 and offset + size <= len(data), "glb.chunk", "Invalid chunk extent.")
        chunks.append((kind, data[offset:offset + size]))
        offset += size
    require([kind for kind, _ in chunks] in ([0x4e4f534a], [0x4e4f534a, 0x004e4942]),
            "glb.chunk", "This profile supports JSON followed by an optional BIN chunk.")
    document = parse_json(chunks[0][1])
    require(isinstance(document, dict) and isinstance(document.get("asset"), dict)
            and document["asset"].get("version") == "2.0",
            "glb.version", "Expected glTF 2.0.")
    for collection in ("buffers", "images"):
        items = document.get(collection, [])
        require(isinstance(items, list) and all(isinstance(x, dict) for x in items),
                "glb.structure", f"Invalid {collection} collection.")
        for item in items:
            require("uri" not in item, "glb.external", "Embed all buffer/image data in the GLB.")
    required = document.get("extensionsRequired", [])
    allowed = set(FINISH_EXTENSIONS) if prefab and has_kit_finishes(document) else {"KHR_texture_transform"}
    materials = document.get("materials")
    if isinstance(materials, list):
        for source in materials:
            if isinstance(source, dict) and glass.candidate(source):
                allowed.update(source["extensions"].keys() & glass.FIELDS.keys())
    require(isinstance(required, list) and all(isinstance(x, str) and x in allowed for x in required),
            "glb.extension", "Required extension is unavailable in the geometry profile.")
    # Extras carry correlation IDs only. Required engine metadata belongs in the
    # validated sidecar; never execute unknown namespaced payloads in GLB extras.
    pending = [document]
    while pending:
        value = pending.pop()
        if isinstance(value, list):
            pending.extend(value)
        elif isinstance(value, dict):
            for key, item in value.items():
                require(key != "luminumbra", "glb.metadata",
                        "Engine metadata must use the validated sidecar.", key)
                if key.startswith("luminumbra."):
                    require(key in ("luminumbra.object_id", "luminumbra.asset_id", "luminumbra.material_id")
                            and isinstance(item, str),
                            "glb.metadata", "Only correlation IDs are accepted in GLB extras.", key)
                pending.append(item)
    return document


class Reader:
    def __init__(self, data):
        self.data, self.at = data, 0

    def take(self, fmt):
        fmt = "<" + fmt
        size = struct.calcsize(fmt)
        require(size <= len(self.data) - self.at, "output.truncated", "Compiled output is truncated.")
        value = struct.unpack_from(fmt, self.data, self.at)
        self.at += size
        return value

    def extent(self, size):
        require(size == len(self.data) - self.at, "output.size", "Compiled output size/count mismatch.")


def finite(values):
    require(all(math.isfinite(x) for x in values), "output.nonfinite", "Nonfinite compiled attribute.")


def texture_info(data):
    reader = Reader(data)
    magic, version, count, width, height, channels = reader.take("4sHHIIB")
    require(magic == b"LTEX" and version == 1 and channels == 4
            and 1 <= width <= 4096 and 1 <= height <= 4096,
            "output.texture", "Expected bounded LTEX v1 RGBA8 data.")
    w, h, levels, size = width, height, 1, width * height * 4
    while w > 1 or h > 1:
        w, h = max(1, w // 2), max(1, h // 2)
        size += w * h * 4
        levels += 1
    require(count == levels, "output.texture_mips", "Expected a complete halving mip chain.")
    reader.extent(size)
    return {"format": "LTEX", "width": width, "height": height, "channels": channels,
            "mip_levels": count, "bytes": len(data)}


def skin_lods(reader, parents, base_triangles, base_vertices, version):
    roles = ("player", "npc", "large_creature", "hero_creature", "creature", "mob")
    role, levels = reader.take("2I")
    if version == 3 and (role, levels) == (0xffffffff, 1):
        return None, base_vertices
    require(role < len(roles) and levels in (4, 5) and len(parents) <= 128
            and base_vertices <= base_triangles * 3, "output.skin", "Invalid body LOD header.")
    total_vertices = base_vertices
    cap, target = (50000, 8000) if role < 4 else (35000, 5600)
    require(base_triangles <= cap,
            "output.skin", "Invalid body skeleton or LOD0 triangle count.")
    retained = set(range(len(parents)))
    triangles = [base_triangles]
    for level in range(1, levels):
        bones, vertices, indices = reader.take("3I")
        limit = cap * (100, 60, 35, 20)[level] // 100 if level < 4 else target
        require(0 < bones <= (128, 96, 64, 32, 24)[level] and 0 < vertices <= indices
                and indices % 3 == 0 and indices // 3 <= min(limit, triangles[-1]),
                "output.skin", "Invalid body LOD counts.")
        triangles.append(indices // 3)
        total_vertices += vertices
        slots = list(reader.take(f"{bones}I"))
        current = set(slots)
        require(slots == sorted(current) and current <= retained and 0 in current
                and all(parents[j] in current for j in slots[1:]),
                "output.skin", "Invalid retained palette.")
        retained = current
        for _ in range(vertices):
            finite(reader.take("8f"))
            lanes = reader.take("8B")
            require(max(lanes[:4]) < bones and sum(lanes[4:]) == 255
                    and sum(w > 0 for w in lanes[4:]) <= (4, 4, 2, 1, 1)[level],
                    "output.weights", "Invalid LOD influences.")
        for _ in range(indices):
            require(reader.take("I")[0] < vertices, "output.index", "Invalid LOD index.")
    require((triangles[3] > target) == (levels == 5), "output.skin", "Invalid last LOD.")
    return {"role": roles[role], "triangles": triangles}, total_vertices


def skin_morphs(reader, vertices):
    count, = reader.take("I")
    require(1 <= count <= 4, "output.morph", "Invalid target count.")
    reader.extent(count * (68 + vertices * 24))
    names = []
    signature = 2166136261
    for _ in range(count):
        padded, weight = reader.take("64sf")
        name = padded.rstrip(bytes(1))
        require(1 <= len(name) <= 63 and all(32 <= c <= 126 for c in name)
                and name.strip() == name and 0 <= weight <= 1,
                "output.morph", "Invalid target name or default.")
        names.append(name.decode("ascii"))
        for byte in padded:
            signature = ((signature ^ byte) * 16777619) & 0xffffffff
    require(len(set(names)) == count, "output.morph", "Duplicate target name.")
    for _ in range(count * vertices):
        finite(reader.take("6f"))
    return {"names": names, "signature": signature}


def mesh_info(data):
    reader = Reader(data)
    magic, = reader.take("4s")
    require(magic in (b"LMSH", b"LMS2", b"LMS3", b"LMS4", b"LMS5", b"LMS6"),
            "output.format", "Unknown mesh format.")
    skinned = magic == b"LMS2"
    # LMS3 is LMSH plus four wear bytes per vertex after the indices.
    # LMS6 follows the LMS5 wind stream with one float per compiled vertex.
    growth = magic == b"LMS6"
    vertex_trailer = growth or magic in (b"LMS3", b"LMS5")
    # LMS4 is LMSH plus a 40-byte material record plus optional KTX1 bindings and GLS1 optics.
    material = magic == b"LMS4"
    if skinned:
        version, vertices, indices, joints = reader.take("4I")
        require(version in (1, 2, 3) and 1 <= joints <= 256, "output.skin", "Unsupported LMS2 palette.")
    else:
        vertices, indices = reader.take("2I")
        joints = 0
    sphere = reader.take("4f")
    finite(sphere)
    require(sphere[3] >= 0 and vertices > 0 and indices > 0 and indices % 3 == 0,
            "output.mesh", "Invalid mesh counts or bounding sphere.")
    vertex_bytes = 40 if skinned or growth else 36 if vertex_trailer else 32
    size = vertices * vertex_bytes + indices * 4 + joints * 112 + (40 if material else 0)
    mapped = material and len(data) - reader.at - size in (16, 72)
    if mapped:
        size += 16
    optical = material and len(data) - reader.at == size + 56
    if skinned and version == 3:
        require(vertices <= 1_000_000 and indices <= 3_000_000 and size <= len(data) - reader.at,
                "output.skin", "Invalid morph counts.")
    elif skinned and version == 2:
        require(vertices <= indices <= 150000 and joints <= 128, "output.skin", "Invalid body counts.")
    else:
        reader.extent(size + (56 if optical else 0))
    for _ in range(vertices):
        finite(reader.take("8f"))
        if skinned:
            lanes = reader.take("8B")
            require(max(lanes[:4]) < joints and sum(lanes[4:]) == 255,
                    "output.weights", "Invalid compiled influence indices/weights.")
    for _ in range(indices):
        require(reader.take("I")[0] < vertices, "output.index", "Mesh index is out of bounds.")
    for _ in range(vertices if vertex_trailer else 0):
        reader.take("4B")
    if growth:
        for _ in range(vertices):
            value, = reader.take("f")
            require(math.isfinite(value) and 0 <= value <= 1, "output.growth",
                    "Expected finite growth order in [0, 1].")
    if material:
        mode, *factors, intensity = reader.take("I9f")
        require(mode <= 2 and all(0 <= x <= 1 for x in factors) and 0 <= intensity <= 8,
                "output.material", "Invalid compiled alpha mode, factors or emission intensity.")
        if mapped:
            tag, _, roles, level = reader.take("4s3I")
            require(tag == b"KTX1" and 1 <= roles <= 3 and level <= 4,
                    "output.material", "Invalid kit texture bindings.")
        if optical:
            tag, transmission, ior, thickness, distance, *rest = reader.take("4s8f5I")
            require(tag == b"GLS1" and mode == 2 and factors[3] > 0 and 0 < transmission <= 1
                    and 1 <= ior <= 2.5 and 0 <= thickness <= 2
                    and (distance == 0 or .001 <= distance <= 1000) and all(0 <= v <= 1 for v in rest[:4]),
                    "output.glass", "Invalid compiled glass optics.")
    names = set()
    parents = []
    for index in range(joints):
        name, parent = reader.take("Ii")
        require(name not in names and -1 <= parent < index,
                "output.hierarchy", "Invalid joint identity or parent ordering.")
        names.add(name)
        parents.append(parent)
        bind = reader.take("16f")
        pose = reader.take("10f")
        finite(bind + pose)
        require((bind[3], bind[7], bind[11], bind[15]) == (0, 0, 0, 1)
                and sum(x * x for x in pose[3:7]) > 0,
                "output.bind", "Invalid inverse bind or local rotation.")
    info = {"format": magic.decode(), "vertices": vertices, "triangles": indices // 3,
            "joints": joints, "joint_ids": sorted(names), "bytes": len(data)}
    if skinned and version >= 2:
        require(-1 not in parents[1:], "output.skin", "Expected one skeleton root.")
        body, total_vertices = skin_lods(reader, parents, indices // 3, vertices, version)
        if body is not None:
            info["body"] = body
        if version == 3:
            info["morph"] = skin_morphs(reader, total_vertices)
        reader.extent(0)
    return info


def clip_info(data, joint_ids, morph=None):
    reader = Reader(data)
    magic, version, tracks, duration = reader.take("4sIIf")
    require(magic == b"LANM" and version in (1, 2, 3) and math.isfinite(duration) and duration >= 0,
            "output.clip", "Unknown or invalid animation clip header.")
    require(0 < tracks <= (len(data) - 16) // (20 if version >= 2 else 16),
            "output.tracks", "Invalid animation track count.")
    has_weights = False
    targets = set()
    modes = set()
    for _ in range(tracks):
        joint, target, count, components = reader.take("4I")
        mode = reader.take("I")[0] if version >= 2 else 0
        if target == 3:
            require(version == 3 and not has_weights and mode in (1, 2) and morph is not None
                    and joint == morph["signature"] and components == len(morph["names"]),
                    "output.morph", "Invalid weights track or mesh binding.")
            has_weights = True
        else:
            require(joint in joint_ids and target <= 2 and components == (4 if target == 1 else 3),
                    "output.track", "Invalid joint track.")
        require(count > 0 and (joint, target) not in targets,
                "output.track", "Invalid or duplicate animation target.")
        require(mode in ((1, 2, 3) if version >= 2 else (0,)) and (mode != 3 or count >= 2),
                "output.interpolation", "Invalid interpolation mode/key count.")
        targets.add((joint, target))
        modes.add(mode)
        stride = components * (3 if mode == 3 else 1)
        require(count * (stride + 1) * 4 <= len(data) - reader.at,
                "output.truncated", "Animation counts exceed available bytes.")
        previous = -1
        for _ in range(count):
            time, = reader.take("f")
            require(math.isfinite(time) and previous < time <= duration and time >= 0,
                    "output.times", "Invalid animation time sequence.")
            previous = time
        for _ in range(count):
            values = reader.take(f"{stride}f")
            finite(values)
            if target == 3:
                require(all(0 <= w <= 1 for w in values), "output.morph", "Invalid morph weights.")
            if target == 1:
                key = values[components:components * 2] if mode == 3 else values
                norm = sum(x * x for x in key)
                require(norm > 0 and (version == 1 or abs(norm - 1) <= 0.001),
                        "output.rotation", "Invalid animation rotation key.")
    require(version != 3 or has_weights, "output.morph", "Missing weights track.")
    reader.extent(0)
    return {"format": "LANM", "version": version, "tracks": tracks,
            "duration": duration, "interpolation_modes": sorted(modes), "bytes": len(data)}
