"""Rigid item surfaces and hand landmarks in an embedded glTF scene."""

import json
import math
import struct

import numpy as np

from item_limits import JSON_LIMIT

MAX_SAMPLES = 100000
MAX_KEYS = 65536
MAX_TRIANGLES = 800000
MIN_AREA_MM2 = 4
MIN_WIDTH_MM = 1
MAX_EXPANDED_BYTES = 384 << 20
MAX_TRANSFORM = 1e6


class Invalid(ValueError):
    pass


def require(ok, message):
    if not ok:
        raise Invalid(message)


def unique(pairs):
    result = dict(pairs)
    require(len(result) == len(pairs), "duplicate object member")
    return result


def finite(value):
    value = float(value)
    require(math.isfinite(value) and abs(value) <= 3.4e38, "number outside finite range")
    return value


def integer(value):
    require(len(value) <= 17 and abs(int(value)) <= 2**53-1, "integer outside exact range")
    return int(value)


def decode(data):
    require(len(data) <= JSON_LIMIT, "JSON byte limit")
    text = data.decode("utf-8")
    require(sum(text.count(c) for c in ",[{") <= 500000, "JSON count limit")
    value = json.loads(text, object_pairs_hook=unique, parse_int=integer, parse_float=finite,
                       parse_constant=finite)

    def visit(x, depth):
        require(depth <= 64, "JSON depth limit")
        if isinstance(x, str):
            require(len(x) <= 8192, "JSON string limit")
            x.encode("utf-8")
        if isinstance(x, dict):
            for k, v in x.items():
                visit(k, depth+1)
                visit(v, depth+1)
        if isinstance(x, list):
            for v in x:
                visit(v, depth+1)

    visit(value, 0)
    return value


def identity(name):
    value = 2166136261
    for byte in name.encode("utf-8"):
        value = ((value ^ byte)*16777619) & 0xffffffff
    return value


def at(items, index):
    require(type(index) is int and 0 <= index < len(items), "invalid index")
    return items[index]


def vector(values, size):
    require(len(values) == size and all(type(v) in (float, int) for v in values),
            "invalid transform")
    data = np.asarray(values, dtype=float)
    require(np.isfinite(data).all(), "non-finite transform")
    return data


def norm(data):
    return np.linalg.norm(data, axis=-1)


def surface_size(tri):
    """Count coincident triangles once, regardless of corner order or winding."""
    if not len(tri):
        return 0., 0.
    if len(tri) > 1:
        order = np.lexsort((tri[..., 2], tri[..., 1], tri[..., 0]))
        canonical = np.take_along_axis(tri, order[..., None], axis=1)
        _, indices = np.unique(canonical.reshape(-1, 9), axis=0, return_index=True)
        tri = tri[indices]
    a, b, c = tri.transpose(1, 0, 2)
    area = float(norm(np.cross(b-a, c-a)).sum())*500000
    points = tri.reshape(-1, 3)
    centered = points-points.mean(axis=0)
    # A long thin strip has area but no useful transverse extent.
    _, axes = np.linalg.eigh(centered.T @ centered)
    width = float(np.ptp(centered @ axes[:, -2]))*1000
    return area, width


def posed_faces(tri, measure=True):
    """Measure the deformed faces once for both visibility and proximity."""
    a, b, c = tri.transpose(1, 0, 2)
    areas = norm(np.cross(b-a, c-a))
    valid = areas > 1e-13
    active = areas.max() > 0 and np.ptp(tri, axis=(0, 1)).max() > 1e-8
    if not measure or not active:
        return valid, active, False
    area, width = surface_size(tri[valid])
    return valid, active, area >= MIN_AREA_MM2 and width >= MIN_WIDTH_MM


def rotation(q):
    x, y, z, w = np.moveaxis(q, -1, 0)
    return np.stack((
        1 - 2*(y*y + z*z), 2*(x*y - z*w), 2*(x*z + y*w),
        2*(x*y + z*w), 1 - 2*(x*x + z*z), 2*(y*z - x*w),
        2*(x*z - y*w), 2*(y*z + x*w), 1 - 2*(x*x + y*y),
    ), axis=-1).reshape(q.shape[:-1] + (3, 3))


def track(times, values, mode, quaternion):
    require(0 < len(times) <= MAX_KEYS and times[0] >= 0 and np.all(np.diff(times) > 0),
            "non-monotone keys")
    require(mode in ("LINEAR", "STEP", "CUBICSPLINE"), "unsupported interpolation")
    cubic = mode == "CUBICSPLINE"
    require(len(values) == len(times) * (3 if cubic else 1), "key/value count")
    keys = values[1::3] if cubic else values
    if quaternion:
        require(np.all(abs(norm(keys)**2 - 1) <= .001), "non-unit rotation key")

    def evaluate(t):
        t = np.asarray(t, dtype=float)
        if len(times) == 1:
            result = np.broadcast_to(keys[0], (len(t), keys.shape[1])).copy()
            require(np.isfinite(result).all(), "non-finite pose")
            return result
        before = t <= times[0]
        after = t >= times[-1]
        left = np.maximum(0, np.searchsorted(times, t, side="right") - 1)
        right = np.minimum(left + 1, len(times) - 1)
        a, b = keys[left], keys[right]
        dt = (times[right] - times[left])[:, None]
        u = np.clip((t[:, None] - times[left, None]) / np.where(dt > 0, dt, 1), 0, 1)
        if mode == "STEP":
            result = np.where(after[:, None], keys[-1], a)
        elif cubic:
            result = ((2*u - 3)*u*u + 1)*a + (3 - 2*u)*u*u*b
            result += dt*u*(u - 1)*((u - 1)*values[3*left + 2] + u*values[3*right])
            if quaternion:
                length = norm(result)
                require(np.all(length > 1e-10), "singular quaternion")
                interior = result / length[:, None]
                result = np.where(before[:, None], keys[0],
                                  np.where(after[:, None], keys[-1], interior))
        elif quaternion:
            # Match AnimationRuntime::SampleTrack / SlerpQuat: normalize endpoints for slerp,
            # but preserve clamped endpoint keys and STEP keys without silent normalization.
            qa = a / norm(a)[:, None]
            qb = b / norm(b)[:, None]
            dot = (qa*qb).sum(axis=1, keepdims=True)
            qb = np.where(dot < 0, -qb, qb)
            dot = np.minimum(np.abs(dot), 1.0)
            nlerp = qa*(1-u) + qb*u
            nlerp = nlerp / norm(nlerp)[:, None]
            theta = np.arccos(dot)
            slerp_mask = dot <= 0.9995
            sin_theta = np.where(slerp_mask, np.sin(theta), 1.0)
            slerp = (np.sin(theta*(1-u))*qa + np.sin(theta*u)*qb) / sin_theta
            slerp_len = np.where(slerp_mask, norm(slerp)[:, None], 1.0)
            slerp = slerp / slerp_len
            interior = np.where(slerp_mask, slerp, nlerp)
            result = np.where(before[:, None], keys[0],
                              np.where(after[:, None], keys[-1], interior))
        else:
            result = np.where(before[:, None], keys[0],
                              np.where(after[:, None], keys[-1], a + u*(b-a)))
        require(np.isfinite(result).all(), "non-finite pose")
        return result

    evaluate.mode = mode
    return times, evaluate


