#!/usr/bin/env python3
"""Checks how the clothes of an exported character behave in its clips.

    python3 -I -B tools/assets/character_look_check.py figure.glb
    python3 -I -B tools/assets/character_look_check.py figure.glb \
        --parts figure.parts.json --checks tools/assets/character_looks/<race>.json

Without --checks it runs the one check every figure gets: a coat or cape corner must not jump
from one frame to the next. Its limit is not taken from the cloth's own movement. A panel is moved
by the limb that pushes it and by its weight, so in one frame it can go no further than the
fastest point of that limb under the cloth goes in the same clip, plus what cloth of that length
does when it swings down freely from 45 degrees: sqrt(2 g L (1 - cos 45)). The same number limits
the change of that movement between two frames.

With --parts and --checks it also runs the listed checks. A check names the parts of the figure it
looks at (a name stands for every part that begins with it) and its limit:

* ground         the lowest point stays at the floor in every frame of a clip,
* crossings      how many mesh edges of one part pass through another part,
* islands        nothing shows as a spot closed in on all sides by the cover,
* visible_share  how much of a part is not hidden from the front in the first frame of a clip,
* outline        the side outline of a part has no deep notch, so it reads as one piece,
* folds          how many mesh edges of a part are folded sharper than 50 degrees,
* bare_band      how much of a part shows in the band just under the top of its cover.

The parts file belongs to one export: {"schema": "luminumbra.character_parts.v1", "vertices": N,
"parts": [[name, first vertex, count], ...]} for the most detailed level. Both files are made with
the figure and are not committed; the limits are. The command fails if any check fails.
"""

from __future__ import annotations

import argparse
import json
import math
import struct
import sys
from pathlib import Path

import numpy as np

PARTS_SCHEMA = "luminumbra.character_parts.v1"
LOOKS_SCHEMA = "luminumbra.character_looks.v1"
FRAMES_PER_SECOND = 60
GRAVITY = 9.81
# Cloth hung on joints with these names, the joint it hangs from, and the limb that pushes it.
CLOTH = (
    ("coat", ("skirt_", "hem_"), ("hips",), ("thigh_", "shin_", "foot_")),
    ("cape", ("cape_",), ("chest", "spine_2", "spine"), ("upper_arm_", "forearm_", "hand_")),
)

COMPONENT = {5120: "i1", 5121: "u1", 5122: "<i2", 5123: "<u2", 5125: "<u4", 5126: "<f4"}
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}


class CheckError(RuntimeError):
    pass


def read_glb(path: Path) -> tuple[dict, bytes]:
    data = path.read_bytes()
    if len(data) < 20 or data[:4] != b"glTF":
        raise CheckError(f"{path} is not a binary glTF file")
    size = struct.unpack_from("<I", data, 12)[0]
    document = json.loads(data[20 : 20 + size])
    return document, data[20 + size + 8 :]


def rotations(q: np.ndarray) -> np.ndarray:
    x, y, z, w = q.T
    rows = [
        1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
        2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
        2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y),
    ]  # fmt: skip
    return np.stack(rows, -1).reshape(-1, 3, 3)


def slerp(a: np.ndarray, b: np.ndarray, part: np.ndarray) -> np.ndarray:
    """Shortest arc, with the same near-parallel cutoff as AnimationRuntime::SlerpQuat."""

    def unit(q: np.ndarray) -> np.ndarray:
        norm = np.linalg.norm(q, axis=1, keepdims=True)
        if (norm == 0).any():
            raise CheckError("a rotation key has zero length")
        return q / norm

    a, b = unit(a), unit(b)
    dot = (a * b).sum(1, keepdims=True)
    b = np.where(dot < 0, -b, b)
    value = a + (b - a) * part
    arc = np.abs(dot[:, 0]) <= 0.9995
    angle = np.arccos(np.abs(dot[arc]))
    value[arc] = (
        a[arc] * np.sin((1 - part[arc]) * angle) + b[arc] * np.sin(part[arc] * angle)
    ) / np.sin(angle)
    return unit(value)


