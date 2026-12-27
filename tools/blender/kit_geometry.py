"""Kit profiles on top of validate_glb, plus the common scene and LOD readback."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import math
from pathlib import Path
import struct

from kit_contract import MIB, Refusal, integer, number, parse, require
from validate_glb import COMPONENTS, TYPE_WIDTHS, GlbProfileError, Validator, parse_glb_bytes

IDENTITY = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)


def vector(values, n):
    return isinstance(values, list) and len(values) == n and all(number(x) for x in values)


def mul(a, b):
    return tuple(sum(a[4 * k + i] * b[j + k] for k in range(4)) for j in range(0, 16, 4) for i in range(4))


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def matrix(node, *, single=False):
    # LMOR uses cgltf's float local TRS followed by double matrix products.
    cast = f32 if single else float
    if "matrix" in node:
        m = node["matrix"]
        require(
            not node.keys() & {"translation", "rotation", "scale"}
            and vector(m, 16)
            and m[3::4] == [0, 0, 0, 1],
            "node.transform",
        )
        return tuple(map(cast, m))
    t = node.get("translation", [0, 0, 0])
    s = node.get("scale", [1, 1, 1])
    q = node.get("rotation", [0, 0, 0, 1])
    require(
        vector(t, 3) and vector(s, 3) and vector(q, 4) and abs(sum(x * x for x in q) - 1) <= 1e-5,
        "node.transform",
    )
    x, y, z, w = map(cast, q)

    def diagonal(a, b):
        return cast(cast(1 - cast(2 * a * a)) - cast(2 * b * b))

    def pair(a, b, c, d):
        return cast(cast(2 * a * b) + cast(2 * c * d))

    axes = (
        diagonal(y, z),
        pair(x, y, z, w),
        pair(x, z, -y, w),
        0,
        pair(x, y, -z, w),
        diagonal(x, z),
        pair(y, z, x, w),
        0,
        pair(x, z, y, w),
        pair(y, z, -x, w),
        diagonal(x, y),
        0,
    )
    return tuple(cast(v * cast(s[i // 4])) for i, v in enumerate(axes)) + tuple(map(cast, t)) + (1,)


def scene(doc, *, single=False):
    nodes = doc["nodes"]
    parent = {}
    for i, node in enumerate(nodes):
        require(isinstance(node, dict) and isinstance(node.get("children", []), list), "node.invalid")
        for child in node.get("children", []):
            require(integer(child, 0, len(nodes) - 1) and child not in parent and child != i, "node.parent")
            parent[child] = i
    roots = [i for i in range(len(nodes)) if i not in parent]
    scenes = doc.get("scenes", [])
    if scenes or "scene" in doc:
        index = doc.get("scene", 0 if len(scenes) == 1 else None)
        require(integer(index, 0, len(scenes) - 1), "node.scene")
        roots = scenes[index]["nodes"]
    require(
        isinstance(roots, list)
        and roots
        and all(integer(i, 0, len(nodes) - 1) and i not in parent for i in roots),
        "node.scene",
    )
    world = {}
    pending = list(reversed(roots))
    while pending:
        i = pending.pop()
        require(i not in world, "node.parent")
        node = nodes[i]
        local = matrix(node, single=single)
        combined = mul(world[parent[i]], local) if i in parent else local
        world[i] = tuple(map(f32, combined)) if single else combined
        require(all(math.isfinite(x) for x in world[i]), "node.transform")
        pending.extend(reversed(node.get("children", [])))
    return parent, world


def texture_edge(doc, binary):
    """Read embedded map dimensions without inflating the pixels."""
    edge = 0
    for image in doc.get("images", []):
        index = image.get("bufferView")
        require("uri" not in image and integer(index, 0, len(doc["bufferViews"]) - 1), "image.external")
        view = doc["bufferViews"][index]
        start, length = view.get("byteOffset", 0), view["byteLength"]
        require(integer(start) and integer(length, 24) and start + length <= len(binary), "image.header")
        header = binary[start : start + min(length, 28)]
        if header[:16] == b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR":
            width, height = struct.unpack_from(">II", header, 16)
        else:
            require(len(header) >= 28 and header[:12] == b"\xabKTX 20\xbb\r\n\x1a\n", "image.header")
            width, height = struct.unpack_from("<II", header, 20)
        require(width and height, "image.header")
        edge = max(edge, width, height)
    return edge


def indexed_triangles(doc):
    """Count the same indexed draws as the compiler, including instanced meshes."""
    counts = []
    for mesh in doc["meshes"]:
        triangles = 0
        for primitive in mesh["primitives"]:
            index = primitive["indices"]
            require(integer(index, 0, len(doc["accessors"]) - 1), "primitive.indexed")
            n = doc["accessors"][index]["count"]
            require(integer(n, 3) and n % 3 == 0 and primitive.get("mode", 4) == 4, "index.count")
            triangles += n // 3
        counts.append(triangles)
    if not doc.get("nodes") and not doc.get("scenes"):
        return sum(counts)
    _, world = scene(doc)
    total = 0
    for i in world:
        node = doc["nodes"][i]
        if "mesh" in node:
            require(integer(node["mesh"], 0, len(counts) - 1), "node.mesh")
            total += counts[node["mesh"]]
    require(total > 0, "node.scene")
    return total


def ensure_prefab_scene(doc):
    """Make the importer's mesh-only and implicit-root scenes explicit for prefab planning."""
    if not doc.get("scenes"):
        if not doc.get("nodes"):
            doc["nodes"] = [{"mesh": i} for i in range(len(doc["meshes"]))]
        children = {i for node in doc["nodes"] for i in node.get("children", [])}
        doc["scenes"] = [{"nodes": [i for i in range(len(doc["nodes"])) if i not in children]}]