def decompose(matrix):
    m = vector(matrix, 16).reshape(4, 4).T
    require(np.allclose(m[3], [0, 0, 0, 1]), "non-affine bind matrix")
    scale = norm(m[:3, :3].T)
    require(np.all(scale > 0), "singular bind matrix")
    r = m[:3, :3]/scale
    require(np.allclose(r.T @ r, np.eye(3), atol=1e-5), "sheared bind matrix")
    if np.linalg.det(r) < 0:
        scale[0] *= -1
        r[:, 0] *= -1
    # Largest quaternion component, including the half-turn case.
    x, y, z = r
    q = np.array([
        [1+x[0]-y[1]-z[2], x[1]+y[0], x[2]+z[0], z[1]-y[2]],
        [x[1]+y[0], 1-x[0]+y[1]-z[2], y[2]+z[1], x[2]-z[0]],
        [x[2]+z[0], y[2]+z[1], 1-x[0]-y[1]+z[2], y[0]-x[1]],
        [z[1]-y[2], x[2]-z[0], y[0]-x[1], 1+np.trace(r)],
    ])
    rot = q[np.argmax(q.diagonal())]
    return m[:3, 3], rot/norm(rot), scale


def same_triangles(x, y, tol=1e-6):
    return match_triangles(x, y, tol) is not None


def match_triangles(x, y, tol):
    """Return the corresponding flat y corner for every x corner, preserving winding."""
    if x.shape != y.shape:
        return None
    if not len(x) or (abs(x-y) <= tol).all():
        return np.arange(3*len(x))

    # Index by the widest centroid coordinate. A match must lie within
    # tolerance on that coordinate, even across a rounding boundary.
    centers = y[:, :, :3].mean(axis=1)
    axis = np.ptp(centers, axis=0).argmax()
    order = centers[:, axis].argsort()
    sorted_y = centers[order, axis]
    left_centers = x[:, :, axis].mean(axis=1)
    radius = np.broadcast_to(tol, (x.shape[-1],))[axis]
    low = sorted_y.searchsorted(left_centers-radius-1e-12)
    high = sorted_y.searchsorted(left_centers+radius+1e-12, side="right")

    def candidates(i):
        indices = order[low[i]:high[i]]
        nearby = y[indices]
        match = np.zeros(len(indices), dtype=bool)
        for shift in range(3):
            match |= (abs(nearby-np.roll(x[i], shift, axis=0)) <= tol).all(axis=(1, 2))
        return indices[match]

    # Augment existing assignments if several nearly coincident triangles
    # compete for the same face. A greedy nearest match can reject a valid pair.
    owner = {}
    for first in range(len(x)):
        pending, parent = [first], {first: None}
        while pending:
            i = pending.pop()
            for j in candidates(i):
                other = owner.get(j)
                if other is None:
                    owner[j] = i
                    while parent[i] is not None:
                        i, j = parent[i]
                        owner[j] = i
                    pending.clear()
                    break
                if other not in parent:
                    parent[other] = i, j
                    pending.append(other)
            else:
                continue
            break
        else:
            return None
    faces = np.empty(len(x), dtype=np.intp)
    for j, i in owner.items():
        faces[i] = j
    corners = np.arange(3)
    shifts = np.zeros((len(x), 1), dtype=np.intp)
    for shift in (2, 1, 0):
        match = (abs(y[faces]-np.roll(x, shift, axis=1)) <= tol).all(axis=(1, 2))
        shifts[match] = shift
    return (3*faces[:, None] + (corners+shifts) % 3).ravel()


def same_mesh(a, b, left, right):
    """Match oriented faces one-to-one, keeping morph deltas on their corners."""
    def corners(scene, node):
        tri = scene.triangles(node)
        if node in scene.bends:
            tri = np.concatenate((tri, scene.bends[node]), axis=2)
        elif node in scene.morph_deltas:
            # Keep every target with its vertex when matching cyclic face order.
            targets = np.moveaxis(scene.morph_deltas[node], 1, 0)
            tri = np.concatenate((tri, *targets), axis=2)
        return tri

    return same_triangles(corners(a, left), corners(b, right), tol=1e-6)