class Figure:
    """The skinned LOD0 mesh with its clips. Up is +y and the figure looks along +z."""

    def __init__(self, path: Path) -> None:
        self.doc, self.blob = read_glb(path)
        self.nodes = self.doc.get("nodes", [])
        skinned = [i for i, n in enumerate(self.nodes) if "mesh" in n and "skin" in n]
        meshes = self.doc["meshes"]
        # Only a standalone mesh can omit the level. Node order is unrelated to detail.
        standalone = len(skinned) == 1 and "body_role" not in self.doc["asset"].get("extras", {})
        lod0 = []
        for i in skinned:
            extras = meshes[self.nodes[i]["mesh"]].get("extras", {})
            level = extras.get("body_lod", 0 if standalone else None)
            if type(level) is int and level == 0:
                lod0.append(i)
        if len(lod0) != 1:
            raise CheckError(f"{path} needs exactly one skinned LOD0 mesh")
        self.mesh_node = lod0[0]
        node = self.nodes[self.mesh_node]
        mesh = meshes[node["mesh"]]
        skin = self.doc["skins"][node["skin"]]
        self.joints = skin["joints"]
        self.names = [self.nodes[i].get("name", "") for i in self.joints]
        self.parent = {c: i for i, n in enumerate(self.nodes) for c in n.get("children", [])}
        inverse = self.read(skin["inverseBindMatrices"])
        if inverse.shape != (len(self.joints), 16):
            raise CheckError("each joint needs an inverse bind matrix")
        self.inverse = inverse.reshape(-1, 4, 4).transpose(0, 2, 1).astype(float)
        points, joints, weights, triangles, start = [], [], [], [], 0
        primitives = mesh["primitives"]
        for primitive in primitives:
            if primitive.get("mode", 4) != 4:
                raise CheckError("LOD0 must use triangles")
            attributes = primitive["attributes"]
            if "JOINTS_1" in attributes or "WEIGHTS_1" in attributes:
                raise CheckError("multiple sets of skin weights are unsupported")
            if primitive.get("targets") and len(primitives) != 1:
                raise CheckError("morph targets need a single LOD0 primitive")
            points.append(self.read(attributes["POSITION"]).astype(float))
            joints.append(self.read(attributes["JOINTS_0"]).astype(int))
            weights.append(self.read(attributes["WEIGHTS_0"]).astype(float))
            triangles.append(self.read(primitive["indices"]).astype(int).reshape(-1, 3) + start)
            start += len(points[-1])
        self.points = np.concatenate(points)
        self.skin_joints = np.concatenate(joints)
        self.skin_weights = np.concatenate(weights)
        total = self.skin_weights.sum(1, keepdims=True)
        if (total <= 0).any() or (self.skin_weights < 0).any():
            raise CheckError("each vertex needs positive skin weight")
        self.skin_weights /= total
        self.triangles = np.concatenate(triangles)
        targets = primitives[0].get("targets", [])
        self.deltas = [
            self.read(t["POSITION"]) if "POSITION" in t else np.zeros_like(self.points)
            for t in targets
        ]
        defaults = node.get("weights", mesh.get("weights", [0] * len(targets)))
        self.defaults = np.asarray(defaults, dtype=float)
        if self.defaults.shape != (len(targets),) or any(
            delta.shape != self.points.shape for delta in self.deltas
        ):
            raise CheckError("the LOD0 morph targets and weights do not match the mesh")
        self.clips = {}
        for i, animation in enumerate(self.doc.get("animations", [])):
            name = animation.get("name") or f"anim{i}"
            if name in self.clips:
                raise CheckError(f"duplicate clip '{name}'")
            self.clips[name] = animation

    def read(self, index: int) -> np.ndarray:
        accessor = self.doc["accessors"][index]
        if "sparse" in accessor:
            raise CheckError("sparse accessors are unsupported")
        view = self.doc["bufferViews"][accessor["bufferView"]]
        kind = np.dtype(COMPONENT[accessor["componentType"]])
        width = WIDTH[accessor["type"]]
        stride = view.get("byteStride") or kind.itemsize * width
        offset = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
        values = np.ndarray(
            (accessor["count"], width), kind, self.blob, offset, (stride, kind.itemsize)
        ).copy()
        if not len(values) or not np.isfinite(values).all():
            raise CheckError(f"accessor {index} is empty or has non-finite values")
        return values / np.iinfo(kind).max if accessor.get("normalized") else values

    def length(self, clip: str) -> float:
        if clip not in self.clips:
            raise CheckError(f"the figure has no '{clip}' clip")
        animation = self.clips[clip]
        lengths = [
            self.read(animation["samplers"][c["sampler"]]["input"]).max()
            for c in animation["channels"]
        ]
        if not lengths or max(lengths) <= 0:
            raise CheckError(f"'{clip}' has no duration to sample")
        return float(max(lengths))

    def sample(self, clip: str, frames: int) -> tuple[np.ndarray, np.ndarray]:
        """Joint matrices and morph weights at evenly spaced times around the clip."""
        # Compare STEP boundaries at the same precision as the keys and the animation runtime.
        times = (np.arange(frames) / frames * self.length(clip)).astype(np.float32)
        moved = {}
        for channel in self.clips[clip]["channels"]:
            node, path = channel["target"]["node"], channel["target"]["path"]
            if (node, path) in moved:
                raise CheckError(f"'{clip}' has duplicate {path} channels on node {node}")
            sampler = self.clips[clip]["samplers"][channel["sampler"]]
            mode = sampler.get("interpolation", "LINEAR")
            if mode not in ("LINEAR", "STEP"):
                raise CheckError(f"'{clip}' has unsupported {mode} keys")
            keys = self.read(sampler["input"])[:, 0].astype(float)
            values = self.read(sampler["output"]).astype(float)
            if keys[0] < 0 or (np.diff(keys) <= 0).any():
                raise CheckError(f"'{clip}' needs strictly increasing nonnegative key times")
            if path == "weights":
                if node != self.mesh_node or not self.deltas:
                    raise CheckError(f"'{clip}' must animate the LOD0 morph targets")
                values = values.reshape(len(keys), len(self.deltas))
            elif path not in ("translation", "rotation", "scale") or "matrix" in self.nodes[node]:
                raise CheckError(f"'{clip}' cannot sample {path} on node {node}")
            elif values.shape != (len(keys), 4 if path == "rotation" else 3):
                raise CheckError(f"'{clip}' has invalid {path} keys")
            low = np.clip(np.searchsorted(keys, times, side="right") - 1, 0, len(keys) - 1)
            high = np.minimum(low + 1, len(keys) - 1)
            span = np.where(high == low, 1, keys[high] - keys[low])
            part = np.clip((times - keys[low]) / span, 0, 1)[:, None]
            a, b = values[low], values[high]
            if mode == "STEP":
                moved[node, path] = a
            elif path == "rotation":
                moved[node, path] = slerp(a, b, part)
            else:
                moved[node, path] = a + (b - a) * part
        world: dict[int, np.ndarray] = {}

        def place(i: int) -> np.ndarray:
            if i not in world:
                node = self.nodes[i]

                def track(path: str, rest: list) -> np.ndarray:
                    fixed = np.tile(np.array(node.get(path, rest), float), (frames, 1))
                    return moved.get((i, path), fixed)

                if "matrix" in node:
                    if any(key in node for key in ("translation", "rotation", "scale")):
                        raise CheckError(f"node {i} mixes matrix and TRS transforms")
                    local = np.array(node["matrix"], float).reshape(4, 4).T
                    m = np.broadcast_to(local, (frames, 4, 4))
                else:
                    m = np.tile(np.eye(4), (frames, 1, 1))
                    m[:, :3, :3] = rotations(track("rotation", [0, 0, 0, 1]))
                    m[:, :3, :3] *= track("scale", [1, 1, 1])[:, None]
                    m[:, :3, 3] = track("translation", [0, 0, 0])
                world[i] = place(self.parent[i]) @ m if i in self.parent else m
            return world[i]

        matrices = np.stack([place(i) for i in self.joints], 1) @ self.inverse
        morphs = moved.pop((self.mesh_node, "weights"), np.tile(self.defaults, (frames, 1)))
        if any(i not in world for i, _ in moved):
            raise CheckError(f"'{clip}' animates a node outside the skeleton")
        if not np.isfinite(matrices).all() or not ((morphs >= 0) & (morphs <= 1)).all():
            raise CheckError(f"'{clip}' has invalid transforms or morph weights")
        # The renderer applies the pose's byte weights in bind space, before skinning.
        return matrices, np.floor(morphs * 255 + 0.5) / 255

    def skinned(
        self, matrices: np.ndarray, morphs: np.ndarray, vertices: np.ndarray | None = None
    ) -> np.ndarray:
        pick = slice(None) if vertices is None else vertices
        points, joints, weights = (
            self.points[pick], self.skin_joints[pick], self.skin_weights[pick],
        )  # fmt: skip
        deltas = [delta[pick] for delta in self.deltas]
        out = np.zeros((len(matrices), len(points), 3))
        for f, m in enumerate(matrices):
            base = points
            for weight, delta in zip(morphs[f], deltas, strict=True):
                if weight:
                    base = base + weight * delta
            for k in range(joints.shape[1]):
                a = m[joints[:, k]]
                moved = np.einsum("nij,nj->ni", a[:, :3, :3], base) + a[:, :3, 3]
                out[f] += weights[:, k : k + 1] * moved
        return out


