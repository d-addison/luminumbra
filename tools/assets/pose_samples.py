#!/usr/bin/env python3
"""Sample GLB vertices in Y-up world space at clip times in seconds.

    python3 tools/assets/pose_samples.py model.glb --clip idle grip --node 1 \
        --times 0 0.5 1 --vertices 2 0

Indices refer to the exported node, primitive and POSITION rows, independent
of triangle draw order. Multiple clips produce an ordered list of sample records.
At most 33,554,432 decoded scalar values may be live, including selected geometry.
Implicit expansion is limited to 4,194,304 rows. Sparse overlays store only changes.
"""

from __future__ import annotations

import argparse
from collections.abc import Iterable
from dataclasses import dataclass, field
import json
import math
from pathlib import Path
import sys
import threading

try:
    import numpy as np
except ImportError:
    np = None

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "blender")]
from authoring.service.luminumbra_author.contracts import parse_json
import kit_geometry
from validate_creature import compose, sample_channel, transform, unit
from validate_glb import GlbError, TYPE_WIDTHS, Validator, parse_glb_bytes

SCHEMA = "luminumbra.pose_samples.v1"
TRS = {"translation": (0, 0, 0), "rotation": (0, 0, 0, 1), "scale": (1, 1, 1)}
NORMALIZED = (5120, 5121, 5122, 5123)
QUANTIZATION_DENOM = {5120: 127.0, 5121: 255.0, 5122: 32767.0, 5123: 65535.0}
DRACO = "KHR_draco_mesh_compression"
UNSUPPORTED_GEOMETRY = {
    DRACO, "EXT_meshopt_compression", "KHR_meshopt_compression", "KHR_mesh_quantization",
}
# Implicit rows have no corresponding binary span to bound the allocation.
MAX_EXPANDED_ROWS = 4 * 1024 * 1024
# One live scalar budget for decoded rows, selections and normalized influences.
MAX_DECODED_LANES = 32 * 1024 * 1024
# One gathered 4x4 float64 matrix per influence, at most 8 MiB per batch.
MAX_BLEND_LANES = 64 * 1024


@dataclass
class _Decoded:
    rows: object
    lanes: int
    expanded: int
    prepared: dict = field(default_factory=dict)
    users: int = 1


class _Reader:
    """Own the only decoded cache, including views prepared for sampling."""

    def __init__(self, source, document, binary):
        self.source, self.document, self.binary = source, document, binary
        self.cache = {}
        self.lanes = self.expanded = 0
        self.lock = threading.RLock()

    def reserve(self, lanes, where):
        if self.lanes + lanes > MAX_DECODED_LANES:
            raise GlbError(f"{where}: exceeds decoded data limit of {MAX_DECODED_LANES} values")
        self.lanes += lanes

    def release(self, indices):
        if not indices:
            return
        with self.lock:
            for index in indices:
                entry = self.cache[index]
                entry.users -= 1
                if not entry.users:
                    self.lanes -= entry.lanes
                    del self.cache[index]

    def dense(self, accessor):
        # Validator checks byte ranges, stride and normalization. Its private
        # cache lives only for this read, so eviction releases the rows.
        doc = dict(self.document, accessors=[accessor])
        part = Validator(self.source, doc, self.binary)
        try:
            return part.read_accessor(0)
        except GlbError as error:
            raise GlbError(part.findings[-1]["message"]) from error

    def _decode(self, accessor, where):
        count = accessor["count"]
        width = TYPE_WIDTHS[accessor["type"]]
        implicit = "bufferView" not in accessor
        expanded = count if implicit and "sparse" not in accessor else 0
        if self.expanded + expanded > MAX_EXPANDED_ROWS:
            raise GlbError(f"{where}: accessor exceeds expansion limit of {MAX_EXPANDED_ROWS} rows")

        overlay = 0
        if "sparse" in accessor:
            sparse = accessor["sparse"]
            if not isinstance(sparse, dict):
                raise GlbError(f"{where}.sparse: expected an object")
            size = sparse.get("count")
            if type(size) is not int or not 1 <= size <= count:
                raise GlbError(f"{where}.sparse.count: expected a positive count within the accessor")
            overlay = size * (width + 1)  # Index and replacement row per change.
        lanes = 0 if implicit and overlay else count * width
        self.reserve(lanes + overlay, where)
        try:
            rows = _expanded(self, accessor) if implicit or overlay else self.dense(accessor)
            values = rows.changes.values() if isinstance(rows, _Sparse) else rows
            if accessor["componentType"] == 5126 and not expanded:
                if any(not math.isfinite(x) for row in values for x in row):
                    raise GlbError(f"expected finite {accessor['type']} values")
        except (ValueError, OverflowError) as error:
            self.lanes -= lanes + overlay
            raise GlbError(f"{where}: {error}") from error
        # A dense base absorbs the overlay. An implicit sparse base only
        # retains the overlay, even when the logical accessor is very long.
        if implicit:
            lanes += overlay
        else:
            self.lanes -= overlay
        self.expanded += expanded
        return _Decoded(rows, lanes, expanded)

    def read_accessor(self, index, where="accessor", used=None):
        # Count each active iterator once, regardless of its channel count.
        if index not in self.cache:
            self.cache[index] = self._decode(self.document["accessors"][index], where)
        elif used is not None and index not in used:
            self.cache[index].users += 1
        if used is not None:
            used.add(index)
        return self.cache[index].rows