def lod_groups(doc):
    """Resolve optional, parallel node LODs without admitting orphan or shared roots."""
    nodes = doc["nodes"]
    groups, targets = {}, set()
    for i, node in enumerate(nodes):
        extensions = node.get("extensions", {})
        if "MSFT_lod" not in extensions:
            continue
        spec = extensions["MSFT_lod"]
        used = doc.get("extensionsUsed", [])
        require(len(doc["scenes"]) == 1 and isinstance(used, list) and "MSFT_lod" in used
                and isinstance(spec, dict) and spec.keys() == {"ids"},
                "invalid node LOD declaration")
        ids = spec["ids"]
        require(isinstance(ids, list) and 1 <= len(ids) <= 7, "invalid node LOD count")
        for target in ids:
            at(nodes, target)
            require(target not in targets, "shared node LOD")
            targets.add(target)
        groups[i] = ids
    if groups:
        require(len({len(ids) for ids in groups.values()}) == 1, "unequal node LOD counts")
        referenced = set(doc["scenes"][0]["nodes"]) | groups.keys()
        for node in nodes:
            referenced.update(node.get("children", []))
        require(targets.isdisjoint(referenced), "node LOD also in hierarchy")
    return groups


def quantized_influences(weights):
    """Use the publisher's common denominator and stable largest-remainder ties."""
    total = weights.sum(axis=-1, keepdims=True)
    numerator = weights*255
    whole = np.floor(numerator/total)
    remainder = numerator - whole*total
    order = np.argsort(-remainder, axis=-1, kind="stable")
    ranks = np.argsort(order, axis=-1)
    return (whole + (ranks < 255-whole.sum(axis=-1, keepdims=True))).astype(np.uint8)


def skin_points(points, palette, joints, weights):
    """Apply joint global times inverse bind to morphed points, optionally batched."""
    out = np.zeros_like(points)
    for lane in range(4):
        if not weights[..., lane].any():
            continue
        m = palette[..., joints[..., lane], :, :]
        xyz = (m[..., :3, :3] @ points[..., None])[..., 0] + m[..., :3, 3]
        out += xyz * weights[..., lane, None]
    require(np.isfinite(out).all(), "non-finite skinned surface")
    return out