def cloth_movement(figure: Figure) -> list[dict]:
    """Every clip at 60 frames a second, every cloth point: movement seen from its parent joint."""
    names = figure.names
    index = {n: i for i, n in enumerate(names)}
    rest = np.linalg.inv(figure.inverse)[:, :3, 3]
    groups = []
    for cloth, prefixes, parents, limb in CLOTH:
        hung = [i for i, n in enumerate(names) if n.startswith(prefixes)]
        if not hung:
            continue
        weight = (figure.skin_weights * np.isin(figure.skin_joints, hung)).sum(1)
        vertices = np.nonzero(weight >= 0.5)[0]
        if not len(vertices):
            raise CheckError(f"the {cloth} has no vertices to sample")
        parent = next((index[p] for p in parents if p in index), None)
        chains = [[index.get(j + side) for j in limb] for side in "lr"]
        if parent is None or any(None in c for c in chains):
            raise CheckError(f"the {cloth} hangs on a skeleton without {parents[0]} or {limb}")
        groups.append((cloth, vertices, parent, chains))
    if groups and not figure.clips:
        raise CheckError("the clothing has no clips to sample")
    rows = []
    for clip in figure.clips:
        frames = max(4, round(figure.length(clip) * FRAMES_PER_SECOND))
        matrices, morphs = figure.sample(clip, frames)
        for cloth, vertices, parent, chains in groups:
            inverse = np.linalg.inv(matrices[:, parent])

            def local(points: np.ndarray, m: np.ndarray = inverse) -> np.ndarray:
                return np.einsum("fij,fvj->fvi", m[:, :3, :3], points) + m[:, None, :3, 3]

            limb_step = longest = 0.0
            for chain in chains:
                top = rest[chain[0]]
                reach = np.linalg.norm(figure.points[vertices] - top, axis=1).max()
                longest = max(longest, reach)
                path = []
                for a, b in zip(chain, chain[1:], strict=False):
                    for u in np.linspace(0, 1, 9):
                        point = rest[a] * (1 - u) + rest[b] * u
                        if np.linalg.norm(point - top) <= reach:
                            m = matrices[:, a]
                            path.append(np.einsum("fij,j->fi", m[:, :3, :3], point) + m[:, :3, 3])
                moved = local(np.stack(path, 1))
                step = np.linalg.norm(np.roll(moved, -1, 0) - moved, axis=2)
                limb_step = max(limb_step, step.max())
            swing = math.sqrt(2 * GRAVITY * longest * (1 - math.cos(math.pi / 4)))
            limit = limb_step + swing / FRAMES_PER_SECOND
            x = local(figure.skinned(matrices, morphs, vertices))
            after, before = np.roll(x, -1, 0), np.roll(x, 1, 0)
            step = np.linalg.norm(after - x, axis=2)
            change = np.linalg.norm(after - 2 * x + before, axis=2)
            rows.append(
                {
                    "clip": clip,
                    "cloth": cloth,
                    "step": step.max(),
                    "frame": int(step.max(1).argmax()),
                    "change": change.max(),
                    "limit": limit,
                    "ok": bool(max(step.max(), change.max()) <= limit),
                }
            )
    return rows


