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
import os
import stat
import struct
import sys
from collections.abc import Iterator
from pathlib import Path

import numpy as np

PARTS_SCHEMA = "luminumbra.character_parts.v1"
LOOKS_SCHEMA = "luminumbra.character_looks.v1"
FRAMES_PER_SECOND = 60
GRAVITY = 9.81
MAX_GLB_BYTES = 512 * 1024 * 1024
MAX_GLB_JSON_BYTES = 16 * 1024 * 1024
MAX_JSON_BYTES = 4 * 1024 * 1024
MAX_ARRAY_BYTES = 512 * 1024 * 1024
# Use the importer's morph mesh bounds across all LOD0 primitives.
MAX_VERTICES = 1_000_000
MAX_INDICES = 3_000_000
MAX_BATCH_SAMPLES = 1_000_000
FLOAT32_MAX = float(np.finfo(np.float32).max)
MAX_FRAMES = 6000
MAX_SKINNED_SAMPLES = 32_000_000
MAX_JOINTS = 256
MAX_MORPHS = 4
GLB_MAGIC = b"glTF"
GLB_VERSION = 2
JSON_CHUNK = 0x4E4F534A
BIN_CHUNK = 0x004E4942
# Cloth hung on joints with these names, the joint it hangs from, and the limb that pushes it.
CLOTH = (
    ("coat", ("skirt_", "hem_"), ("hips",), ("thigh_", "shin_", "foot_")),
    ("cape", ("cape_",), ("chest", "spine_2", "spine"), ("upper_arm_", "forearm_", "hand_")),
)

COMPONENT = {5120: "i1", 5121: "u1", 5122: "<i2", 5123: "<u2", 5125: "<u4", 5126: "<f4"}
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}


class CheckError(RuntimeError):
    pass


class ArrayBudget:
    """Charge expanded arrays at eight bytes per component, even for packed accessors."""

    def __init__(self, used: int = 0) -> None:
        self.used = used

    def reserve(self, what: str, *shape: int) -> None:
        size = math.prod(shape) * 8
        if size > MAX_ARRAY_BYTES - self.used:
            raise CheckError(f"{what} exceeds the array budget ({MAX_ARRAY_BYTES} bytes)")
        self.used += size


def skinned_samples(frames: int, vertices: int, cached: int = 0) -> int:
    samples = cached + frames * vertices
    if samples > MAX_SKINNED_SAMPLES:
        raise CheckError("too many skinned vertex samples to allocate")
    return samples