class Scene:
    """A named hierarchy per scene. Validate alternate levels independently."""

    def __init__(self, data, index=None, *, lod=0):
        require(struct.unpack_from("<4sII", data) == (b"glTF", 2, len(data)), "bad GLB header")
        size, tag = struct.unpack_from("<I4s", data, 12)
        require(tag == b"JSON" and size % 4 == 0, "missing GLB JSON")
        require(size <= JSON_LIMIT, "GLB metadata limit")
        self.doc = g = decode(data[20:20 + size])
        require(0 < len(g["scenes"]) <= 8 and len(g["nodes"]) <= 4096 and
                len(g.get("animations", [])) <= 512 and len(g["accessors"]) <= 32768,
                "scene count limit")
        self.index = g.get("scene", 0) if index is None else index
        self.triangle_count = 0
        self.expansion_bytes = 0
        self.morphs = {}
        self.skin_data = {}
        self.skin_bytes = {}
        self.morph_normals = {}
        self.morph_deltas = {}
        count, tag = struct.unpack_from("<I4s", data, 20 + size)
        self.bin = memoryview(data)[28 + size:]
        require(tag == b"BIN\0" and count == len(self.bin) and count % 4 == 0,
                "missing or truncated BIN")
        require(g["asset"]["version"] == "2.0" and not g.get("extensionsRequired"),
                "unsupported glTF version or required extension")
        buffer, = g["buffers"]
        self.size = buffer["byteLength"]
        require(0 <= count - self.size < 4 and "uri" not in buffer and
                all("uri" not in im for im in g.get("images", [])), "external GLB resource")
        self.nodes, self.parents, self.names = {}, {}, {}
        self.trs, self.geometry, self.bends = {}, {}, {}
        self.bind_world = {}
        groups = lod_groups(g)
        self.lod_count = len(next(iter(groups.values()), []))
        require(0 <= lod <= self.lod_count, "missing node LOD")
        visited = set()

        def visit(i, parent, parent_world=None, depth=0):
            require(depth < 96, "hierarchy depth limit")
            n = at(g["nodes"], i)
            if i in groups:
                visited.add(i)
                if lod:
                    i = groups[i][lod-1]
                    n = at(g["nodes"], i)
            name = n["name"]
            require(isinstance(name, str) and name.isprintable() and
                    0 < len(name) <= 160 and name not in self.nodes,
                    "unnamed or duplicate scene node")
            require("EXT_mesh_gpu_instancing" not in n.get("extensions", {}),
                    "unsupported instanced geometry")
            self.names[i], self.nodes[name], self.parents[name] = name, n, parent
            pos = vector(n.get("translation", [0, 0, 0]), 3)
            rot = vector(n.get("rotation", [0, 0, 0, 1]), 4)
            scale = vector(n.get("scale", [1, 1, 1]), 3)
            if "matrix" in n:
                require(not {"translation", "rotation", "scale"}.intersection(n),
                        "mixed matrix and TRS")
                raw_m = vector(n["matrix"], 16)
                require(np.max(abs(raw_m)) <= MAX_TRANSFORM,
                        "transform outside physical precision range")
                pos, rot, scale = decompose(n["matrix"])
            require(abs(norm(rot)**2 - 1) <= .001, "non-unit orientation")
            unit_rot = rot / norm(rot)
            local_m = np.eye(4, dtype=float)
            local_m[:3, :3] = rotation(unit_rot) * scale
            local_m[:3, 3] = pos
            world_m = local_m if parent_world is None else parent_world @ local_m
            require(np.isfinite(local_m).all() and np.isfinite(world_m).all() and
                    np.max(abs(local_m)) <= MAX_TRANSFORM and
                    np.max(abs(world_m)) <= MAX_TRANSFORM,
                    "transform outside physical precision range")
            self.bind_world[name] = world_m
            self.trs[name] = dict(translation=pos, rotation=unit_rot, scale=scale)
            if "mesh" in n:
                mesh = at(g["meshes"], n["mesh"])
                width = max(len(p.get("targets", [])) for p in mesh["primitives"])
                if width:
                    require(width <= 16, "morph count limit")
                    weights = n.get("weights", mesh.get("weights", [0]*width))
                    self.trs[name]["weights"] = vector(weights, width)
                    names = mesh.get("extras", {}).get("targetNames", [])
                    if "targetNames" in mesh.get("extras", {}):
                        require(isinstance(names, list) and len(names) == width and
                                len(set(names)) == width and
                                all(isinstance(t, str) and t.isascii() and t.isprintable()
                                    and t == t.strip() and 0 < len(t) < 64 for t in names),
                                "invalid morph names")
                        signature = identity("".join(t.ljust(64, "\0") for t in names))
                        if mesh["extras"].get("body_lod", 0) == 0 or signature not in self.morphs:
                            self.morphs[signature] = name, width
            for child in n.get("children", []):
                visit(child, name, world_m, depth+1)

        for root in at(g["scenes"], self.index)["nodes"]:
            visit(root, None)
        require(visited == groups.keys(), "nested or unreachable node LOD")
        self.joints = set()
        for node in self.nodes.values():
            if "skin" in node:
                skin = at(g["skins"], node["skin"])
                require(0 < len(skin["joints"]) <= 512, "skin joint limit")
                self.joints.update(self.names[i] for i in skin["joints"])
        self.animations = {}
        for a in g.get("animations", []):
            name = a["name"]
            require(isinstance(name, str) and name.isprintable() and
                    0 < len(name) <= 160 and name not in self.animations,
                    "invalid or duplicate animation name")
            self.animations[name] = a

    def body_joints(self, body_meshes, *, effective=True):
        joints = set()
        for name in body_meshes:
            require("mesh" in self.nodes[name], "invalid body mesh")
            self.triangles(name, skinned=True)
            if name in self.skin_data:
                names, _, indices, weights = self.skin_data[name]
                if effective:
                    joints.update(names[i] for i in np.unique(indices[weights > 0]))
                else:
                    joints.update(names)
        return joints

    def accessor(self, index, kind, indices=False, weights=False):
        acc = at(self.doc["accessors"], index)
        view = at(self.doc["bufferViews"], acc["bufferView"])
        dtype = acc["componentType"]
        normalized = acc.get("normalized", False)
        valid = dtype in (5121, 5123, 5125) if indices else dtype == 5126
        if normalized is True:
            valid = weights and dtype in (5121, 5123)
        require("sparse" not in acc and view["buffer"] == 0 and acc["type"] == kind
                and type(normalized) is bool and valid, "unsupported accessor")
        columns = {"SCALAR": 1, "VEC3": 3, "VEC4": 4, "MAT4": 16}[kind]
        fmt = np.dtype({5121: "u1", 5123: "<u2", 5125: "<u4", 5126: "<f4"}[dtype])
        width = fmt.itemsize * columns
        stride = view.get("byteStride", width)
        offset, extra = view.get("byteOffset", 0), acc.get("byteOffset", 0)
        count = acc["count"]
        require(all(type(x) is int for x in (count, offset, extra, stride, view["byteLength"]))
                and 0 < count <= 1500000 and min(offset, extra) >= 0 and width <= stride <= 252 and
                (offset + extra) % fmt.itemsize == 0 and stride % fmt.itemsize == 0 and
                extra + (count-1)*stride + width <= view["byteLength"] <= self.size - offset,
                "accessor outside buffer")
        result = np.ndarray((count, columns), fmt, self.bin, offset + extra, (stride, fmt.itemsize))
        require(np.isfinite(result).all(), "non-finite accessor")
        if normalized:
            return result.astype(float)/np.iinfo(fmt).max
        return result if indices else result.astype(float)

    def influences(self, attrs, count, joint_count):
        sets = {k for k in attrs if k.startswith(("JOINTS_", "WEIGHTS_"))}
        pairs = len(sets)//2
        require(0 < pairs <= 16 and count*pairs <= 1500000 and
                sets == {f"{k}_{i}" for k in ("JOINTS", "WEIGHTS") for i in range(pairs)},
                "missing or excessive skin sets")
        joints, weights, scaled = [], [], []
        for i in range(pairs):
            j = self.accessor(attrs[f"JOINTS_{i}"], "VEC4", True)
            w = self.accessor(attrs[f"WEIGHTS_{i}"], "VEC4", weights=True)
            require(j.dtype.itemsize <= 2 and j.max() < joint_count and
                    len(j) == len(w) == count and (w >= 0).all(), "invalid skin influences")
            joints.append(j)
            # Recover integer UNORM ratios before quantization, as in ReadInfluences.
            weights.append(w)
            ratio = w*65535
            if self.doc["accessors"][attrs[f"WEIGHTS_{i}"]].get("normalized", False):
                ratio = np.rint(ratio)
            scaled.append(ratio)
        j, w, ratios = np.hstack(joints), np.hstack(weights), np.hstack(scaled)
        active = np.sort(np.where(w > 0, j, joint_count), axis=1)
        require(not ((active[:, 1:] == active[:, :-1]) & (active[:, 1:] < joint_count)).any(),
                "repeated positive joint")
        if pairs > 1:
            order = np.argsort(-ratios, axis=1, kind="stable")[:, :4]
            ratios = np.take_along_axis(ratios, order, axis=1)
            j = np.take_along_axis(j, order, axis=1)
            w = np.take_along_axis(w, order, axis=1)
        total = w.sum(axis=1, keepdims=True)
        require((total > 0).all() and (total <= np.finfo(np.float32).max).all(),
                "invalid skin weight sum")
        return j, w/total, quantized_influences(ratios)

    def budget_mesh(self, node, primitives):
        """Charge the whole mesh before expanding even the first indexed primitive."""
        targets = len(self.trs[node["name"]].get("weights", []))
        stride = 3*8*(1+2*targets) + (4*(2+8+1) if "skin" in node else 0)
        for p in primitives:
            ref = p.get("indices", p["attributes"]["POSITION"])
            count = at(self.doc["accessors"], ref)["count"]
            require(type(count) is int and count > 0 and count % 3 == 0, "invalid face count")
            self.triangle_count += count//3
            require(self.triangle_count <= MAX_TRIANGLES, "triangle expansion limit")
            # Corner gathers, target stacks, concatenation, filtered or matching copies.
            self.expansion_bytes += count*stride*4
            require(self.expansion_bytes <= MAX_EXPANDED_BYTES, "geometry byte limit")

    def validate_attribute(self, attr, acc_index, expected_count, *, morph=False):
        require(isinstance(attr, str) and bool(attr), "invalid primitive attribute name")
        acc = at(self.doc["accessors"], acc_index)
        view = at(self.doc["bufferViews"], acc["bufferView"])
        dtype = acc["componentType"]
        kind = acc["type"]
        normalized = acc.get("normalized", False)
        require("sparse" not in acc and view["buffer"] == 0 and type(normalized) is bool and
                acc["count"] == expected_count, "invalid attribute accessor")

        def indexed(prefix):
            if not attr.startswith(prefix):
                return False
            suffix = attr[len(prefix):]
            return suffix.isdigit() and (suffix == "0" or not suffix.startswith("0"))

        if morph:
            if attr in ("POSITION", "NORMAL", "TANGENT"):
                require(kind == "VEC3" and dtype == 5126 and not normalized,
                        "invalid morph target attribute")
            elif attr.startswith("_"):
                require(kind in ("SCALAR", "VEC2", "VEC3", "VEC4", "MAT2", "MAT3", "MAT4") and
                        dtype in (5120, 5121, 5122, 5123, 5125, 5126),
                        "unsupported custom morph attribute")
            else:
                require(False, "unsupported morph target attribute")
        elif attr in ("POSITION", "NORMAL"):
            require(kind == "VEC3" and dtype == 5126 and not normalized,
                    "invalid primitive attribute")
        elif attr == "TANGENT":
            require(kind == "VEC4" and dtype == 5126 and not normalized,
                    "invalid primitive attribute")
        elif indexed("TEXCOORD_"):
            require(kind == "VEC2" and ((dtype == 5126 and not normalized) or
                                        (dtype in (5121, 5123) and normalized)),
                    "invalid primitive attribute")
        elif indexed("COLOR_"):
            require(kind in ("VEC3", "VEC4") and ((dtype == 5126 and not normalized) or
                                                  (dtype in (5121, 5123) and normalized)),
                    "invalid primitive attribute")
        elif indexed("JOINTS_"):
            require(kind == "VEC4" and dtype in (5121, 5123) and not normalized,
                    "invalid primitive attribute")
        elif indexed("WEIGHTS_"):
            require(kind == "VEC4" and ((dtype == 5126 and not normalized) or
                                        (dtype in (5121, 5123) and normalized)),
                    "invalid primitive attribute")
        elif attr.startswith("_"):
            require(kind in ("SCALAR", "VEC2", "VEC3", "VEC4", "MAT2", "MAT3", "MAT4") and
                    dtype in (5120, 5121, 5122, 5123, 5125, 5126),
                    "unsupported custom primitive attribute")
        else:
            require(False, "unsupported primitive attribute")
        columns = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4,
                   "MAT2": 4, "MAT3": 9, "MAT4": 16}[kind]
        fmt = np.dtype({5120: "i1", 5121: "u1", 5122: "<i2", 5123: "<u2",
                        5125: "<u4", 5126: "<f4"}[dtype])
        width = fmt.itemsize * columns
        stride = view.get("byteStride", width)
        offset, extra = view.get("byteOffset", 0), acc.get("byteOffset", 0)
        count = acc["count"]
        require(all(type(x) is int for x in (count, offset, extra, stride, view["byteLength"])) and
                0 < count <= 1500000 and min(offset, extra) >= 0 and width <= stride <= 252 and
                (offset + extra) % fmt.itemsize == 0 and stride % fmt.itemsize == 0 and
                extra + (count-1)*stride + width <= view["byteLength"] <= self.size - offset,
                "accessor outside buffer")
        if dtype == 5126:
            result = np.ndarray((count, columns), fmt, self.bin, offset + extra,
                                (stride, fmt.itemsize))
            require(np.isfinite(result).all(), "non-finite accessor")

    def triangles(self, name, skinned=False):
        n = self.nodes[name]
        require(skinned or "skin" not in n, "item contact requires rigid geometry")
        if name not in self.geometry:
            n = self.nodes[name]
            mesh = at(self.doc["meshes"], n["mesh"])
            pieces, bends, normals = [], [], []
            joints, weights, packed = [], [], []
            require(0 < len(mesh["primitives"]) <= 256, "primitive count limit")
            self.budget_mesh(n, mesh["primitives"])
            for p in mesh["primitives"]:
                require(p.get("mode", 4) == 4, "expected triangles")
                attrs = p["attributes"]
                require(isinstance(attrs, dict) and "POSITION" in attrs, "missing POSITION")
                pos = self.accessor(attrs["POSITION"], "VEC3")
                for attr, acc_index in attrs.items():
                    if attr != "POSITION":
                        self.validate_attribute(attr, acc_index, len(pos))
                idx = slice(None)
                if "indices" in p:
                    idx = self.accessor(p["indices"], "SCALAR", True).ravel()
                    require(idx.max() < len(pos), "invalid vertex reference")
                count = len(pos) if isinstance(idx, slice) else len(idx)
                if "skin" in n:
                    skin = at(self.doc["skins"], n["skin"])
                    j, w, quantized = self.influences(attrs, len(pos), len(skin["joints"]))
                    joints.append(j[idx].reshape(-1, 3, 4))
                    packed.append(quantized[idx].reshape(-1, 3, 4))
                    weights.append(w[idx].reshape(-1, 3, 4))
                if "weights" in self.trs[name]:
                    width = len(self.trs[name]["weights"])
                    targets = p.get("targets", [])
                    require(len(targets) in (0, width) and count*width <= 2400000,
                            "inconsistent or oversized morph data")
                    deltas, normal_deltas = [], []
                    for target in targets or [{}]*width:
                        require(isinstance(target, dict), "invalid morph target")
                        for attr, acc_index in target.items():
                            if attr != "POSITION":
                                self.validate_attribute(attr, acc_index, len(pos), morph=True)
                        bend = np.zeros_like(pos)
                        if "POSITION" in target:
                            bend = self.accessor(target["POSITION"], "VEC3")
                            require(bend.shape == pos.shape, "invalid morph deltas")
                        deltas.append(bend[idx].reshape(-1, 3, 3))
                        normal = (self.accessor(target["NORMAL"], "VEC3") if "NORMAL" in target
                                  else np.zeros_like(pos))
                        normal_deltas.append(normal[idx].reshape(-1, 3, 3))
                    bends.append(np.stack(deltas, axis=1))
                    normals.append(np.stack(normal_deltas, axis=1))
                pieces.append(pos[idx].reshape(-1, 3, 3))
            tris = np.concatenate(pieces)
            if not (joints or bends):
                a, b, c = tris.transpose(1, 0, 2)
                valid = norm(np.cross(b-a, c-a)) > 1e-13
                require(valid.any(), "no triangle area")
                tris = tris[valid]
            self.geometry[name] = tris
            if joints:
                skin = at(self.doc["skins"], n["skin"])
                names = [self.names[i] for i in skin["joints"]]
                bind = np.broadcast_to(np.eye(4), (len(names), 4, 4))
                if "inverseBindMatrices" in skin:
                    matrices = self.accessor(skin["inverseBindMatrices"], "MAT4")
                    bind = matrices.reshape(len(names), 4, 4).transpose(0, 2, 1)
                j = np.concatenate(joints)
                require(j.max() < len(names), "invalid joint index")
                self.skin_data[name] = names, bind, j, np.concatenate(weights)
                self.skin_bytes[name] = np.concatenate(packed)
            if bends:
                self.morph_normals[name] = np.concatenate(normals)
                deltas = np.concatenate(bends)
                if deltas.shape[1] == 1:
                    self.bends[name] = deltas[:, 0]
                else:
                    self.morph_deltas[name] = deltas
        return self.geometry[name]

    def morphed(self, name, weights=None):
        tri = self.triangles(name, skinned=True)
        if weights is None:
            weights = self.trs[name].get("weights")
        if name in self.bends:
            return tri + self.bends[name]*weights[0]
        if name in self.morph_deltas:
            return tri + np.einsum("itjk,t->ijk", self.morph_deltas[name], weights)
        return tri

    def ancestor(self, node, parent):
        while node is not None:
            if node == parent:
                return True
            node = self.parents[node]
        return False

    def tracks(self, clip):
        a = self.animations[clip]
        result = {}
        total = 0
        require(len(a["channels"]) <= 2048, "channel limit")
        for channel in a["channels"]:
            target = channel["target"]
            if "node" not in target:
                continue
            index = target["node"]
            at(self.doc["nodes"], index)
            if index not in self.names:
                continue  # other LOD scenes
            name, path = self.names[index], target["path"]
            s = at(a["samplers"], channel["sampler"])
            require(path in self.trs[name] and (name, path) not in result,
                    "unsupported or duplicate pose channel")
            count = at(self.doc["accessors"], s["input"])["count"]
            total += count
            require(count <= MAX_KEYS and total <= 500000, "animation key limit")
            times = self.accessor(s["input"], "SCALAR").ravel()
            kind = {"rotation": "VEC4", "weights": "SCALAR"}.get(path, "VEC3")
            width = len(self.trs[name][path])
            require(at(self.doc["accessors"], s["output"])["count"] <=
                    3*count*(width if path == "weights" else 1), "animation value limit")
            values = self.accessor(s["output"], kind).reshape(-1, width)
            result[name, path] = track(times, values, s.get("interpolation", "LINEAR"),
                                       path == "rotation")
        require(result, "no channels in active scene")
        return result