def _records(rows, where):
    if not isinstance(rows, list) or not rows:
        raise GlbError(f"{where}: expected a nonempty array")
    for i, row in enumerate(rows):
        if not isinstance(row, dict):
            raise GlbError(f"{where}[{i}]: expected an object")
    return rows


def _index(index, rows, where):
    if np is not None and isinstance(index, np.integer):
        index = int(index)
    if type(index) is not int or not 0 <= index < len(rows):
        raise GlbError(f"{where}: expected an integer index in [0, {len(rows)}), got {index!r}")
    return index


@dataclass
class _Sparse:
    count: int
    zero: tuple
    changes: dict

    def __len__(self):
        return self.count

    def __getitem__(self, index):
        if not 0 <= index < self.count:
            raise IndexError(index)
        return self.changes.get(index, self.zero)


def _expanded(reader, accessor):
    """Decode overlays without expanding an implicit sparse base."""
    base = dict(accessor)
    count = base["count"]
    zero = (0,) * TYPE_WIDTHS[base["type"]]
    if "bufferView" not in base and base.get("byteOffset", 0) != 0:
        raise GlbError("byteOffset without a bufferView")
    if "sparse" not in base:
        return [zero] * count
    sparse = base.pop("sparse")
    size = sparse["count"]
    indices, values = sparse.get("indices"), sparse.get("values")
    if not isinstance(indices, dict) or indices.get("componentType") not in (5121, 5123, 5125):
        raise GlbError("sparse.indices: expected unsigned integer indices")
    if not isinstance(values, dict):
        raise GlbError("sparse.values: expected an object")
    locations = reader.dense(dict(indices, type="SCALAR", count=size, normalized=False))
    previous = -1
    for index, in locations:
        if not previous < index < count:
            raise GlbError("sparse.indices: expected strictly increasing indices in range")
        previous = index
    changes = reader.dense(dict(base, count=size, bufferView=values.get("bufferView"),
                                byteOffset=values.get("byteOffset", 0)))
    if "bufferView" not in base:
        return _Sparse(count, zero, {i: row for (i,), row in zip(locations, changes)})
    rows = reader.dense(base)
    for (index,), change in zip(locations, changes):
        rows[index] = change
    return rows


def _read_rows(reader, index, kind, where, *, normalized=(), joints=False, count=None,
               count_unit="rows", used=None):
    accessors = reader.document["accessors"]
    accessor = accessors[_index(index, accessors, where)]
    where = f"{where} (accessors[{index}])"
    component = accessor.get("componentType")
    norm = accessor.get("normalized", False)
    if joints:
        valid = component in (5121, 5123) and norm is False
        label = "unsigned byte or short"
    else:
        valid = (component == 5126 and norm is False) or (component in normalized and norm is True)
        label = "float" if not normalized else "float or normalized integer"
    if type(component) is not int or not valid or accessor.get("type") != kind:
        raise GlbError(f"{where}: expected {label} {kind}")
    rows_count = accessor.get("count")
    if count is not None and rows_count != count:
        raise GlbError(f"{where}: expected {count} {count_unit}, got {rows_count}")
    if type(rows_count) is not int or rows_count < 1:
        raise GlbError(f"{where}: expected a positive accessor count")
    if rows_count > sys.maxsize:
        raise GlbError(f"{where}: count exceeds index limit")
    return reader.read_accessor(index, where, used)