def drawn(points: np.ndarray, depth: np.ndarray, triangles: np.ndarray, size: int) -> np.ndarray:
    """The nearest triangle at every pixel, -1 where there is none."""
    corners = points[triangles]
    longest = np.max([np.abs(corners[:, i] - corners[:, (i + 1) % 3]).max(1) for i in range(3)], 0)
    nearest = np.full(size * size, -1e9)
    image = np.full(size * size, -1)
    low = 0
    # Small triangles are drawn many at a time as evenly spaced points, large ones pixel by pixel.
    for m in (1, 2, 4, 8, 16, 32):
        use = (longest * 1.5 > low) & (longest * 1.5 <= m)
        low = m
        if not use.any():
            continue
        i, j = np.meshgrid(np.arange(m + 1), np.arange(m + 1), indexing="ij")
        inside = i + j <= m
        i, j = i[inside] / m, j[inside] / m
        mix = np.stack([1 - i - j, i, j], 1)
        at = np.rint(np.einsum("pk,tkc->tpc", mix, corners[use]).reshape(-1, 2)).astype(int)
        near = np.einsum("pk,tk->tp", mix, depth[triangles[use]]).ravel()
        source = np.repeat(np.nonzero(use)[0], len(mix))
        seen = ((at >= 0) & (at < size)).all(1)
        pixel, near, source = at[seen, 0] * size + at[seen, 1], near[seen], source[seen]
        order = np.argsort(near, kind="stable")
        pixel, near, source = pixel[order], near[order], source[order]
        front = near >= nearest[pixel]
        nearest[pixel[front]] = near[front]
        image[pixel[front]] = source[front]
    image, nearest = image.reshape(size, size), nearest.reshape(size, size)
    for t in np.nonzero(longest * 1.5 > low)[0]:
        a, b, c = corners[t]
        area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])
        first = np.maximum(np.ceil(corners[t].min(0)), 0).astype(int)
        last = np.minimum(np.floor(corners[t].max(0)), size - 1).astype(int) + 1
        if abs(area) < 1e-9 or (first >= last).any():
            continue
        x, y = np.ogrid[first[0] : last[0], first[1] : last[1]]
        v = ((x - a[0]) * (c[1] - a[1]) - (y - a[1]) * (c[0] - a[0])) / area
        w = ((b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0])) / area
        near = depth[triangles[t]] @ np.stack([1 - v - w, v, w]).reshape(3, -1)
        near = near.reshape(v.shape)
        square = (slice(first[0], last[0]), slice(first[1], last[1]))
        front = (v >= -1e-9) & (w >= -1e-9) & (v + w <= 1 + 1e-9) & (near >= nearest[square])
        nearest[square][front] = near[front]
        image[square][front] = t
    return image