class Pose:
    def __init__(self, scene, clip, rate, first=0, last=None, *, tracks=None, extra_keys=(),
                 whole_clip=False):
        self.scene = scene
        self.tracks = scene.tracks(clip) if tracks is None else tracks
        keys = np.unique(np.concatenate([t for t, _ in self.tracks.values()] + list(extra_keys)))
        if last is None:
            last = keys[-1] * rate
        if whole_clip:
            require(0 < rate <= 480 and 0 <= first <= last <= first + rate*60,
                    "invalid clip range")
        else:
            require(len(keys) <= MAX_KEYS and 0 < rate <= 480 and
                    first < last <= first + rate*60 and keys[-1]*rate >= last-.001,
                    "clip shorter than action or invalid range")
        self.rate = rate
        if first == last:
            self.frames = np.array([float(first)])
        else:
            points = np.concatenate((keys*rate, np.arange(first, last, rate/240),
                                     np.arange(first, last), [last]))
            frames = np.unique(points[(points >= first) & (points <= last)])
            self.frames = np.sort(np.concatenate((frames, (frames[:-1] + frames[1:]) / 2)))
        require(len(self.frames) <= MAX_SAMPLES, "sampling limit")
        self.worlds, self.local = {}, {}
        self.bytes = 0
        animated = {node for node, path in self.tracks if path != "weights"}
        if animated:
            for node in scene.nodes:
                cur = node
                while cur is not None:
                    if cur in animated:
                        self.world(node)
                        break
                    cur = scene.parents[cur]

    def reserve(self, width):
        self.bytes += 8*width*len(self.frames)
        require(self.bytes <= 256 << 20, "pose storage limit")

    def get(self, node, path):
        key = node, path
        if key in self.tracks:
            if key not in self.local:
                self.reserve(len(self.scene.trs[node][path]))
                self.local[key] = self.tracks[key][1](self.frames / self.rate)
            return self.local[key]
        x = self.scene.trs[node][path]
        return np.broadcast_to(x, (len(self.frames), len(x)))

    def world(self, node):
        if node not in self.worlds:
            self.reserve(16)
            m = np.zeros((len(self.frames), 4, 4))
            m[:, :3, :3] = rotation(self.get(node, "rotation")) * self.get(node, "scale")[:, None]
            m[:, :3, 3] = self.get(node, "translation")
            m[:, 3, 3] = 1
            parent = self.scene.parents[node]
            self.worlds[node] = m if parent is None else self.world(parent) @ m
            require(np.max(abs(m)) <= MAX_TRANSFORM and
                    np.max(abs(self.worlds[node])) <= MAX_TRANSFORM,
                    "transform outside physical precision range")
        return self.worlds[node]

    def deformed(self, node, frame):
        scene = self.scene
        weights = self.get(node, "weights")[frame] if "weights" in scene.trs[node] else None
        tri = scene.morphed(node, weights)
        if node not in scene.skin_data:
            m = self.world(node)[frame]
            return tri @ m[:3, :3].T + m[:3, 3]
        names, bind, joints, weights = scene.skin_data[node]
        require(len(tri) <= 50000, "skinned prop size limit")
        matrices = np.stack([self.world(j)[frame] for j in names]) @ bind
        return skin_points(tri, matrices, joints, weights)

    def visible(self, node, required=True, *, landmark=False):
        """Test actual triangle area after skinning, morphs and inherited scale."""
        record = self.scene.nodes[node]
        if "mesh" not in record:
            return np.abs(np.linalg.det(self.world(node)[:, :3, :3])) > 1e-12
        if "skin" in record or "weights" in self.scene.trs[node]:
            result = []
            for i in range(len(self.frames)):
                valid, active, enough = posed_faces(
                    self.deformed(node, i), required and not landmark)
                result.append(valid.any() if landmark else (enough if required else active))
            return np.asarray(result)

        return self.rigid_visibility(node, self.world(node)[:, :3, :3], required, landmark)

    def rigid_visibility(self, node, linear, required, landmark=False):
        tri = self.scene.triangles(node)
        if not required:
            # An epsilon hide must be tiny in world space too. Large source
            # coordinates can compensate for very small authored scales.
            extent = abs(linear) @ np.ptp(tri, axis=(0, 1))
            active = (extent.max(axis=1) > 1e-6) | (abs(linear).max(axis=(1, 2)) > 1e-6)
            # A flat transform can leave a planar surface or reduce it to a line.
            flat = active & (np.linalg.det(linear) == 0)
            if flat.any():
                mats, inverse = np.unique(linear[flat], axis=0, return_inverse=True)
                flags = [posed_faces(tri @ m.T, measure=False)[1] for m in mats]
                active[flat] = np.asarray(flags)[inverse.ravel()]
            return active
        if landmark:
            # Rigid hand landmarks need a nondegenerate face, without a prop size floor.
            a, b, c = tri.transpose(1, 0, 2)
            u, v = b-a, c-a
            largest = norm(np.cross(u, v)).argmax()
            return norm(np.cross(linear @ u[largest], linear @ v[largest])) > 1e-13
        transforms, inverse = np.unique(linear.reshape(-1, 9), axis=0, return_inverse=True)
        visible = [posed_faces(tri @ m.reshape(3, 3).T)[2] for m in transforms]
        return np.asarray(visible)[inverse.ravel()]

    def point(self, node, offset=(0, 0, 0)):
        m = self.world(node)
        return m[:, :3, :3] @ np.asarray(offset) + m[:, :3, 3]

    def window(self, bounds, *, final=True):
        start, stop = bounds
        mask = (self.frames >= start) & ((self.frames <= stop) if final else (self.frames < stop))
        require(mask.any(), "unsampled window")
        return mask

    def distance(self, point, surface, mask, clearance_mm=None, *, prop=False):
        deformable = "skin" in self.scene.nodes[surface] or "weights" in self.scene.trs[surface]
        if deformable or prop:
            require(prop or clearance_mm is not None, "contact needs a rigid pad")
            result = []
            for i in np.flatnonzero(mask):
                tri = self.deformed(surface, i)
                valid, _, enough = posed_faces(tri, prop)
                require(not prop or enough, "hidden or undersized source prop")
                require(valid.any(), "collapsed contact surface")
                result.append(distances(point[i:i+1], tri[valid])[0])
            return np.array(result)*1000
        m = self.world(surface)[mask]
        r = m[:, :3, :3]
        rt = r.transpose(0, 2, 1)
        require((np.linalg.det(r) > 0).all(), "mirrored or singular contact surface")
        if not np.allclose(rt @ r, np.eye(3), atol=1e-5):
            tri = self.scene.triangles(surface)
            lo, hi = tri.min(axis=(0, 1)), tri.max(axis=(0, 1))
            center = r @ ((lo+hi)*.5) + m[:, :3, 3]
            half = abs(r) @ ((hi-lo)*.5)
            points = point[mask]
            indices = np.arange(len(r))
            if clearance_mm is not None:
                indices = indices[(abs(points-center) <= half+clearance_mm/1000).all(axis=1)]
            result = np.full(len(r), np.inf)
            for i in indices:
                world = tri @ rt[i] + m[i, :3, 3]
                a, b, c = world.transpose(1, 0, 2)
                valid = norm(np.cross(b-a, c-a)) > 1e-13
                require(valid.any(), "collapsed contact surface")
                result[i] = distances(points[i:i+1], world[valid])[0]
            return result*1000
        local = (rt @ (point[mask] - m[:, :3, 3])[:, :, None])[:, :, 0]
        triangles = self.scene.triangles(surface)
        require(np.isfinite(local).all(), "non-finite contact")
        if clearance_mm is not None:
            # The distance to the enclosing box is a lower bound. Only points
            # inside the expanded box can violate the forbidden-hand clearance.
            margin = clearance_mm/1000
            lo = triangles.min(axis=(0, 1)) - margin
            hi = triangles.max(axis=(0, 1)) + margin
            local = local[((local >= lo) & (local <= hi)).all(axis=1)]
            if not len(local):
                return np.array([np.inf])
        return distances(local, triangles) * 1000