@dataclass
class PlantModel:
    triangles: int
    edge: int
    slots: list
    page: tuple
    finished: tuple
    initial: tuple | None
    library_rows: list


def plant_bounds(validator, grows):
    """Measure selected instances in the common root frame, never accessor min/max."""
    doc = validator.document
    transforms = {}
    if doc.get("nodes"):
        parents, world = scene(doc)
        for index, matrix4 in world.items():
            if index not in parents:
                require(matrix4[12:15] == (0, 0, 0), "plant.root")
                require(matrix4[4] == matrix4[6] == 0 and matrix4[5] > 0, "plant.up")
            node = doc["nodes"][index]
            if "mesh" in node:
                transforms.setdefault(node["mesh"], []).append(matrix4)
    else:
        transforms = {i: [IDENTITY] for i in range(len(doc["meshes"]))}

    bounds = [([math.inf] * 3, [-math.inf] * 3) for _ in range(2)]
    read = validator.read_accessor
    for mesh, _, row in validator.mesh_primitives:
        attrs = row["attributes"]
        positions = read(attrs["POSITION"])
        order = read(attrs["_GROWTH_ORDER"]) if grows else None
        for m in transforms.get(mesh, ()):
            for vertex, (x, y, z) in enumerate(positions):
                initial = order is not None and order[vertex][0] == 0
                for axis in range(3):
                    value = (m[axis] * x + m[4 + axis] * y + m[8 + axis] * z
                             + m[12 + axis])
                    require(math.isfinite(value), "node.transform")
                    for lo, hi in bounds[:2 if initial else 1]:
                        lo[axis] = min(lo[axis], value)
                        hi[axis] = max(hi[axis], value)

    def size(lo, hi):
        if lo[0] == math.inf:
            return None
        return hi[1] - lo[1], max(hi[0] - lo[0], hi[2] - lo[2])

    return size(*bounds[0]), size(*bounds[1])


def parse_member(data, grows=None):
    try:
        return parse_glb_bytes(data, grows=grows,
                               json_loader=lambda text: parse(text, "glb.invalid"))
    except GlbProfileError as error:
        raise Refusal(error.rule) from error


def plant_model(name, data, growth, library, *, processor=None):
    import matlib

    doc, binary = parse_member(data, growth["grows"])
    length = struct.unpack_from("<I", data, 12)[0]
    require(length % 4 == len(data) % 4 == 0
            and struct.unpack_from("<I", data, 20 + length)[0] == len(data) - length - 28
            and b"\0" not in data[20:20 + length], "glb.invalid")
    validator = Validator(Path(name), doc, binary, "kit", library, processor=processor)
    validator.validate(grows=growth["grows"])
    if validator.findings:
        raise Refusal(validator.findings[0]["rule_id"])
    extras = doc["asset"].get("extras")
    if isinstance(extras, dict) and "texture_page" in extras:
        require(extras["texture_page"] == growth["texture_page"], "plant.texture_page")
    rows = doc.get("materials", [])
    require(all(isinstance(row.get("name", ""), str) for row in rows), "material.invalid")
    slots = [(row.get("name", ""), row.get("extras", {}).get("luminumbra_matlib"))
             for row in rows]
    edge = texture_edge(doc, binary)
    images = []
    for image in doc.get("images", []):
        view = doc["bufferViews"][image["bufferView"]]
        start = view.get("byteOffset", 0)
        images.append(hashlib.sha256(binary[start:start + view["byteLength"]]).digest())
    bindings = []
    for row in rows:
        pbr = row.get("pbrMetallicRoughness", {})
        bindings.append((pbr.get("baseColorTexture"), pbr.get("metallicRoughnessTexture"),
                         row.get("normalTexture"), row.get("occlusionTexture"),
                         row.get("emissiveTexture")))
    page = images, doc.get("textures", []), bindings
    triangles = indexed_triangles(doc)
    finished, initial = plant_bounds(validator, growth["grows"])
    return PlantModel(triangles, edge, slots, page, finished, initial,
                      rows if matlib.references(rows) else [])