def look(
    points: np.ndarray,
    triangles: np.ndarray,
    azimuth: float,
    elevation: float,
    centre: np.ndarray,
    half: float,
    size: int,
) -> np.ndarray:
    """A square view `2 * half` metres wide. Azimuth 0 looks at the face, 90 at the left side."""
    a, e = math.radians(azimuth), math.radians(elevation)
    right = np.array([math.cos(a), 0.0, -math.sin(a)])
    towards = np.array([math.sin(a) * math.cos(e), math.sin(e), math.cos(a) * math.cos(e)])
    up = np.cross(towards, right)
    flat = np.stack([(points - centre) @ right, (points - centre) @ up], 1)
    return drawn(flat / half * size / 2 + size / 2, points @ towards, triangles, size)


def outside(free: np.ndarray) -> np.ndarray:
    """The free pixels that are joined to the edge of the picture."""
    found = np.zeros_like(free)
    found[0], found[-1] = free[0], free[-1]
    found[:, 0], found[:, -1] = free[:, 0], free[:, -1]
    while True:
        grown = found.copy()
        for axis in (0, 1):
            for flip in (False, True):
                f, g = np.moveaxis(free, axis, 0), np.moveaxis(grown, axis, 0)
                if flip:
                    f, g = f[::-1], g[::-1]
                for i in range(1, len(g)):
                    g[i] |= g[i - 1] & f[i]
        if (grown == found).all():
            return found
        found = grown