def clip_windows(keys, rate, end_time=None):
    """Partition a whole clip into bounded intervals, handling single-key static channels."""
    require(0 < rate <= 480, "invalid clip rate")
    start = float(keys[0])
    stop = float(keys[-1]) if end_time is None else max(float(keys[-1]), float(end_time))
    lo_f, hi_f = start * rate, stop * rate
    if hi_f <= lo_f:
        yield lo_f, lo_f
        return
    max_span = 30.0 * rate
    key_frames = keys * rate
    cur = lo_f
    while cur < hi_f:
        nxt = min(hi_f, cur + max_span)
        inside = key_frames[(key_frames > cur) & (key_frames <= nxt)]
        if len(inside) > 20000:
            nxt = float(inside[19999])
        if nxt <= cur:
            nxt = min(hi_f, cur + max_span)
        yield cur, nxt
        cur = nxt


def clip_poses(scene, clip, rate, *, tracks=None, extra_keys=(), end_time=None):
    """Yield Pose windows covering an entire clip without imposing the 60s action limit."""
    tracks = scene.tracks(clip) if tracks is None else tracks
    extra = list(extra_keys)
    keys = np.unique(np.concatenate([t for t, _ in tracks.values()] + extra))
    for lo, hi in clip_windows(keys, rate, end_time=end_time):
        yield Pose(scene, clip, rate, lo, hi, tracks=tracks, extra_keys=extra, whole_clip=True)