def plant_matches(previous, initial):
    # Intersect the scale intervals. This tests the best possible worst relative error
    # without choosing an arbitrary preferred axis or dividing by a zero extent.
    if initial is None:
        return False
    low, high = 0, math.inf
    for before, now in zip(previous, initial):
        if not before or not now:
            if before != now:
                return False
        else:
            low = max(low, 0.75 * before / now)
            high = min(high, 1.25 * before / now)
    return low <= high


def preflight(data, grows=None):
    """Bound all decoded lanes before the SDK validator populates its cache."""
    require(len(data) <= 256 * MIB, "file.limit")
    length = struct.unpack_from("<I", data, 12)[0]
    require(
        length % 4 == 0
        and length + 28 <= len(data)
        and len(data) % 4 == 0
        and struct.unpack_from("<I", data, 20 + length)[0] == len(data) - 28 - length
        and b"\0" not in data[20 : 20 + length],
        "glb.invalid",
    )
    doc, binary = parse_member(data, grows)
    require(
        integer(doc["buffers"][0]["byteLength"]) and len(data) - 28 - length - len(binary) < 4, "glb.invalid"
    )
    require("extensionsUsed" not in doc and "extensionsRequired" not in doc, "extension.unsupported")
    require(
        all(isinstance(img, dict) and "uri" not in img for img in doc.get("images", [])), "image.external"
    )
    require(isinstance(doc["nodes"], list) and len(doc["nodes"]) <= 4096, "node.limit")
    for key in ("skins", "animations", "scenes", "images", "materials", "bufferViews", "accessors"):
        require(isinstance(doc.get(key, []), list), "glb.invalid")
    for view in doc["bufferViews"]:
        start, size, stride = view.get("byteOffset", 0), view.get("byteLength"), view.get("byteStride", 4)
        require(
            integer(view.get("buffer"), 0, 0)
            and integer(start)
            and integer(size)
            and start + size <= len(binary)
            and integer(stride, 4, 252)
            and stride % 4 == 0,
            "accessor.data",
        )
    lanes = 0
    for acc in doc["accessors"]:
        require("sparse" not in acc, "accessor.sparse")
        component, shape, n = acc["componentType"], acc["type"], acc["count"]
        require(
            integer(component)
            and component in (5121, 5123, 5125, 5126)
            and shape in ("SCALAR", "VEC2", "VEC3", "VEC4", "MAT4")
            and integer(n, 1, 3000000)
            and type(acc.get("normalized", False)) is bool
            and integer(acc.get("bufferView"), 0, len(doc["bufferViews"]) - 1),
            "accessor.data",
        )
        view = doc["bufferViews"][acc["bufferView"]]
        size = COMPONENTS[component][1]
        width = TYPE_WIDTHS[shape]
        stride = view.get("byteStride", width * size)
        start = acc.get("byteOffset", 0)
        require(
            integer(start)
            and start % size == view.get("byteOffset", 0) % size == 0
            and stride >= width * size
            and start + (n - 1) * stride + width * size <= view["byteLength"],
            "accessor.data",
        )
        lanes += n * width
        require(lanes <= 64 * MIB, "piece.limit")
    for node in doc["nodes"]:
        if "mesh" in node:
            require(integer(node["mesh"], 0, len(doc.get("meshes", [])) - 1), "node.mesh")
        if "skin" in node:
            require(integer(node["skin"], 0, 0), "skin.mesh_binding")
    for mesh in doc.get("meshes", []):
        for row in mesh.get("primitives", []):
            require(integer(row.get("mode", 4), 4, 4), "primitive.triangles")
            if "indices" in row:
                require(integer(row["indices"]), "primitive.indexed")
            for value in row["attributes"].values():
                require(integer(value), "attribute.accessor")
                require(value < len(doc["accessors"]), "accessor.reference")
            if "TEXCOORD_0" in row["attributes"]:
                uv = doc["accessors"][row["attributes"]["TEXCOORD_0"]]
                require(uv["componentType"] == 5126 and uv["type"] == "VEC2", "accessor.format")
            if "material" in row:
                require(integer(row["material"], 0, len(doc.get("materials", [])) - 1), "material.slot")
    return doc, binary