def crossings(points: np.ndarray, edges: np.ndarray, triangles: np.ndarray) -> int:
    """How many times one of the edges passes through one of the triangles."""
    if not len(edges) or not len(triangles):
        return 0
    a, b = points[edges[:, 0]], points[edges[:, 1]]
    v0, v1, v2 = (points[triangles[:, i]] for i in range(3))
    e1, e2 = v1 - v0, v2 - v0
    normal = np.cross(e1, e2)
    size = (normal * normal).sum(1) + 1e-30
    t_low, t_high = np.minimum(np.minimum(v0, v1), v2), np.maximum(np.maximum(v0, v1), v2)
    e_low, e_high = np.minimum(a, b), np.maximum(a, b)
    near = np.nonzero(((e_high >= t_low.min(0)) & (e_low <= t_high.max(0))).all(1))[0]
    total = 0
    for start in range(0, len(near), 600):
        i = near[start : start + 600]
        meet = np.ones((len(i), len(triangles)), bool)
        for d in range(3):
            meet &= e_high[i, None, d] >= t_low[None, :, d]
            meet &= e_low[i, None, d] <= t_high[None, :, d]
        p, q = np.nonzero(meet)
        p = i[p]
        da = ((a[p] - v0[q]) * normal[q]).sum(1)
        db = ((b[p] - v0[q]) * normal[q]).sum(1)
        through = da * db < 0
        p, q, da, db = p[through], q[through], da[through], db[through]
        x = a[p] + (b[p] - a[p]) * (da / (da - db))[:, None] - v0[q]
        u = (np.cross(x, e2[q]) * normal[q]).sum(1) / size[q]
        w = (np.cross(e1[q], x) * normal[q]).sum(1) / size[q]
        total += int(((u >= 0) & (w >= 0) & (u + w <= 1)).sum())
    return total


def view_angles(views: list) -> list:
    if not isinstance(views, list) or not views or any(
        type(angle) not in (int, float) or not math.isfinite(angle) for angle in views
    ):
        raise CheckError("views must list at least one finite angle")
    return views