def _mesh(document, node):
    meshes = _records(document.get("meshes"), "meshes")
    mesh = _index(document["nodes"][node].get("mesh"), meshes, f"nodes[{node}].mesh")
    where = f"meshes[{mesh}].primitives"
    primitives = _records(meshes[mesh].get("primitives"), where)
    width = 0
    for i, row in enumerate(primitives):
        targets = _records(row["targets"], f"{where}[{i}].targets") if "targets" in row else []
        if i and len(targets) != width:
            raise GlbError(f"{where}[{i}]: expected {width} morph targets")
        width = len(targets)
    return mesh, primitives, width


def _check_fallbacks(accessors, primitive, where):
    extensions = primitive.get("extensions", {})
    if not isinstance(extensions, dict):
        raise GlbError(f"{where}.extensions: expected an object")
    if DRACO not in extensions:
        return
    extension = extensions[DRACO]
    if not isinstance(extension, dict) or not isinstance(extension.get("attributes"), dict):
        raise GlbError(f"{where}.{DRACO}: expected compressed attributes")
    for name in extension["attributes"]:
        if name == "POSITION" or name.startswith(("JOINTS_", "WEIGHTS_")):
            slot = primitive["attributes"].get(name)
            fallback = accessors[_index(slot, accessors, f"{where}.{DRACO}.{name}")]
            if "bufferView" not in fallback and "sparse" not in fallback:
                raise GlbError(f"{where}.{DRACO}: no fallback data for {name}")


def _check_rotation(q, where, component=5126):
    norm_squared = sum(x * x for x in q)
    if not norm_squared:
        raise GlbError(f"{where}: zero rotation quaternion")
    # Rounded 4-component quantization moves a unit quaternion by at most 1/denom in norm.
    denom = QUANTIZATION_DENOM.get(component)
    err = 1.0 / denom if denom else 0.0
    tol = max(1e-3, 2.0 * err + err * err + 1e-6)
    if abs(norm_squared - 1.0) > tol:
        raise GlbError(f"{where}: expected a unit rotation quaternion")


@dataclass
class _Scalars:
    """View SCALAR rows as times or morph vectors without copying a track."""
    rows: object
    width: int = 0

    def __len__(self):
        return len(self.rows) // (self.width or 1)

    def __getitem__(self, i):
        if not self.width:
            return self.rows[i][0]
        start = i * self.width
        return tuple(self.rows[k][0] for k in range(start, start + self.width))


def _tracks(reader, index, used=None):
    document = reader.document
    nodes = document["nodes"]
    animation = document["animations"][index]
    base = f"animations[{index}] ({animation.get('name')!r})"
    samplers = _records(animation.get("samplers"), f"{base}.samplers")
    channels = _records(animation.get("channels"), f"{base}.channels")
    tracks = {}
    for i, channel in enumerate(channels):
        where = f"{base}.channels[{i}]"
        target = channel.get("target")
        if not isinstance(target, dict):
            raise GlbError(f"{where}.target: expected an object")
        path = target.get("path")
        if path not in (*TRS, "weights"):
            raise GlbError(f"{where}.target: invalid animation path {path!r}")
        node = _index(target.get("node"), nodes, f"{where}.target.node")
        if (node, path) in tracks:
            raise GlbError(f"{where}: duplicate {path} for nodes[{node}]")
        if path in TRS and "matrix" in nodes[node]:
            raise GlbError(f"{where}: cannot animate nodes[{node}].matrix")
        slot = _index(channel.get("sampler"), samplers, f"{where}.sampler")
        sampler = samplers[slot]
        where = f"{base}.samplers[{slot}]"
        mode = sampler.get("interpolation", "LINEAR")
        if mode not in ("STEP", "LINEAR", "CUBICSPLINE"):
            raise GlbError(f"{where}.interpolation: invalid interpolation {mode!r}")
        rows = _read_rows(reader, sampler.get("input"), "SCALAR", f"{where}.input", used=used)
        prepared = reader.cache[sampler["input"]].prepared
        if "times" not in prepared:
            times = _Scalars(rows)
            if times[0] < 0 or any(times[k - 1] >= times[k] for k in range(1, len(times))):
                raise GlbError(f"{where}.input: times must be nonnegative and strictly increasing")
            prepared["times"] = times
        times = prepared["times"]
        cubic = mode == "CUBICSPLINE"
        if cubic and len(times) < 2:
            raise GlbError(f"{where}.input: CUBICSPLINE needs at least two keys")
        kind = {"rotation": "VEC4", "weights": "SCALAR"}.get(path, "VEC3")
        normalized = NORMALIZED if path in ("rotation", "weights") else ()
        width = 1
        if path == "weights":
            _, _, width = _mesh(document, node)
            if not width:
                raise GlbError(f"{where}: nodes[{node}] has no morph targets")
        expected = len(times) * (3 if cubic else 1) * width
        keys = _read_rows(reader, sampler.get("output"), kind, f"{where}.output ({path})",
                          normalized=normalized, count=expected, count_unit="keys", used=used)
        prepared = reader.cache[sampler["output"]].prepared
        if path == "weights":
            # Each cubic key is three successive vectors: incoming, value, outgoing.
            keys = prepared.setdefault(("weights", width), _Scalars(keys, width))
        if path == "rotation" and ("rotation", cubic) not in prepared:
            # Validate without changing keys. sample_channel normalizes the result
            # after Hermite interpolation and handles LINEAR via normalized slerp.
            component = document["accessors"][sampler["output"]]["componentType"]
            for k in range(1 if cubic else 0, len(keys), 3 if cubic else 1):
                _check_rotation(keys[k], f"{where}.output[{k}]", component)
            prepared["rotation", cubic] = True
        tracks[node, path] = (times, keys, mode)
    return tracks