def lmor(validator):
    """Encode the LMOR v1 wire layout in stream order for byte comparison."""
    doc = validator.document
    _, world = scene(doc, single=True)
    selected = [i for i in world if "mesh" in doc["nodes"][i]]
    require(len(selected) == 1 and not any("skin" in n for n in doc["nodes"]), "morph.profile")
    node = doc["nodes"][selected[0]]
    transform = world[selected[0]]
    # Same relative nonsingularity check as MorphMesh::NormalTransform.
    a, b, c = (transform[i : i + 3] for i in (0, 4, 8))
    scale = math.hypot(*a) * math.hypot(*b) * math.hypot(*c)
    det = sum(a[i] * (b[(i + 1) % 3] * c[(i + 2) % 3] - b[(i + 2) % 3] * c[(i + 1) % 3]) for i in range(3))
    require(abs(det) > scale * 1e-12, "morph.profile")
    mesh = doc["meshes"][node["mesh"]]
    row = mesh["primitives"][0]
    attr = row["attributes"]
    read = validator.read_accessor
    pos, norm, uv = (read(attr[key]) for key in ("POSITION", "NORMAL", "TEXCOORD_0"))
    indices = read(row["indices"])
    n, k, t = len(pos), len(indices), len(row["targets"])
    require(
        n <= 1000000 and k <= 3000000 and 96 + 4 * t + 32 * n + 4 * k + 24 * n * t <= 256 * MIB,
        "morph.profile",
    )
    for owner in (mesh, node):
        require("weights" not in owner or vector(owner["weights"], t), "morph.profile")
    weights = list(map(f32, node.get("weights", mesh.get("weights", [0] * t))))
    h = hashlib.sha256(
        struct.pack("<4s7I16f", b"LMOR", 1, 0, n, k, t, row.get("material", 0xFFFFFFFF), 0, *transform)
    )
    h.update(struct.pack(f"<{t}f", *weights))
    for p, normal, tex in zip(pos, norm, uv, strict=True):
        require(any(normal), "morph.profile")
        h.update(struct.pack("<8f", *p, *normal, *tex))
    for (index,) in indices:
        h.update(struct.pack("<I", index))
    zero = [(0, 0, 0)] * n
    targets = []
    for target in row["targets"]:
        dp, dn = (read(target[key]) if key in target else zero for key in ("POSITION", "NORMAL"))
        targets.append((dp, dn))
        for a, b in zip(dp, dn, strict=True):
            h.update(struct.pack("<6f", *a, *b))

    def placed(point, rule):
        result = []
        for i in range(3):
            x = transform[12 + i]
            for j in range(3):
                x += transform[4 * j + i] * point[j]
            require(abs(x) <= 3.4028234663852886e38, rule)
            result.append(f32(x))
        return result

    for v in range(n):
        p, normal = list(pos[v]), list(norm[v])
        for w, (dp, dn) in zip(weights, targets, strict=True):
            for j in range(3):
                p[j] += w * dp[v][j]
                normal[j] += w * dn[v][j]
        require(any(normal), "morph.profile")
        placed(p, "morph.profile")
    bounds = []
    for dp, dn in targets:
        lo, hi = [math.inf] * 3, [-math.inf] * 3
        for v in range(n):
            require(any(norm[v][j] + dn[v][j] for j in range(3)), "morph.endpoint")
            endpoint = placed([pos[v][j] + dp[v][j] for j in range(3)], "morph.endpoint")
            for i, x in enumerate(endpoint):
                lo[i], hi[i] = min(lo[i], x), max(hi[i], x)
        bounds.append([lo, hi])
    return h.hexdigest(), bounds


def validate_piece(doc, binary, morph, library, grows=None):
    profile = "kit" if library else "ordinary"
    validator = Validator(Path("member.glb"), doc, binary, profile, library)
    validator.validate(static_morph=morph, grows=grows)
    if validator.findings:
        first = validator.findings[0]
        vertex = first["location"]["vertex"]
        raise Refusal(first["rule_id"], **({"vertex": vertex} if vertex is not None else {}))
    return validator