class Looks:
    """The checks of one race's limits file. Lengths in files are centimetres, areas cm2."""

    def __init__(self, figure: Figure, parts: dict) -> None:
        if parts.get("schema") != PARTS_SCHEMA:
            raise CheckError(f"the parts file must have schema {PARTS_SCHEMA}")
        self.figure = figure
        name = np.full(len(figure.points), "", object)
        for part, first, count in parts["parts"]:
            name[first : first + count] = part
        if parts.get("vertices") != len(name) or (name == "").any():
            raise CheckError("the parts file belongs to another export")
        self.part = name[figure.triangles[:, 0]]
        self.poses: dict[tuple[str, int], np.ndarray] = {}

    def of(self, *names: str) -> np.ndarray:
        if any(not isinstance(name, str) or not name for name in names):
            raise CheckError("part names must be nonempty strings")
        found = np.array([p.startswith(tuple(names)) for p in self.part])
        if not found.any():
            raise CheckError(f"no part begins with {' or '.join(names)}")
        return found

    def pose(self, clip: str, frames: int) -> np.ndarray:
        if type(frames) is not int or frames <= 0:
            raise CheckError("frames must be a positive integer")
        if (clip, frames) not in self.poses:
            self.poses[clip, frames] = self.figure.skinned(*self.figure.sample(clip, frames))
        return self.poses[clip, frames]

    def centre(self, points: np.ndarray, triangles: np.ndarray) -> np.ndarray:
        return points[np.unique(self.figure.triangles[triangles])].mean(0)

    def ground(self, clip: str, frames: int, below_cm: float, above_cm: float) -> tuple[bool, str]:
        low = 100 * self.pose(clip, frames)[:, :, 1].min(1)
        ok = low.min() > -below_cm and low.max() < above_cm
        text = f"lowest point between {low.min():.1f} and {low.max():.1f} cm"
        return ok, f"{text}; allowed -{below_cm} to {above_cm}"

    def crossings(
        self, clip: str, frames: int, parts: list, cover: list, fewer_than: int
    ) -> tuple[bool, str]:
        t = self.figure.triangles[self.of(*parts)]
        pairs = np.sort(np.vstack([t[:, [0, 1]], t[:, [1, 2]], t[:, [2, 0]]]), 1)
        edges = np.unique(pairs, axis=0)
        sheet = self.figure.triangles[self.of(*cover)]
        total = sum(crossings(x, edges, sheet) for x in self.pose(clip, frames))
        return total < fewer_than, f"{total} edges pass through; needs fewer than {fewer_than}"

    def islands(
        self, clip: str, frames: int, cover: list, views: list, less_than_cm2: float
    ) -> tuple[bool, str]:
        half, size, worst = 0.62, 420, (0.0, 0, 0)
        cloth = self.of(*cover)
        angles = view_angles(views)
        for f, x in enumerate(self.pose(clip, frames)):
            centre = self.centre(x, cloth)
            for azimuth in angles:
                image = look(x, self.figure.triangles, azimuth, 0, centre, half, size)
                covered = (image >= 0) & cloth[np.maximum(image, 0)]
                if not covered.any():
                    raise CheckError(f"no cover visible in '{clip}' frame {f}, view {azimuth}")
                spot = ~covered & ~outside(~covered) & (image >= 0)
                worst = max(worst, (spot.sum() * (200 * half / size) ** 2, f, azimuth))
        text = f"largest {worst[0]:.1f} cm2 (frame {worst[1]} of {frames}, view {worst[2]})"
        return worst[0] < less_than_cm2, f"{text}; needs less than {less_than_cm2}"

    def visible_share(
        self, clip: str, parts: list, around: list, views: list, more_than: float
    ) -> tuple[bool, str]:
        x = self.pose(clip, 1)[0]
        part = self.of(*parts)
        centre = self.centre(x, self.of(*around))
        shares = []
        for azimuth in view_angles(views):
            image = look(x, self.figure.triangles, azimuth, 0, centre, 0.2, 700)
            alone = look(x, self.figure.triangles[part], azimuth, 0, centre, 0.2, 700)
            seen = (part[np.maximum(image, 0)] & (image >= 0)).sum()
            area = (alone >= 0).sum()
            if not area:
                raise CheckError(f"no part to measure in '{clip}' view {azimuth}")
            shares.append(seen / area)
        share = float(np.mean(shares))
        return share > more_than, f"{share:.0%} is not hidden; needs more than {more_than:.0%}"

    def outline(self, clip: str, parts: list, body: list, less_than_cm: float) -> tuple[bool, str]:
        half, size = 0.16, 600
        x = self.pose(clip, 1)[0]
        both = np.nonzero(self.of(*parts) | self.of(*body))[0]
        outer = self.of(*parts)[both]
        centre = self.centre(x, self.of(*parts))
        image = look(x, self.figure.triangles[both], 90, 0, centre, half, size)
        u, v = np.nonzero((image >= 0) & outer[np.maximum(image, 0)])
        middle = self.centre(x, self.of(*body)) - centre
        # Seen from the left side the picture's right is the figure's back.
        u, v = (
            u * 2 * half / size - half + middle[2],
            v * 2 * half / size - half - middle[1],
        )
        angle, radius = np.degrees(np.arctan2(v, u)), np.hypot(u, v)
        reach = []
        for a in range(int(angle.min()) + 1, int(angle.max())):
            near = radius[np.abs(angle - a) < 0.75]
            reach.append(near.max() if len(near) else 0.0)
        if not reach:
            raise CheckError(f"no outline to measure in '{clip}'")
        reach_ = np.array(reach)
        lower = np.minimum(np.maximum.accumulate(reach_), np.maximum.accumulate(reach_[::-1])[::-1])
        notch = float(100 * (lower - reach_).max())
        return notch < less_than_cm, f"deepest notch {notch:.1f} cm; needs less than {less_than_cm}"

    def folds(self, clip: str, parts: list, fewer_than: int) -> tuple[bool, str]:
        x = self.pose(clip, 1)[0]
        t = self.figure.triangles[self.of(*parts)]
        normal = np.cross(x[t[:, 1]] - x[t[:, 0]], x[t[:, 2]] - x[t[:, 0]])
        normal /= np.linalg.norm(normal, axis=1)[:, None] + 1e-12
        # Points that a texture seam splits are one point here.
        point = np.unique(np.round(x * 2e4).astype(np.int64), axis=0, return_inverse=True)[1].ravel()
        pairs = np.sort(
            np.vstack([point[t[:, [0, 1]]], point[t[:, [1, 2]]], point[t[:, [2, 0]]]]), 1
        )
        face = np.tile(np.arange(len(t)), 3)
        order = np.lexsort((pairs[:, 1], pairs[:, 0]))
        pairs, face = pairs[order], face[order]
        shared = (pairs[1:] == pairs[:-1]).all(1)
        if not shared.any():
            raise CheckError(f"no shared edges to measure in '{clip}'")
        turn = (normal[face[1:][shared]] * normal[face[:-1][shared]]).sum(1)
        sharp = int((np.degrees(np.arccos(np.clip(turn, -1, 1))) > 50).sum())
        return sharp < fewer_than, f"{sharp} sharp folds; needs fewer than {fewer_than}"

    def bare_band(
        self, clip: str, frames: int, parts: list, cover: list, around: list,
        band_cm: float, less_than_cm2: float,
    ) -> tuple[bool, str]:  # fmt: skip
        half, size, worst = 0.32, 320, (0.0, 0, 0)
        rest = self.pose("idle", 1)[0]
        t = self.figure.triangles
        top = rest[np.unique(t[self.of(*cover)]), 1].max()
        band = self.of(*parts) & (rest[t[:, 0], 1] > top - band_cm / 100)
        if not band.any():
            raise CheckError(f"no triangles to measure in the band in '{clip}'")
        for f, x in enumerate(self.pose(clip, frames)):
            centre = self.centre(x, self.of(*around))
            for azimuth in (-60, -30, 0, 30, 60):
                image = look(x, t, azimuth, 15, centre, half, size)
                area = band[image[image >= 0]].sum() * (200 * half / size) ** 2
                worst = max(worst, (float(area), f, azimuth))
        text = f"worst {worst[0]:.1f} cm2 (frame {worst[1]} of {frames}, view {worst[2]})"
        return worst[0] < less_than_cm2, f"{text}; needs less than {less_than_cm2}"

    KINDS = ("ground", "crossings", "islands", "visible_share", "outline", "folds", "bare_band")

    def run(self, check: dict) -> tuple[bool, str]:
        given = dict(check)
        given.pop("name", None)
        kind = given.pop("kind", None)
        if kind not in self.KINDS:
            raise CheckError(f"unknown kind of check: {kind!r}")
        try:
            return getattr(self, kind)(**given)
        except TypeError as error:
            raise CheckError(f"check '{check.get('name', kind)}': {error}") from None