def _scene(document, node):
    nodes = document["nodes"]
    try:
        parents, world = kit_geometry.scene(document)
    except (ValueError, TypeError, KeyError, IndexError, OverflowError) as error:
        raise GlbError(f"nodes: invalid scene hierarchy or transform ({error})") from error
    if node is None:
        instances = [i for i in world if "mesh" in nodes[i]]
        if len(instances) != 1:
            raise GlbError(f"node: select one mesh instance in the active scene, found {instances}")
        node = instances[0]
    node = _index(node, nodes, "node")
    if node not in world or "mesh" not in nodes[node]:
        raise GlbError(f"nodes[{node}]: expected a mesh instance in the active scene")
    return node, parents, world.keys()


def _instance_matrix(reader, node, instance):
    extensions = reader.document["nodes"][node].get("extensions", {})
    if not isinstance(extensions, dict):
        raise GlbError(f"nodes[{node}].extensions: expected an object")
    if "EXT_mesh_gpu_instancing" not in extensions:
        if instance is not None:
            raise GlbError(f"nodes[{node}]: no GPU instances")
        return None
    where = f"nodes[{node}].EXT_mesh_gpu_instancing"
    if "skin" in reader.document["nodes"][node]:
        raise GlbError(f"{where}: GPU instancing of skinned meshes is unsupported")
    extension = extensions["EXT_mesh_gpu_instancing"]
    attributes = extension.get("attributes") if isinstance(extension, dict) else None
    if not isinstance(attributes, dict) or not attributes:
        raise GlbError(f"{where}: expected instance attributes")
    accessors = reader.document["accessors"]
    first = _index(next(iter(attributes.values())), accessors, where)
    count = accessors[first].get("count")
    if type(count) is not int or not 1 <= count <= sys.maxsize:
        raise GlbError(f"{where}: invalid instance count")
    if instance is None and count == 1:
        instance = 0
    _index(instance, range(count), f"{where}: select an instance")
    trs = TRS.copy()
    rotation_component = 5126
    used = set()
    try:
        for path in TRS:
            key = path.upper()
            if key in attributes:
                kind = "VEC4" if path == "rotation" else "VEC3"
                rows = _read_rows(reader, attributes[key], kind, f"{where}.{key}", count=count,
                                  normalized=(5120, 5122) if path == "rotation" else (),
                                  used=used)
                trs[path] = rows[instance]
                if path == "rotation":
                    rotation_component = accessors[attributes[key]]["componentType"]
    finally:
        reader.release(used)
    _check_rotation(trs["rotation"], where, rotation_component)
    trs["rotation"] = unit(trs["rotation"])
    return compose(trs["translation"], trs["rotation"], trs["scale"])


def _morphs(reader, node, mesh, primitive, where, width, count, ids):
    document = reader.document
    defaults = [0] * width
    for name, row in ((f"meshes[{mesh}]", document["meshes"][mesh]),
                      (f"nodes[{node}]", document["nodes"][node])):
        if "weights" in row:
            defaults = row["weights"]
            if not width or not isinstance(defaults, list) or len(defaults) != width or any(
                type(x) not in (float, int) or not -sys.float_info.max <= x <= sys.float_info.max
                for x in defaults
            ):
                raise GlbError(f"{name}.weights: expected {width} finite morph weights")
    deltas = {}
    selections = {}
    for i, target in enumerate(primitive.get("targets", [])):
        label = f"{where}.targets[{i}]"
        if not target:
            raise GlbError(f"{label}: expected a morph target attribute")
        # A normal-only or tangent-only target still occupies a weight slot.
        if "POSITION" in target:
            slot = target["POSITION"]
            if slot in selections:
                deltas[i] = selections[slot]
                continue
            used = set()
            try:
                _read_rows(reader, slot, "VEC3", f"{label}.POSITION", count=count, used=used)
                selected = _delta(reader, slot, ids, f"{label}.POSITION")
            finally:
                reader.release(used)
            selections[slot] = deltas[i] = selected
    return defaults, deltas