def distances(points, triangles):
    """Exact closest face, edge or vertex. Bound temporary storage on dense meshes."""
    def dot(a, b):
        return np.sum(a*b, axis=-1)

    result = np.full(len(points), np.inf)
    for offset in range(0, len(triangles), 4096):
        tri = triangles[offset:offset+4096]
        a, b, c = tri.transpose(1, 0, 2)
        normal = np.cross(b-a, c-a)
        nn = dot(normal, normal)
        batch = max(1, 65536 // len(a))
        for i in range(0, len(points), batch):
            p = points[i:i+batch, None]
            plane = dot(p-a, normal)**2 / nn
            inside = np.ones_like(plane, dtype=bool)
            edge = np.full_like(plane, np.inf)
            for v, w in ((a, b), (b, c), (c, a)):
                d, r = w-v, p-v
                inside &= dot(r, np.cross(normal, d)) >= 0
                delta = r - d*np.clip(dot(r, d) / dot(d, d), 0, 1)[..., None]
                edge = np.minimum(edge, dot(delta, delta))
            out = result[i:i+batch]
            out[:] = np.minimum(out, np.where(inside, plane, edge).min(axis=1))
    return np.sqrt(result)


def displacement(pose, node, part, initial=None):
    """Resolve motion about the specified local datum, including multi-turn rotations."""
    axis = np.asarray(part["axis"])
    require(abs(norm(axis)-1) < .0001, "non-unit motion axis")
    axis = axis/norm(axis)
    delta = pose.get(node, "translation") - part["pivot_m"]
    q = pose.get(node, "rotation")
    require(np.allclose(pose.get(node, "scale"), 1, atol=1e-6), "scale change")
    require(part["motion"] == "bow" or "weights" not in pose.scene.trs[node],
            "undeclared spring")
    if part["motion"] == "turn":
        projection = q[:, :3] @ axis
        residual = q[:, :3] - projection[:, None]*axis
        require(norm(delta).max() <= .00005 and norm(residual).max() < .0001,
                "pivot drift or off-axis turn")
        angles = np.degrees(np.unwrap(2*np.arctan2(projection, q[:, 3])))
        origin = part["rest"] if initial is None else initial
        return angles + 360*round((origin - angles[0])/360)
    bind = pose.scene.trs[node]["rotation"]
    require(np.all(abs(q @ bind) >= np.cos(np.radians(.025))), "unexpected rotation")
    if part["motion"] == "bow":
        require(norm(delta).max() <= .00005, "spring mount moved")
        pose.scene.triangles(node)
        bends = pose.scene.bends[node].reshape(-1, 3)
        extent = bends @ axis
        require(np.all(norm(bends - extent[:, None]*axis) <= .00005 + .1*abs(extent)) and
                extent.min() >= -.00005 and extent.max() > 0, "off-axis spring")
        return pose.get(node, "weights")[:, 0]*extent.max()*1000
    travel = delta @ axis if part["motion"] == "slide" else np.zeros(len(q))
    require(norm(delta - travel[:, None]*axis).max() <= .00005, "off-axis or fixed part motion")
    return 1000*travel