def read_looks(path: Path) -> list[dict]:
    looks = json.loads(path.read_text(encoding="utf-8"))
    if looks.get("schema") != LOOKS_SCHEMA or not looks.get("checks"):
        raise CheckError(f"{path} must have schema {LOOKS_SCHEMA} and at least one check")
    return looks["checks"]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("figure", type=Path, help="the exported .glb")
    parser.add_argument("--parts", type=Path, help="which vertices belong to which part")
    parser.add_argument("--checks", type=Path, help="tools/assets/character_looks/<race>.json")
    args = parser.parse_args(argv)
    if (args.parts is None) != (args.checks is None):
        parser.error("--parts and --checks go together")
    bad = 0
    try:
        figure = Figure(args.figure)
        if args.checks:
            looks = Looks(figure, json.loads(args.parts.read_text(encoding="utf-8")))
            for check in read_looks(args.checks):
                ok, text = looks.run(check)
                bad += not ok
                print("PASS" if ok else "FAIL", f"{check.get('name', check['kind'])}: {text}")
        movement = cloth_movement(figure)
        if not movement and not args.checks:
            raise CheckError("no coat or cape to sample")
        for row in movement:
            bad += not row["ok"]
            print(
                "PASS" if row["ok"] else "FAIL",
                f"{row['clip']} {row['cloth']}: largest step {100 * row['step']:.1f} cm (frame "
                f"{row['frame']}), sudden change {100 * row['change']:.1f} cm; "
                f"allowed {100 * row['limit']:.1f}",
            )
    except (CheckError, OSError, LookupError, ValueError, TypeError, np.linalg.LinAlgError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    print(f"{bad} faults")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