@dataclass
class _Skin:
    joints: list
    inverse: list
    indices: list
    weights: list


def _singular_bind(matrix):
    # Compare against column lengths so changes of units and reflections are harmless.
    a, b, c = matrix[:3]
    d, e, f = matrix[4:7]
    g, h, i = matrix[8:11]
    det = a * (e * i - f * h) + b * (f * g - d * i) + c * (d * h - e * g)
    scale = math.hypot(a, b, c) * math.hypot(d, e, f) * math.hypot(g, h, i)
    return abs(det) <= 1e-12 * scale


def _skin(reader, node, attributes, where, count, active, parents, ids):
    document = reader.document
    instance = document["nodes"][node]
    if "skin" not in instance:
        return None
    label = f"nodes[{node}].skin"
    skins = _records(document.get("skins"), label)
    skin_id = _index(instance["skin"], skins, label)
    skin = skins[skin_id]
    label = f"skins[{skin_id}]"
    joints = skin.get("joints")
    if not isinstance(joints, list) or not joints:
        raise GlbError(f"{label}.joints: expected a nonempty array")
    for i, joint in enumerate(joints):
        _index(joint, document["nodes"], f"{label}.joints[{i}]")
        if joint not in active:
            raise GlbError(f"{label}.joints[{i}]: nodes[{joint}] outside the active scene")
    if len(set(joints)) != len(joints):
        raise GlbError(f"{label}.joints: duplicate joint")
    if "skeleton" in skin:
        root = _index(skin["skeleton"], document["nodes"], f"{label}.skeleton")
    else:
        root = joints[0]
        while root in parents:
            root = parents[root]
    descendants = {root}
    for i in active:
        if parents.get(i) in descendants:
            descendants.add(i)
    if not descendants.issuperset(joints):
        if "skeleton" in skin:
            raise GlbError(f"{label}.skeleton: nodes[{root}] must contain all joints")
        raise GlbError(f"{label}.joints: joints must share a scene root")
    inverse = [kit_geometry.IDENTITY] * len(joints)
    if "inverseBindMatrices" in skin:
        name = f"{label}.inverseBindMatrices"
        inverse = _read_rows(reader, skin["inverseBindMatrices"], "MAT4", name)
        if len(inverse) < len(joints) or any(m[3::4] != (0, 0, 0, 1) for m in inverse):
            raise GlbError(f"{name}: expected an affine matrix for each of {len(joints)} joints")
        for i, matrix in enumerate(inverse):
            if _singular_bind(matrix):
                raise GlbError(f"{name}[{i}]: singular inverse bind matrix")

    sets = []
    skin_used = set()
    try:
        pending = {key for key in attributes if key.startswith(("JOINTS_", "WEIGHTS_"))}
        while pending or not sets:
            j, w = f"JOINTS_{len(sets)}", f"WEIGHTS_{len(sets)}"
            if j not in pending or w not in pending:
                raise GlbError(f"{where}: skin requires paired {j} and {w} attributes")
            pending.difference_update((j, w))
            indices = _read_rows(reader, attributes[j], "VEC4", f"{where}.{j}",
                                 joints=True, count=count, used=skin_used)
            weights = _read_rows(reader, attributes[w], "VEC4", f"{where}.{w}",
                                 normalized=(5121, 5123), count=count, used=skin_used)
            sets.append((indices, weights))

        def influences(vertex):
            for joint_rows, weight_rows in sets:
                for joint, weight in zip(joint_rows[vertex], weight_rows[vertex]):
                    if joint >= len(joints):
                        raise GlbError(
                            f"{where}.JOINTS at vertex {vertex}: joint index outside {label}"
                        )
                    if weight < 0:
                        raise GlbError(
                            f"{where}.WEIGHTS at vertex {vertex}: expected nonnegative weights"
                        )
                    if weight:
                        yield joint, weight

        # Validate every vertex, retaining no unselected rows or zero-weight lanes.
        selected = ids if isinstance(ids, range) else set(ids)
        width = 0
        for vertex in range(count):
            positive = set()
            for joint, _ in influences(vertex):
                if joint in positive:
                    raise GlbError(
                        f"{where}.JOINTS at vertex {vertex}: duplicate positive influence"
                    )
                positive.add(joint)
            if not positive:
                raise GlbError(f"{where}.WEIGHTS at vertex {vertex}: expected a positive sum")
            if vertex in selected:
                width = max(width, len(positive))

        storage = f"{where}.skin influences"
        if np is None:
            indices, weights = [], []
        else:
            reader.reserve(2 * len(ids) * width, storage)
            indices = np.zeros((len(ids), width), dtype=np.intp)
            weights = np.zeros((len(ids), width), dtype=float)
        for i, vertex in enumerate(ids):
            slots, values = zip(*influences(vertex))
            total = sum(values)
            normalized = tuple(x / total for x in values)
            if np is None:
                reader.reserve(2 * len(slots), storage)
                indices.append(slots)
                weights.append(normalized)
            else:
                indices[i, :len(slots)] = slots
                weights[i, :len(slots)] = normalized
    finally:
        reader.release(skin_used)
    return _Skin(joints, inverse, indices, weights)