def sdk_piece(doc, binary, morph, library=None, grows=None):
    validator = validate_piece(doc, binary, morph, library, grows)
    draws = [[] for _ in doc["meshes"]]
    budget = 64 * MIB
    for mesh, _, row in validator.mesh_primitives:
        attrs = row["attributes"]
        require("TEXCOORD_0" in attrs, "attribute.texcoord")
        inputs = [attrs["POSITION"], attrs["NORMAL"], attrs["TEXCOORD_0"], row["indices"]]
        if "JOINTS_0" in attrs:
            inputs.extend((attrs["JOINTS_0"], attrs["WEIGHTS_0"]))
        if "COLOR_0" in attrs:
            mask = doc["accessors"][attrs["COLOR_0"]]
            require(
                mask["type"] == "VEC4"
                and mask["componentType"] == 5121
                and mask.get("normalized")
                and mask["count"] == doc["accessors"][inputs[0]]["count"],
                "mask.format",
            )
            inputs.append(attrs["COLOR_0"])
        h = hashlib.sha256()
        for slot, index in enumerate(inputs):
            accessor = doc["accessors"][index]
            if slot < 4:
                require(not accessor.get("normalized"), "accessor.format")
            elif slot == 5:
                require(
                    accessor.get("normalized", False) == (accessor["componentType"] != 5126),
                    "skin.weight_format",
                )
            values = validator.read_accessor(index)
            budget -= len(values) * len(values[0])
            require(budget >= 0, "piece.limit")
            unsigned = slot == 3 or (slot == 4 and "JOINTS_0" in attrs)
            pack = struct.Struct("<" + ("I" if unsigned else "f") * len(values[0])).pack
            for lanes in values:
                h.update(pack(*lanes))
        pos = validator.read_accessor(inputs[0])
        if "_GROWTH_ORDER" in attrs:
            index = attrs["_GROWTH_ORDER"]
            order = doc["accessors"][index]
            require(order["type"] == "SCALAR" and order["componentType"] == 5126
                    and not order.get("normalized"), "accessor.format")
            require(order["count"] == len(pos), "attribute.count")
            budget -= len(pos)
            require(budget >= 0, "piece.limit")
            for vertex, (value,) in enumerate(validator.read_accessor(index)):
                if not math.isfinite(value):
                    raise Refusal("accessor.non_finite", vertex=vertex)
                require(0 <= value <= 1, "plant.order_range", vertex=vertex)
                h.update(struct.pack("<f", value))
        draws[mesh].append(
            {
                "vertices": len(pos),
                "triangles": doc["accessors"][inputs[3]]["count"] // 3,
                "bounds": [[op(p[i] for p in pos) for i in range(3)] for op in (min, max)],
                "sha256": h.hexdigest(),
            }
        )
    result = {"document": doc, "draws": draws}
    if morph:
        result["lmor_sha256"], result["target_bounds"] = lmor(validator)
    return result


def readback(record, profile):
    """Join the selected scene to the actual decoded local draw table on either backend."""
    doc = record.pop("document")
    parent, world = scene(doc)
    nodes = doc["nodes"]
    draws = record["draws"]
    skin = doc.get("skins")
    actual = "static_morph" if "lmor_sha256" in record else "skinned" if skin else "rigid"
    require(profile in ("ordinary", actual), "piece.profile")
    require(not doc.get("animations") or skin, "animation.static")
    names, selected = set(), []
    triangles = 0
    for i in world:
        node = nodes[i]
        name = node.get("name", "")
        if profile == "rigid":
            require(isinstance(name, str) and name.strip() and name not in names, "node.name")
            names.add(name)
        mesh = node.get("mesh")
        if "mesh" in node:
            require(integer(mesh, 0, len(draws) - 1), "node.mesh")
            triangles += sum(draw["triangles"] for draw in draws[mesh])
        if "skin" in node:
            require(skin and integer(node["skin"], 0, 0) and mesh is not None, "skin.mesh_binding")
        selected.append(
            {
                "index": i,
                "name": name,
                "parent": parent.get(i),
                "mesh": mesh,
                "matrix": matrix(node),
                "scale": node.get("scale", [1, 1, 1]),
            }
        )
    require(triangles > 0, "node.scene")
    if skin:
        expanded = set()
        for i in skin[0]["joints"]:
            require(integer(i) and i in world, "skin.joint_node")
            while i is not None and i not in expanded:
                expanded.add(i)
                i = parent.get(i)
        require(len(expanded) <= 128, "skin.joint_limit")
        record["joints"] = skin[0]["joints"]
        record["expanded_joints"] = len(expanded)
    record.update(
        profile=actual,
        nodes=selected,
        triangles=triangles,
        vertex_masks=[
            ("COLOR_0" in row["attributes"]) for mesh in doc["meshes"] for row in mesh["primitives"]
        ],
    )
    if actual == "static_morph":
        record["targets"] = len(doc["meshes"][0]["primitives"][0]["targets"])
    return record