def batches(indices: np.ndarray, samples_per_item: int) -> Iterator[np.ndarray]:
    """Bound temporary products such as the edge by triangle intersection table."""
    count = max(1, MAX_BATCH_SAMPLES // samples_per_item)
    for start in range(0, len(indices), count):
        yield indices[start : start + count]


def read_bounded(path: Path, limit: int, kind: str) -> bytes:
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0)
    descriptor = os.open(path, flags)
    with os.fdopen(descriptor, "rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise CheckError(f"{path} is not a regular file")
        if info.st_size > limit:
            raise CheckError(f"{path} exceeds the {kind} size limit ({limit} bytes)")
        data = stream.read(limit + 1)
        if len(data) > limit:
            raise CheckError(f"{path} exceeds the {kind} size limit ({limit} bytes)")
        return data


def _reject_json_constant(token: str) -> None:
    raise CheckError(f"invalid JSON constant {token!r}")


def _json_number(token: str) -> int | float:
    # Check the text before converting an arbitrarily long integer. Keep indices integral.
    number = float(token)
    if not math.isfinite(number):
        raise CheckError("JSON numbers must be finite and fit in a float")
    return number if any(c in token for c in ".eE") else int(token)


def parse_json_object(raw: bytes, what: str) -> dict:
    try:
        document = json.loads(
            raw.decode("utf-8").rstrip(" \t\r\n\0"),
            parse_constant=_reject_json_constant,
            parse_float=_json_number,
            parse_int=_json_number,
        )
    except RecursionError:
        raise CheckError(f"{what} is nested too deeply") from None
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise CheckError(f"{what} is not valid JSON: {error}") from None
    if not isinstance(document, dict):
        raise CheckError(f"{what} must be a JSON object")
    return document


def read_json(path: Path, what: str) -> dict:
    return parse_json_object(read_bounded(path, MAX_JSON_BYTES, "JSON"), what)


def read_glb(path: Path) -> tuple[dict, memoryview]:
    data = read_bounded(path, MAX_GLB_BYTES, "GLB")
    if len(data) < 12:
        raise CheckError(f"{path} is not a binary glTF file")
    magic, version, declared_length = struct.unpack_from("<4sII", data, 0)
    if magic != GLB_MAGIC:
        raise CheckError(f"{path} is not a binary glTF file")
    if version != GLB_VERSION:
        raise CheckError(f"{path} has unsupported GLB version {version}")
    if declared_length != len(data):
        raise CheckError(f"{path} has a truncated or mismatched GLB header length")
    offset = 12
    document = None
    binary = None
    while offset < len(data):
        if offset + 8 > len(data):
            raise CheckError(f"{path} has a truncated GLB chunk header")
        chunk_length, chunk_type = struct.unpack_from("<II", data, offset)
        offset += 8
        end = offset + chunk_length
        if end > len(data):
            raise CheckError(f"{path} has a truncated GLB chunk")
        if document is None and chunk_type != JSON_CHUNK:
            raise CheckError(f"{path} must start with a JSON chunk")
        if chunk_type == JSON_CHUNK:
            if document is not None:
                raise CheckError(f"{path} must contain exactly one JSON chunk")
            if chunk_length > MAX_GLB_JSON_BYTES:
                raise CheckError(f"{path} exceeds the GLB JSON size limit")
            document = parse_json_object(data[offset:end], f"{path} JSON chunk")
        elif chunk_type == BIN_CHUNK:
            if binary is not None:
                raise CheckError(f"{path} must contain exactly one BIN chunk")
            binary = memoryview(data)[offset:end]
        offset = end
    if document is None:
        raise CheckError(f"{path} must start with a JSON chunk")
    asset = document.get("asset")
    if not isinstance(asset, dict) or asset.get("version") != "2.0":
        raise CheckError(f"{path} must have glTF asset.version 2.0")
    if binary is None:
        raise CheckError(f"{path} must contain exactly one BIN chunk")
    buffers = document.get("buffers")
    if not isinstance(buffers, list) or len(buffers) != 1 or not isinstance(buffers[0], dict):
        raise CheckError(f"{path} must declare exactly one embedded buffer")
    if "uri" in buffers[0]:
        raise CheckError(f"{path} must use the embedded BIN buffer")
    byte_length = buffers[0].get("byteLength")
    if type(byte_length) is not int or not 0 <= byte_length <= len(binary):
        raise CheckError(f"{path} buffer byteLength exceeds its BIN chunk")
    return document, binary[:byte_length]


def object_list(doc: dict, key: str, required: bool = False) -> list[dict]:
    if key not in doc:
        if required:
            raise CheckError(f"missing glTF '{key}' array")
        return []
    items = doc[key]
    if not isinstance(items, list) or any(not isinstance(item, dict) for item in items):
        raise CheckError(f"glTF '{key}' must be a list of JSON objects")
    return items


def valid_index(value: object, count: int, what: str) -> int:
    if type(value) is not int or not 0 <= value < count:
        raise CheckError(f"invalid {what} index {value!r}")
    return value


def finite_number(value: object, limit: float = sys.float_info.max) -> bool:
    # Python compares large ints to floats safely, but math.isfinite converts them first.
    return type(value) in (int, float) and -limit <= value <= limit


def float_vector(value: object, length: int, what: str) -> np.ndarray:
    if (
        not isinstance(value, list)
        or len(value) != length
        or any(not finite_number(x, FLOAT32_MAX) for x in value)
    ):
        raise CheckError(f"{what} must list {length} finite numbers")
    return np.asarray(value, dtype=float)


def node_label(nodes: list[dict], index: int) -> str:
    name = nodes[index].get("name")
    return f"node {index} ('{name}')" if isinstance(name, str) and name else f"node {index}"


def unit(q: np.ndarray) -> np.ndarray:
    q = np.asarray(q, dtype=float)
    norm = np.linalg.norm(q, axis=1, keepdims=True)
    if not np.isfinite(q).all() or not np.isfinite(norm).all() or (norm == 0).any():
        raise CheckError("a rotation key has zero length")
    return q / norm


def rotations(q: np.ndarray) -> np.ndarray:
    # MatrixFromJointPose uses the copied float components directly. Only slerp normalizes.
    q = np.asarray(q, dtype=np.float32)
    if not np.isfinite(q).all() or not q.any(axis=1).all():
        raise CheckError("a rotation key is non-finite or has zero length")
    x, y, z, w = q.T
    rows = [
        1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
        2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
        2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y),
    ]  # fmt: skip
    return np.stack(rows, -1).reshape(-1, 3, 3)


def slerp(a: np.ndarray, b: np.ndarray, part: np.ndarray) -> np.ndarray:
    """Shortest arc, with the same near-parallel cutoff as AnimationRuntime::SlerpQuat."""
    a, b = unit(a), unit(b)
    dot = (a * b).sum(1, keepdims=True)
    b = np.where(dot < 0, -b, b)
    value = a + (b - a) * part
    arc = np.abs(dot[:, 0]) <= 0.9995
    angle = np.arccos(np.clip(np.abs(dot[arc]), 0.0, 1.0))
    value[arc] = (
        a[arc] * np.sin((1 - part[arc]) * angle) + b[arc] * np.sin(part[arc] * angle)
    ) / np.sin(angle)
    return unit(value)