def _delta(reader, index, ids, label=None):
    """Gather one morph selection per accessor, keeping sparse morphs sparse."""
    entry = reader.cache[index]
    if "delta" not in entry.prepared:
        rows = entry.rows
        where = f"{label or f'accessors[{index}]'} selected deltas"
        if isinstance(rows, _Sparse):
            # Output indices, not vertex IDs: a selection can repeat a vertex.
            if isinstance(ids, range):
                reader.reserve(4 * len(rows.changes), where)
                changed = list(rows.changes)
            else:
                changed = []
                for i, vertex in enumerate(ids):
                    if vertex in rows.changes:
                        reader.reserve(4, where)
                        changed.append(i)
            subset = [rows[ids[i]] for i in changed]
            if np is not None:
                changed = np.asarray(changed, dtype=np.intp)
        else:
            reader.reserve(3 * len(ids), where)
            changed = range(len(ids)) if np is None else slice(None)
            subset = [rows[v] for v in ids]
        if np is not None:
            subset = np.asarray(subset, dtype=float).reshape(-1, 3)
        entry.prepared["delta"] = changed, subset
    return entry.prepared["delta"]


def _world_at(chain, tracks, time):
    world = {}
    for index, parent, row, local in chain:
        if any((index, path) in tracks for path in TRS):
            pose = []
            for path, default in TRS.items():
                track = tracks.get((index, path))
                value = sample_channel(*track, path, time) if track else row.get(path, default)
                if path == "rotation" and not any(value):
                    raise GlbError(f"nodes[{index}].rotation: zero quaternion at {time}s")
                pose.append(value)
            local = compose(*pose)
        world[index] = kit_geometry.mul(world[parent], local) if parent is not None else local
    return world


def _points_python(positions, deltas, weights, skin, matrices):
    points = list(positions)
    for slot, (indices, rows) in deltas.items():
        if weights[slot]:
            for i, delta in zip(indices, rows):
                points[i] = [x + weights[slot] * d for x, d in zip(points[i], delta)]
    for i, point in enumerate(points):
        if skin is None:
            points[i] = transform(matrices[0], point)
            continue
        wx = wy = wz = 0.0
        for joint, weight in zip(skin.indices[i], skin.weights[i]):
            if weight:
                px, py, pz = transform(matrices[joint], point)
                wx += weight * px
                wy += weight * py
                wz += weight * pz
        points[i] = [wx, wy, wz]
    return points


def _points_numpy(positions, deltas, weights, skin, matrices):
    points = positions
    for slot, (indices, rows) in deltas.items():
        if weights[slot]:
            if points is positions:
                points = positions.copy()
            points[indices] += float(weights[slot]) * rows
    # glTF stores matrices column first. Blend each vertex's joint columns
    # before applying them, without a Python loop over points or influences.
    palette = np.asarray(matrices, dtype=float)
    if skin is None:
        matrix = palette.reshape(4, 4)
        return points @ matrix[:3, :3] + matrix[3, :3]
    result = np.empty_like(points, dtype=float)
    lanes = skin.indices.shape[1]
    batch_size = max(1, MAX_BLEND_LANES // lanes)
    for start in range(0, len(points), batch_size):
        batch = slice(start, start + batch_size)
        # A single vertex with many attribute sets can itself exceed the budget.
        blended = np.zeros((len(points[batch]), 16))
        for first in range(0, lanes, MAX_BLEND_LANES):
            part = batch, slice(first, first + MAX_BLEND_LANES)
            blended += np.einsum("vki,vk->vi", palette[skin.indices[part]], skin.weights[part])
        columns = blended.reshape(-1, 4, 4)[:, :, :3]
        result[batch] = np.einsum("vji,vj->vi", columns[:, :3], points[batch]) + columns[:, 3]
    return result


def _sequence(values, name):
    if not isinstance(values, Iterable) or isinstance(values, (str, bytes, dict)):
        raise GlbError(f"{name}: expected a sequence of numbers")
    return values


class PoseSampler:
    """Decode one mesh instance once, then sample any number of independent clips.

    By default take all POSITION rows. Explicit indices retain order and duplicates.
    Clip selectors are names or zero-based animation indices.
    """

    def __init__(self, glb, vertex_ids=None, *, node=None, primitive=0, instance=None):
        source = Path("<GLB bytes>") if isinstance(glb, bytes) else Path(glb)
        data = glb if isinstance(glb, bytes) else source.read_bytes()
        try:
            document, binary = parse_glb_bytes(data, json_loader=parse_json)
            required = document.get("extensionsRequired", [])
            if not isinstance(required, list) or not all(isinstance(x, str) for x in required):
                raise GlbError("extensionsRequired: expected an array of names")
            for name in required:
                if name in UNSUPPORTED_GEOMETRY:
                    raise GlbError(f"extensionsRequired: unsupported geometry encoding {name}")
            # Ordinary asset admission has narrower profiles than pose readback.
            self.reader = _Reader(source, document, binary)
            nodes = _records(document.get("nodes"), "nodes")
            _records(document.get("accessors"), "accessors")
            self.animations = _records(document.get("animations"), "animations")
            self.node, parents, active = _scene(document, node)
            self.instance = _instance_matrix(self.reader, self.node, instance)
            self.instance_id = int(instance) if instance is not None else 0
            self.mesh, primitives, width = _mesh(document, self.node)
            where = f"meshes[{self.mesh}].primitives"
            self.primitive = _index(primitive, primitives, where)
            row = primitives[self.primitive]
            where = f"{where}[{primitive}]"
            attributes = row.get("attributes")
            if not isinstance(attributes, dict):
                raise GlbError(f"{where}.attributes: expected an object")
            _check_fallbacks(document["accessors"], row, where)
            self.accessor = attributes.get("POSITION")
            label = f"{where}.attributes.POSITION"
            pos_used = set()
            try:
                positions = _read_rows(self.reader, self.accessor, "VEC3", label, used=pos_used)
                count = len(positions)
                if vertex_ids is None:
                    self.ids = range(count)
                else:
                    self.ids = []
                    for i, v in enumerate(_sequence(vertex_ids, "vertex_ids")):
                        vertex = _index(v, positions, f"vertex_ids[{i}] (POSITION {self.accessor})")
                        self.ids.append(vertex)
                if not self.ids:
                    raise GlbError("vertex_ids: expected at least one POSITION index")
                retained = 3 * len(self.ids)
                # Release dense source rows before charging retained selections so
                # selecting the whole mesh never pays twice for POSITION.
                if not isinstance(positions, _Sparse):
                    self.positions = [positions[i] for i in self.ids]
                    self.reader.release(pos_used)
                    pos_used.clear()
                    self.reader.reserve(retained, label)
                else:
                    self.reader.reserve(retained, label)
                    self.positions = [positions[i] for i in self.ids]
                if np is not None:
                    self.positions = np.asarray(self.positions, dtype=float)
            finally:
                self.reader.release(pos_used)
            self.defaults, self.deltas = _morphs(
                self.reader, self.node, self.mesh, row, where, width, count, self.ids
            )
            self.skin = _skin(self.reader, self.node, attributes, where, count,
                              active, parents, self.ids)

            # scene() visits parents first. Retain shared ancestors only once,
            # including non-joint transforms between bones.
            required = set(self.skin.joints) if self.skin else {self.node}
            for i in reversed(active):
                if i in required and i in parents:
                    required.add(parents[i])
            self.chain = [(i, parents.get(i), nodes[i], kit_geometry.matrix(nodes[i]))
                          for i in active if i in required]
        except (ValueError, OverflowError) as error:
            raise GlbError(f"{source}: {error}") from error

    def _animation(self, clip):
        if type(clip) is int:
            return _index(clip, self.animations, "clip")
        if not isinstance(clip, str) or not clip:
            raise GlbError("clip: expected a nonempty animation name or index")
        matches = [i for i, row in enumerate(self.animations) if row.get("name") == clip]
        if len(matches) != 1:
            raise GlbError(f"animations: expected one named clip {clip!r}, found {len(matches)}")
        return matches[0]

    def frames(self, clip, times_s):
        """Yield (seconds, world positions in metres) as NumPy arrays or lists."""
        used = set()
        try:
            with self.reader.lock:
                tracks = _tracks(self.reader, self._animation(clip), used)
            yield from self._frames(tracks, times_s)
        finally:
            self.reader.release(used)

    def _frames(self, tracks, times_s):
        morph = tracks.get((self.node, "weights"))
        seen = False
        for i, time in enumerate(_sequence(times_s, "times_s")):
            if np is not None and isinstance(time, (np.floating, np.integer)):
                time = float(time)
            if type(time) not in (int, float) or not 0 <= time <= sys.float_info.max:
                raise GlbError(f"times_s[{i}]: expected finite nonnegative seconds, got {time!r}")
            seen = True
            weights = sample_channel(*morph, "weights", time) if morph else self.defaults
            world = _world_at(self.chain, tracks, time)
            if self.skin:
                # World-space skinning cancels the mesh node transform. Applying
                # it again would double-transform a translated armature.
                matrices = [kit_geometry.mul(world[j], bind)
                            for j, bind in zip(self.skin.joints, self.skin.inverse)]
            else:
                matrix = world[self.node]
                if self.instance is not None:
                    matrix = kit_geometry.mul(matrix, self.instance)
                matrices = [matrix]
            if np is None:
                points = _points_python(self.positions, self.deltas, weights, self.skin, matrices)
                finite = all(math.isfinite(x) for point in points for x in point)
            else:
                # Report nonfinite coordinates through the same field error as
                # the scalar path, independent of NumPy's global error settings.
                with np.errstate(over="ignore", invalid="ignore"):
                    points = _points_numpy(self.positions, self.deltas, weights, self.skin, matrices)
                finite = np.isfinite(points).all()
            if not finite:
                raise GlbError(f"nodes[{self.node}] at {time}s: nonfinite world point")
            yield time, points
        if not seen:
            raise GlbError("times_s: expected at least one sample time")

    def _clip_label(self, index):
        name = self.animations[index].get("name")
        if (isinstance(name, str) and name.strip() and name.isprintable()
                and sum(row.get("name") == name for row in self.animations) == 1):
            return name
        return index

    def sample(self, clip, times_s):
        """Return one JSON-ready clip record, preserving time and vertex order."""
        index = self._animation(clip)
        samples = []
        for time, points in self.frames(index, times_s):
            if np is not None:
                points = points.tolist()
            samples.append({"time_s": time, "points": [
                {"vertex": vertex, "world_m": point} for vertex, point in zip(self.ids, points)
            ]})
        result = {
            "schema": SCHEMA, "clip": self._clip_label(index),
            "animation": index, "up_axis": "Y", "node": self.node, "mesh": self.mesh,
            "primitive": self.primitive, "position_accessor": self.accessor, "samples": samples,
        }
        if self.instance is not None:
            result["instance"] = self.instance_id
        return result


def sample_pose(
    glb: Path | str | bytes,
    clip: str | int,
    times_s: Iterable[float],
    vertex_ids: Iterable[int],
    *,
    node: int | None = None,
    primitive: int = 0,
    instance: int | None = None,
) -> dict:
    """Sample one clip. Each channel holds its end values outside its key range."""
    ids = _sequence(vertex_ids, "vertex_ids")
    sampler = PoseSampler(glb, ids, node=node, primitive=primitive, instance=instance)
    return sampler.sample(clip, times_s)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("glb", type=Path)
    parser.add_argument("--clip", required=True, action="extend", nargs="+", help="animation names")
    parser.add_argument("--node", type=int, help="mesh node index in the active scene")
    parser.add_argument("--instance", type=int, help="GPU instance index")
    parser.add_argument("--primitive", type=int, default=0)
    parser.add_argument("--times", type=float, nargs="+", required=True, help="seconds")
    parser.add_argument("--vertices", type=int, nargs="+", required=True, help="POSITION indices")
    args = parser.parse_args(argv)
    try:
        sampler = PoseSampler(args.glb, args.vertices, node=args.node, primitive=args.primitive,
                              instance=args.instance)
        records = [sampler.sample(clip, args.times) for clip in args.clip]
    except (OSError, GlbError) as error:
        parser.error(str(error))
    print(json.dumps(records[0] if len(records) == 1 else records, allow_nan=False))


if __name__ == "__main__":
    main()