class Figure:
    """The skinned LOD0 mesh with its clips. Up is +y and the figure looks along +z."""

    def __init__(self, path: Path) -> None:
        self.doc, self.blob = read_glb(path)
        self.nodes = object_list(self.doc, "nodes")
        meshes = object_list(self.doc, "meshes", required=True)
        skins = object_list(self.doc, "skins")
        self.accessors = object_list(self.doc, "accessors", required=True)
        self.views = object_list(self.doc, "bufferViews", required=True)
        skinned = []
        for i, n in enumerate(self.nodes):
            if "mesh" in n and "skin" in n:
                valid_index(n["mesh"], len(meshes), "mesh")
                valid_index(n["skin"], len(skins), "skin")
                skinned.append(i)
        # Only a standalone mesh can omit the level. Node order is unrelated to detail.
        asset_extras = self.doc["asset"].get("extras")
        standalone = len(skinned) == 1 and not (
            isinstance(asset_extras, dict) and "body_role" in asset_extras
        )
        lod0 = []
        for i in skinned:
            mesh_extras = meshes[self.nodes[i]["mesh"]].get("extras")
            extras = mesh_extras if isinstance(mesh_extras, dict) else {}
            level = extras.get("body_lod", 0 if standalone else None)
            if type(level) is int and level == 0:
                lod0.append(i)
        if len(lod0) != 1:
            raise CheckError(f"{path} needs exactly one skinned LOD0 mesh")
        self.mesh_node = lod0[0]
        node = self.nodes[self.mesh_node]
        mesh = meshes[node["mesh"]]
        skin = skins[node["skin"]]
        raw_joints = skin.get("joints")
        if not isinstance(raw_joints, list) or not 1 <= len(raw_joints) <= MAX_JOINTS:
            raise CheckError(f"skin must list between 1 and {MAX_JOINTS} joints")
        self.joints = [valid_index(j, len(self.nodes), "joint") for j in raw_joints]
        if len(set(self.joints)) != len(self.joints):
            raise CheckError("skin joints must refer to distinct nodes")
        self.names = []
        for i in self.joints:
            raw_name = self.nodes[i].get("name", "")
            if not isinstance(raw_name, str):
                raise CheckError(f"node {i} name must be a string")
            self.names.append(raw_name)
        self.parent: dict[int, int] = {}
        for i, n in enumerate(self.nodes):
            children = n.get("children", [])
            if not isinstance(children, list):
                raise CheckError(f"{node_label(self.nodes, i)} children must be a list")
            for c in children:
                child = valid_index(c, len(self.nodes), "child node")
                if child in self.parent:
                    raise CheckError(f"{node_label(self.nodes, child)} has more than one parent")
                self.parent[child] = i
        self.transforms = self.skeleton_order()
        self.geometry = ArrayBudget()
        if "inverseBindMatrices" not in skin:
            raise CheckError("each joint needs an inverse bind matrix")
        inverse = self.read(
            skin["inverseBindMatrices"],
            components=(5126,),
            types=("MAT4",),
            normalized=False,
            max_count=len(self.joints),
        )
        if inverse.shape != (len(self.joints), 16):
            raise CheckError("each joint needs an inverse bind matrix")
        self.inverse = inverse.reshape(-1, 4, 4).transpose(0, 2, 1).astype(float)
        col_scale = np.linalg.norm(self.inverse[:, :3, :3], axis=1).prod(axis=1)
        det = np.abs(np.linalg.det(self.inverse[:, :3, :3]))
        if not np.array_equal(
            self.inverse[:, 3], np.broadcast_to([0.0, 0.0, 0.0, 1.0], (len(self.joints), 4))
        ) or (det <= 1e-12 * col_scale).any():
            raise CheckError("inverse bind matrices must be finite, affine and nonsingular")
        points, joints, weights, triangles = [], [], [], []
        start = index_count = 0
        primitives = mesh.get("primitives")
        if not isinstance(primitives, list) or not primitives or any(
            not isinstance(p, dict) for p in primitives
        ):
            raise CheckError("LOD0 mesh must contain at least one primitive")
        for primitive in primitives:
            mode = primitive.get("mode", 4)
            if type(mode) is not int or mode != 4:
                raise CheckError("LOD0 must use triangles")
            attributes = primitive.get("attributes")
            if not isinstance(attributes, dict):
                raise CheckError("LOD0 primitive attributes must be a JSON object")
            if any(
                k.startswith(("JOINTS_", "WEIGHTS_")) and k not in ("JOINTS_0", "WEIGHTS_0")
                for k in attributes
            ):
                raise CheckError("multiple sets of skin weights are unsupported")
            raw_targets = primitive.get("targets", [])
            if not isinstance(raw_targets, list) or any(
                not isinstance(t, dict) for t in raw_targets
            ):
                raise CheckError("LOD0 morph targets must be a list of JSON objects")
            if len(raw_targets) > MAX_MORPHS:
                raise CheckError(f"LOD0 supports at most {MAX_MORPHS} morph targets")
            if raw_targets and len(primitives) != 1:
                raise CheckError("morph targets need a single LOD0 primitive")
            for required_attr in ("POSITION", "JOINTS_0", "WEIGHTS_0"):
                if required_attr not in attributes:
                    raise CheckError(f"LOD0 primitive is missing {required_attr}")
            if "indices" not in primitive:
                raise CheckError("LOD0 primitive is missing indices")
            pos = self.read(
                attributes["POSITION"],
                components=(5126,),
                types=("VEC3",),
                normalized=False,
                max_count=MAX_VERTICES - start,
            ).astype(float)
            jnt = self.read(
                attributes["JOINTS_0"],
                components=(5121, 5123),
                types=("VEC4",),
                normalized=False,
                max_count=len(pos),
            ).astype(int)
            wgt_acc_idx = valid_index(attributes["WEIGHTS_0"], len(self.accessors), "accessor")
            wgt_norm = self.accessors[wgt_acc_idx].get("normalized", False)
            wgt_comps = (5121, 5123) if wgt_norm is True else (5126,)
            wgt = self.read(
                wgt_acc_idx,
                components=wgt_comps,
                types=("VEC4",),
                normalized=bool(wgt_norm),
                max_count=len(pos),
            ).astype(float, copy=False)
            if len(jnt) != len(pos) or len(wgt) != len(pos):
                raise CheckError("LOD0 primitive attribute counts must match")
            if (jnt < 0).any() or (jnt >= len(self.joints)).any():
                raise CheckError("JOINTS_0 references an index outside the skin")
            idx = self.read(
                primitive["indices"],
                components=(5121, 5123, 5125),
                types=("SCALAR",),
                normalized=False,
                max_count=MAX_INDICES - index_count,
            ).astype(int).ravel()
            if len(idx) % 3 != 0:
                raise CheckError("LOD0 triangle index count must be a multiple of three")
            if (idx < 0).any() or (idx >= len(pos)).any():
                raise CheckError("LOD0 index is outside the primitive's vertex range")
            points.append(pos)
            joints.append(jnt)
            weights.append(wgt)
            idx += start
            triangles.append(idx.reshape(-1, 3))
            start += len(pos)
            index_count += len(idx)
        self.points = np.concatenate(points)
        self.skin_joints = np.concatenate(joints)
        self.skin_weights = np.concatenate(weights)
        total = self.skin_weights.sum(1, keepdims=True)
        if (total <= 0).any() or (self.skin_weights < 0).any():
            raise CheckError("each vertex needs positive skin weight")
        self.skin_weights /= total
        self.triangles = np.concatenate(triangles)
        targets = primitives[0].get("targets", [])
        self.deltas = []
        for target in targets:
            if "POSITION" in target:
                delta = self.read(
                    target["POSITION"],
                    components=(5126,),
                    types=("VEC3",),
                    normalized=False,
                    max_count=len(self.points),
                ).astype(float)
                if delta.shape != self.points.shape:
                    raise CheckError("the LOD0 morph targets and weights do not match the mesh")
            else:
                self.geometry.reserve("morph target", *self.points.shape)
                delta = np.zeros_like(self.points)
            self.deltas.append(delta)
        if "weights" in node:
            raw_defaults = node["weights"]
        elif "weights" in mesh:
            raw_defaults = mesh["weights"]
        else:
            raw_defaults = [0.0] * len(targets)
        self.defaults = float_vector(raw_defaults, len(targets), "LOD0 morph weights")
        self.clips = {}
        for i, animation in enumerate(object_list(self.doc, "animations")):
            raw_name = animation.get("name")
            if raw_name is not None and not isinstance(raw_name, str):
                raise CheckError(f"animation {i} name must be a string")
            name = raw_name or f"anim{i}"
            if name in self.clips:
                raise CheckError(f"duplicate clip '{name}'")
            object_list(animation, "channels", required=True)
            object_list(animation, "samplers", required=True)
            self.clips[name] = animation

    def skeleton_order(self) -> list[int]:
        """Include each ancestor once, ahead of its children, before allocating any frames."""
        ordered = []
        placed = set()
        for joint in self.joints:
            chain = []
            node = joint
            while node is not None and node not in placed:
                if node in chain:
                    raise CheckError(f"{node_label(self.nodes, node)} is part of a hierarchy cycle")
                if len(ordered) + len(chain) >= MAX_JOINTS:
                    raise CheckError(f"joint ancestors exceed the {MAX_JOINTS}-transform limit")
                chain.append(node)
                node = self.parent.get(node)
            ordered.extend(reversed(chain))
            placed.update(chain)
        return ordered

    def read(
        self,
        index: int,
        *,
        components: tuple[int, ...] | None = None,
        types: tuple[str, ...] | None = None,
        normalized: bool | None = None,
        budget: ArrayBudget | None = None,
        max_count: int | None = None,
    ) -> np.ndarray:
        idx = valid_index(index, len(self.accessors), "accessor")
        accessor = self.accessors[idx]
        if "sparse" in accessor:
            raise CheckError("sparse accessors are unsupported")
        view_idx = valid_index(accessor.get("bufferView"), len(self.views), "bufferView")
        view = self.views[view_idx]
        if type(view.get("buffer")) is not int or view["buffer"] != 0:
            raise CheckError(f"bufferView {view_idx} must reference buffer 0")
        comp = accessor.get("componentType")
        acc_type = accessor.get("type")
        if type(comp) is not int or comp not in COMPONENT or not isinstance(acc_type, str) or acc_type not in WIDTH:
            raise CheckError(f"accessor {idx} has an unsupported format")
        is_norm = accessor.get("normalized", False)
        if type(is_norm) is not bool:
            raise CheckError(f"accessor {idx} has an invalid normalized flag")
        if is_norm and comp == 5126:
            raise CheckError(f"accessor {idx} cannot normalize float components")
        if components is not None and comp not in components:
            raise CheckError(f"accessor {idx} has unsupported componentType {comp}")
        if types is not None and acc_type not in types:
            raise CheckError(f"accessor {idx} has unsupported type {acc_type!r}")
        if normalized is not None and is_norm != normalized:
            raise CheckError(f"accessor {idx} has unexpected normalized={is_norm}")
        count = accessor.get("count")
        if type(count) is not int or count <= 0:
            raise CheckError(f"accessor {idx} has an invalid count")
        if max_count is not None and count > max_count:
            raise CheckError(f"accessor {idx} exceeds the LOD0 geometry limit")
        kind = np.dtype(COMPONENT[comp])
        width = WIDTH[acc_type]
        element_size = kind.itemsize * width
        raw_stride = view.get("byteStride")
        if raw_stride is not None:
            if (
                type(raw_stride) is not int
                or raw_stride < element_size
                or raw_stride > 252
                or raw_stride % 4 != 0
            ):
                raise CheckError(f"accessor {idx} has an invalid bufferView byteStride")
            stride = raw_stride
        else:
            stride = element_size
        view_offset = view.get("byteOffset", 0)
        view_length = view.get("byteLength")
        acc_offset = accessor.get("byteOffset", 0)
        if (
            any(type(x) is not int or x < 0 for x in (view_offset, view_length, acc_offset))
            or view_offset % kind.itemsize != 0
            or acc_offset % kind.itemsize != 0
        ):
            raise CheckError(f"accessor {idx} has invalid byte offsets or alignment")
        offset = view_offset + acc_offset
        view_end = view_offset + view_length
        if view_end > len(self.blob):
            raise CheckError(f"bufferView {view_idx} exceeds the GLB binary chunk")
        if offset + (count - 1) * stride + element_size > view_end:
            raise CheckError(f"accessor {idx} exceeds its bufferView")
        # Each use expands independently, even if many primitives share one accessor.
        (budget or self.geometry).reserve(f"accessor {idx}", count, width)
        values = np.ndarray((count, width), kind, self.blob, offset, (stride, kind.itemsize))
        if not len(values) or not np.isfinite(values).all():
            raise CheckError(f"accessor {idx} is empty or has non-finite values")
        if is_norm:
            scaled = values / np.iinfo(kind).max
            return np.maximum(scaled, -1.0) if comp in (5120, 5122) else scaled
        return values

    def length(self, clip: str) -> float:
        if clip not in self.clips:
            raise CheckError(f"the figure has no '{clip}' clip")
        animation = self.clips[clip]
        samplers = animation["samplers"]
        budget = ArrayBudget(self.geometry.used)
        lengths = []
        for c in animation["channels"]:
            sampler_idx = valid_index(c.get("sampler"), len(samplers), "sampler")
            lengths.append(
                self.read(
                    samplers[sampler_idx].get("input"),
                    components=(5126,),
                    types=("SCALAR",),
                    normalized=False,
                    budget=budget,
                ).max()
            )
        if not lengths or max(lengths) <= 0:
            raise CheckError(f"'{clip}' has no duration to sample")
        return float(max(lengths))

    def sample(
        self, clip: str, frames: int, *, budget: ArrayBudget | None = None
    ) -> tuple[np.ndarray, np.ndarray]:
        """Joint matrices and morph weights at evenly spaced times around the clip."""
        if type(frames) is not int or frames <= 0:
            raise CheckError("frames must be a positive integer")
        if frames > MAX_FRAMES:
            raise CheckError(f"frames exceeds the limit ({MAX_FRAMES})")
        if budget is None:
            budget = ArrayBudget(self.geometry.used)
        transforms = len(self.transforms) + len(self.joints)
        budget.reserve("world and joint matrices", frames, transforms, 16)
        budget.reserve("morph weights", frames, len(self.deltas))
        # Compare STEP boundaries at the same precision as the keys and the animation runtime.
        times = (np.arange(frames) / frames * self.length(clip)).astype(np.float32)
        moved = {}
        samplers = self.clips[clip]["samplers"]
        for channel in self.clips[clip]["channels"]:
            target = channel.get("target")
            if not isinstance(target, dict):
                raise CheckError(f"'{clip}' has an invalid channel target")
            node = valid_index(target.get("node"), len(self.nodes), "channel target node")
            path = target.get("path")
            if not isinstance(path, str):
                raise CheckError(f"'{clip}' has an invalid channel path")
            if path != "weights" and node not in self.transforms:
                raise CheckError(f"'{clip}' animates a node outside the skeleton")
            if (node, path) in moved:
                raise CheckError(
                    f"'{clip}' has duplicate {path} channels on {node_label(self.nodes, node)}"
                )
            sampler_idx = valid_index(channel.get("sampler"), len(samplers), "sampler")
            sampler = samplers[sampler_idx]
            mode = sampler.get("interpolation", "LINEAR")
            if not isinstance(mode, str) or mode not in ("LINEAR", "STEP"):
                raise CheckError(f"'{clip}' has unsupported {mode} keys")
            keys = self.read(
                sampler.get("input"),
                components=(5126,),
                types=("SCALAR",),
                normalized=False,
                budget=budget,
            )[:, 0].astype(float)
            if keys[0] < 0 or (keys[1:] <= keys[:-1]).any():
                raise CheckError(f"'{clip}' needs strictly increasing nonnegative key times")
            if path == "weights":
                if node != self.mesh_node or not self.deltas:
                    raise CheckError(f"'{clip}' must animate the LOD0 morph targets")
                raw_values = self.read(
                    sampler.get("output"),
                    components=(5126,),
                    types=("SCALAR",),
                    normalized=False,
                    budget=budget,
                ).astype(float)
                if len(raw_values) != len(keys) * len(self.deltas):
                    raise CheckError(f"'{clip}' has invalid weights keys")
                values = raw_values.reshape(len(keys), len(self.deltas))
            elif path not in ("translation", "rotation", "scale") or "matrix" in self.nodes[node]:
                raise CheckError(
                    f"'{clip}' cannot sample {path} on {node_label(self.nodes, node)}"
                )
            else:
                expected_type = "VEC4" if path == "rotation" else "VEC3"
                values = self.read(
                    sampler.get("output"),
                    components=(5126,),
                    types=(expected_type,),
                    normalized=False,
                    budget=budget,
                ).astype(float)
                if values.shape != (len(keys), 4 if path == "rotation" else 3):
                    raise CheckError(f"'{clip}' has invalid {path} keys")
                if path == "rotation":
                    norm_sq = (values * values).sum(axis=1)
                    if (norm_sq == 0).any() or (np.abs(norm_sq - 1.0) > 1e-3).any():
                        raise CheckError(
                            f"'{clip}' has non-unit {mode} rotation keys on "
                            f"{node_label(self.nodes, node)}"
                        )
            budget.reserve("sampled channel", frames, values.shape[1])
            low = np.clip(np.searchsorted(keys, times, side="right") - 1, 0, len(keys) - 1)
            a = values[low]
            if mode == "STEP":
                moved[node, path] = a
                continue
            high = np.minimum(low + 1, len(keys) - 1)
            span = np.where(high == low, 1, keys[high] - keys[low])
            part = np.clip((times - keys[low]) / span, 0, 1)[:, None]
            b = values[high]
            if path == "rotation":
                # SampleTrack also copies the endpoints of LINEAR tracks and single keys.
                inside = (times > keys[0]) & (times < keys[-1])
                if inside.any():
                    a[inside] = slerp(a[inside], b[inside], part[inside])
                moved[node, path] = a
            else:
                moved[node, path] = a + (b - a) * part
        world: dict[int, np.ndarray] = {}

        def local_matrix(node_idx: int) -> np.ndarray:
            node = self.nodes[node_idx]
            label = node_label(self.nodes, node_idx)
            if "matrix" in node:
                if any(key in node for key in ("translation", "rotation", "scale")):
                    raise CheckError(f"{label} mixes matrix and TRS transforms")
                local = float_vector(node["matrix"], 16, f"{label} matrix").reshape(4, 4).T
                if not np.array_equal(local[3], [0.0, 0.0, 0.0, 1.0]):
                    raise CheckError(f"{label} has a non-affine matrix transform")
                upper = local[:3, :3]
                col_norms = np.linalg.norm(upper, axis=0)
                det = float(np.linalg.det(upper))
                if not math.isfinite(det) or det == 0.0 or (col_norms == 0).any():
                    raise CheckError(f"{label} has a singular matrix transform")
                ortho = upper / col_norms
                for a_col in range(3):
                    for b_col in range(a_col + 1, 3):
                        if abs(float(ortho[:, a_col] @ ortho[:, b_col])) > 1e-5:
                            raise CheckError(f"{label} has a sheared matrix transform")
                return np.broadcast_to(local, (frames, 4, 4))
            bind_rot = (
                float_vector(node["rotation"], 4, f"{label} rotation")
                if "rotation" in node
                else np.array([0.0, 0.0, 0.0, 1.0])
            )
            # JointLocalPose checks cgltf's float components with a double accumulator.
            bind_rot = bind_rot.astype(np.float32).astype(float)
            if abs(float((bind_rot * bind_rot).sum()) - 1.0) > 1e-4:
                raise CheckError(f"{label} has a non-unit bind rotation")
            bind_scale = (
                float_vector(node["scale"], 3, f"{label} scale")
                if "scale" in node
                else np.array([1.0, 1.0, 1.0])
            )
            if (bind_scale == 0).any():
                raise CheckError(f"{label} has a singular bind scale")
            bind_trans = (
                float_vector(node["translation"], 3, f"{label} translation")
                if "translation" in node
                else np.array([0.0, 0.0, 0.0])
            )
            m = np.tile(np.eye(4), (frames, 1, 1))
            m[:, :3, :3] = rotations(moved.get((node_idx, "rotation"), bind_rot[None]))
            m[:, :3, :3] *= moved.get((node_idx, "scale"), bind_scale[None])[:, None]
            m[:, :3, 3] = moved.get((node_idx, "translation"), bind_trans)
            return m

        for node_idx in self.transforms:
            m = local_matrix(node_idx)
            parent_idx = self.parent.get(node_idx)
            world[node_idx] = world[parent_idx] @ m if parent_idx is not None else m
        matrices = np.empty((frames, len(self.joints), 4, 4))
        for j, node_idx in enumerate(self.joints):
            np.matmul(world[node_idx], self.inverse[j], out=matrices[:, j])
        morphs = moved.get(
            (self.mesh_node, "weights"), np.broadcast_to(self.defaults, (frames, len(self.deltas)))
        )
        if not np.isfinite(matrices).all() or not ((morphs >= 0) & (morphs <= 1)).all():
            raise CheckError(f"'{clip}' has invalid transforms or morph weights")
        # The renderer applies the pose's byte weights in bind space, before skinning.
        return matrices, np.floor(morphs * 255 + 0.5) / 255

    def skinned(
        self, matrices: np.ndarray, morphs: np.ndarray, vertices: np.ndarray | None = None
    ) -> np.ndarray:
        count = len(self.points) if vertices is None else len(vertices)
        samples = skinned_samples(len(matrices), count)
        budget = ArrayBudget(self.geometry.used + matrices.nbytes + morphs.nbytes)
        budget.reserve("skinned vertices", samples, 3)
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
        duration = figure.length(clip)
        if not math.isfinite(duration) or duration * FRAMES_PER_SECOND > MAX_FRAMES:
            raise CheckError(f"'{clip}' exceeds the frame limit ({MAX_FRAMES})")
        frames = max(4, round(duration * FRAMES_PER_SECOND))
        for _, vertices, _, _ in groups:
            skinned_samples(frames, len(vertices))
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
            # Keep the complete cycle for each vertex, reducing over vertices as we go.
            steps = np.zeros(frames)
            change = 0.0
            for batch in batches(vertices, frames):
                x = local(figure.skinned(matrices, morphs, batch))
                after, before = np.roll(x, -1, 0), np.roll(x, 1, 0)
                steps = np.maximum(steps, np.linalg.norm(after - x, axis=2).max(1))
                change = max(change, np.linalg.norm(after - 2 * x + before, axis=2).max())
            rows.append(
                {
                    "clip": clip,
                    "cloth": cloth,
                    "step": steps.max(),
                    "frame": int(steps.argmax()),
                    "change": change,
                    "limit": limit,
                    "ok": bool(max(steps.max(), change) <= limit),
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
        for batch in batches(np.flatnonzero(use), len(mix)):
            at = np.rint(np.einsum("pk,tkc->tpc", mix, corners[batch]).reshape(-1, 2)).astype(int)
            near = np.einsum("pk,tk->tp", mix, depth[triangles[batch]]).ravel()
            source = np.repeat(batch, len(mix))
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
    for i in batches(near, len(triangles)):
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
        not finite_number(angle) for angle in views
    ):
        raise CheckError("views must list at least one finite angle")
    return views


class Looks:
    """The checks of one race's limits file. Lengths in files are centimetres, areas cm2."""

    def __init__(self, figure: Figure, parts: dict) -> None:
        if not isinstance(parts, dict) or parts.get("schema") != PARTS_SCHEMA:
            raise CheckError(f"the parts file must have schema {PARTS_SCHEMA}")
        raw_parts = parts.get("parts")
        if not isinstance(raw_parts, list):
            raise CheckError("the parts file must list its parts")
        self.figure = figure
        name = np.full(len(figure.points), "", object)
        for entry in raw_parts:
            if not isinstance(entry, list) or len(entry) != 3:
                raise CheckError("each part entry must be [name, first, count]")
            part, first, count = entry
            if (
                not isinstance(part, str)
                or not part
                or type(first) is not int
                or type(count) is not int
                or first < 0
                or count < 0
                or first + count > len(name)
            ):
                raise CheckError("the parts file has an invalid part range")
            name[first : first + count] = part
        if type(parts.get("vertices")) is not int or parts["vertices"] != len(name) or (name == "").any():
            raise CheckError("the parts file belongs to another export")
        self.part = name[figure.triangles[:, 0]]
        self.poses: dict[tuple[str, int], np.ndarray] = {}
        self.cached_samples = 0

    def of(self, *names: str) -> np.ndarray:
        if not names or any(not isinstance(name, str) or not name for name in names):
            raise CheckError("part names must be nonempty strings")
        found = np.array([p.startswith(tuple(names)) for p in self.part])
        if not found.any():
            raise CheckError(f"no part begins with {' or '.join(names)}")
        return found

    def _of(self, names: list) -> np.ndarray:
        if not isinstance(names, list) or not names:
            raise CheckError("part names must be a nonempty list of strings")
        return self.of(*names)

    def pose(self, clip: str, frames: int) -> np.ndarray:
        if type(frames) is not int or frames <= 0:
            raise CheckError("frames must be a positive integer")
        if frames > MAX_FRAMES:
            raise CheckError(f"frames exceeds the limit ({MAX_FRAMES})")
        if (clip, frames) not in self.poses:
            samples = skinned_samples(frames, len(self.figure.points), self.cached_samples)
            budget = ArrayBudget(self.figure.geometry.used)
            budget.reserve("pose cache", samples, 3)
            pose = self.figure.sample(clip, frames, budget=budget)
            self.poses[clip, frames] = self.figure.skinned(*pose)
            self.cached_samples = samples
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
        t = self.figure.triangles[self._of(parts)]
        pairs = np.sort(np.vstack([t[:, [0, 1]], t[:, [1, 2]], t[:, [2, 0]]]), 1)
        edges = np.unique(pairs, axis=0)
        sheet = self.figure.triangles[self._of(cover)]
        total = sum(crossings(x, edges, sheet) for x in self.pose(clip, frames))
        return total < fewer_than, f"{total} edges pass through; needs fewer than {fewer_than}"

    def islands(
        self, clip: str, frames: int, cover: list, views: list, less_than_cm2: float
    ) -> tuple[bool, str]:
        half, size, worst = 0.62, 420, (0.0, 0, 0)
        cloth = self._of(cover)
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
        part = self._of(parts)
        centre = self.centre(x, self._of(around))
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
        part_mask = self._of(parts)
        body_mask = self._of(body)
        both = np.nonzero(part_mask | body_mask)[0]
        outer = part_mask[both]
        centre = self.centre(x, part_mask)
        image = look(x, self.figure.triangles[both], 90, 0, centre, half, size)
        u, v = np.nonzero((image >= 0) & outer[np.maximum(image, 0)])
        if not len(u):
            raise CheckError(f"no outline to measure in '{clip}'")
        middle = self.centre(x, body_mask) - centre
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
        t = self.figure.triangles[self._of(parts)]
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
        cover_mask = self._of(cover)
        top = rest[np.unique(t[cover_mask]), 1].max()
        band = self._of(parts) & (rest[t[:, 0], 1] > top - band_cm / 100)
        if not band.any():
            raise CheckError(f"no triangles to measure in the band in '{clip}'")
        seen_mask = cover_mask | band
        for f, x in enumerate(self.pose(clip, frames)):
            centre = self.centre(x, self._of(around))
            for azimuth in (-60, -30, 0, 30, 60):
                image = look(x, t, azimuth, 15, centre, half, size)
                if not ((image >= 0) & seen_mask[np.maximum(image, 0)]).any():
                    raise CheckError(
                        f"no cover or band visible in '{clip}' frame {f}, view {azimuth}"
                    )
                area = band[image[image >= 0]].sum() * (200 * half / size) ** 2
                worst = max(worst, (float(area), f, azimuth))
        text = f"worst {worst[0]:.1f} cm2 (frame {worst[1]} of {frames}, view {worst[2]})"
        return worst[0] < less_than_cm2, f"{text}; needs less than {less_than_cm2}"

    KINDS = ("ground", "crossings", "islands", "visible_share", "outline", "folds", "bare_band")
    LIMITS = (
        "below_cm",
        "above_cm",
        "fewer_than",
        "less_than_cm2",
        "more_than",
        "less_than_cm",
        "band_cm",
    )

    def run(self, check: dict) -> tuple[bool, str]:
        if not isinstance(check, dict):
            raise CheckError("each check must be a JSON object")
        given = dict(check)
        given.pop("name", None)
        kind = given.pop("kind", None)
        if kind not in self.KINDS:
            raise CheckError(f"unknown kind of check: {kind!r}")
        for key in self.LIMITS:
            if key in given and not finite_number(given[key]):
                raise CheckError(f"{key} must be a finite number")
        try:
            return getattr(self, kind)(**given)
        except TypeError as error:
            raise CheckError(f"check '{check.get('name', kind)}': {error}") from None


def read_looks(path: Path) -> list[dict]:
    looks = read_json(path, str(path))
    checks = looks.get("checks")
    if looks.get("schema") != LOOKS_SCHEMA or not isinstance(checks, list) or not checks:
        raise CheckError(f"{path} must have schema {LOOKS_SCHEMA} and at least one check")
    if any(not isinstance(check, dict) for check in checks):
        raise CheckError(f"{path} checks must be JSON objects")
    return checks


@np.errstate(over="raise", invalid="raise", divide="raise")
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
            looks = Looks(figure, read_json(args.parts, str(args.parts)))
            for check in read_looks(args.checks):
                ok, text = looks.run(check)
                bad += not ok
                print("PASS" if ok else "FAIL", f"{check.get('name', check['kind'])}: {text}")
            del looks  # Release cached poses before sampling all the cloth clips.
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
    except (
        CheckError,
        OSError,
        LookupError,
        ValueError,
        TypeError,
        ArithmeticError,
        np.linalg.LinAlgError,
    ) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    print(f"{bad} faults")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
