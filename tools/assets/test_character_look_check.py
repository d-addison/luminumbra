#!/usr/bin/env python3
"""Tests of character_look_check.py and character_runtime.py on a small generated figure.

The figure is a stick of boxes with a coat, a cape and a crest. As generated it passes every
check. Each `fault` below is one of the mistakes the checks exist for and must be caught by the
check made for it, and by no other. Every figure is compiled by the real asset_processor
(--processor), so the numbers the checks see are the ones the importer wrote.

    python3 -I -B tools/assets/test_character_look_check.py --processor <asset_processor>
"""

from __future__ import annotations

import argparse
import contextlib
import inspect
import io
import json
import math
import os
import struct
import sys
import tempfile
import tracemalloc
import unittest
import weakref
from pathlib import Path
from unittest import mock

os.environ["OPENBLAS_NUM_THREADS"] = "1"
import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import character_look_check as tool
import character_runtime as runtime

PROCESSOR = Path(os.environ.get("ASSET_PROCESSOR", "asset_processor"))
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}
RATE = 60
# name: (parent, position in the rest pose)
JOINTS = {
    "hips": (None, (0, 0.95, 0)),
    "chest": ("hips", (0, 1.35, 0)),
    "skirt_front": ("hips", (0, 0.95, 0.15)),
    "skirt_back": ("hips", (0, 0.95, -0.15)),
    "cape_back": ("chest", (0, 1.4, -0.14)),
}
for _side, _x in (("l", 1), ("r", -1)):
    JOINTS |= {
        f"thigh_{_side}": ("hips", (0.1 * _x, 0.9, 0)),
        f"shin_{_side}": (f"thigh_{_side}", (0.1 * _x, 0.5, 0)),
        f"foot_{_side}": (f"shin_{_side}", (0.1 * _x, 0.08, 0)),
        f"upper_arm_{_side}": ("chest", (0.36 * _x, 1.4, 0)),
        f"forearm_{_side}": (f"upper_arm_{_side}", (0.36 * _x, 1.12, 0)),
        f"hand_{_side}": (f"forearm_{_side}", (0.36 * _x, 0.86, 0)),
    }
NAMES = list(JOINTS)

CHECKS = [
    {"name": "floor", "kind": "ground", "clip": "idle", "frames": 4, "below_cm": 1.0,
     "above_cm": 1.2},
    {"name": "legs", "kind": "crossings", "clip": "walk", "frames": 12, "parts": ["leg"],
     "cover": ["coat"], "fewer_than": 10},
    {"name": "spots", "kind": "islands", "clip": "walk", "frames": 6, "cover": ["coat"],
     "views": [0], "less_than_cm2": 0.8},
    {"name": "blade", "kind": "visible_share", "clip": "idle", "parts": ["blade"],
     "around": ["head"], "views": [0, 20, -20], "more_than": 0.5},
    {"name": "crest", "kind": "outline", "clip": "idle", "parts": ["crest"], "body": ["head"],
     "less_than_cm": 1.2},
    {"name": "cowl", "kind": "folds", "clip": "idle", "parts": ["cowl"], "fewer_than": 5},
    {"name": "band", "kind": "bare_band", "clip": "crouch", "frames": 2, "parts": ["leg"],
     "cover": ["coat"], "around": ["coat"], "band_cm": 27, "less_than_cm2": 12},
]  # fmt: skip


def box(low, high):
    corners = np.array([[(low, high)[i >> k & 1][k] for k in range(3)] for i in range(8)], float)
    quads = ((0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5))
    return corners, [t for a, b, c, d in quads for t in ((a, b, c), (a, c, d))]


def sheet(rows, closed=False):
    """A grid of points [row][column] as triangles."""
    points = np.array(rows, float)
    n, m = points.shape[:2]
    triangles = []
    for i in range(n - 1):
        for j in range(m if closed else m - 1):
            a, b = i * m + j, i * m + (j + 1) % m
            triangles += [(a, b, b + m), (a, b + m, a + m)]
    return points.reshape(-1, 3), triangles


def meshes(fault):
    """(part, points, triangles, joint weights of each point)"""
    out = []

    def add(name, shape, *joints):
        points, triangles = shape
        weights = np.zeros((len(points), 4))
        ids = np.zeros((len(points), 4), int)
        for k, (joint, weight) in enumerate(joints):
            ids[:, k], weights[:, k] = NAMES.index(joint), weight
        out.append((name, points, triangles, ids, weights))

    for side, x in (("l", 0.1), ("r", -0.1)):
        add(f"leg_{side}", box((x - 0.05, 0.48, -0.05), (x + 0.05, 0.8, 0.05)), (f"thigh_{side}", 1))
        add(f"leg_{side}", box((x - 0.04, 0.08, -0.04), (x + 0.04, 0.5, 0.04)), (f"shin_{side}", 1))
        add(f"foot_{side}", box((x - 0.05, 0, -0.06), (x + 0.05, 0.08, 0.16)), (f"foot_{side}", 1))
        a = 3.6 * x
        for joint, low, high in (("upper_arm", 1.12, 1.4), ("forearm", 0.86, 1.12)):
            shape = box((a - 0.04, low, -0.04), (a + 0.04, high, 0.04))
            add(f"arm_{side}", shape, (f"{joint}_{side}", 1))
    add("body", box((-0.14, 0.97, -0.08), (0.14, 1.45, 0.08)), ("chest", 1))
    add("head", box((-0.06, 1.5, -0.06), (0.06, 1.62, 0.06)), ("chest", 1))

    turns = np.linspace(0, 2 * math.pi, 48, endpoint=False)
    coat = sheet(
        [
            [(0.27 * math.cos(t), y, 0.15 * math.sin(t)) for t in turns]
            for y in np.linspace(0.95, 0.45, 13)
        ],
        closed=True,
    )
    front = np.clip(0.5 + 6 * coat[0][:, 2], 0, 1)
    add("coat", coat, ("skirt_front", front), ("skirt_back", 1 - front))
    cape = [[(x, y, -0.14) for x in np.linspace(-0.2, 0.2, 6)] for y in np.linspace(1.4, 1.0, 6)]
    cape_weight = {"half-weight cape jumps": 0.5, "unweighted cape": 0}.get(fault, 1)
    add("cape", sheet(cape), ("cape_back", cape_weight), ("chest", 1 - cape_weight))

    fan = np.radians(np.linspace(20, 160, 141))
    long = np.full(141, 0.13)
    if fault == "comb crest":
        long = np.where((np.arange(141) // 20) % 2 == 1, 0.09, 0.13)
    crest = [
        [(0, 1.56 + r * math.sin(a), -r * math.cos(a)) for a, r in zip(fan, ring, strict=True)]
        for ring in (np.full(141, 0.05), long)
    ]
    add("crest", sheet(crest), ("chest", 1))
    z = -0.08 if fault == "hidden blade" else 0.08
    add("blade", box((-0.03, 1.52, z - 0.01), (0.03, 1.6, z + 0.01)), ("chest", 1))
    wave = 0.02 if fault == "crumpled cowl" else 0.0
    cowl = [
        [((0.1 + wave * (i % 2)) * math.cos(t), y, (0.1 + wave * (i % 2)) * math.sin(t))
         for i, t in enumerate(turns)]
        for y in (1.46, 1.49)
    ]  # fmt: skip
    add("cowl", sheet(cowl, closed=True), ("chest", 1))
    return out


def turned(angle):
    """A turn about x in degrees. A positive one takes a hanging limb forwards."""
    half = -np.radians(angle) / 2
    zero = np.zeros_like(half)
    return np.stack([np.sin(half), zero, zero, np.cos(half)], 1)


def clips(fault):
    """{clip: {(joint, path): keys}} with one key a frame; the last key is the first again."""
    n = RATE
    phase = np.arange(n + 1) / n * 2 * math.pi
    still = np.zeros(n + 1)
    hips = np.tile(np.array(JOINTS["hips"][1], float), (n + 1, 1))
    if fault == "sinks into the floor":
        hips = hips - [0, 0.04, 0]
    walk = {("cape_back", "rotation"): turned(-8 - 3 * np.sin(phase))}
    front = still if fault == "leg through the coat" else 32 + 4 * np.sin(2 * phase)
    if fault == "coat corner jumps":
        front = front.copy()
        front[20:23] += 60
    if fault in ("cape jumps", "half-weight cape jumps"):
        cape = -8 - 3 * np.sin(phase)
        cape[40] -= 60
        walk["cape_back", "rotation"] = turned(cape)
    walk["skirt_front", "rotation"] = turned(front)
    walk["skirt_back", "rotation"] = turned(still - 20)
    for side, sign in (("l", 1), ("r", -1)):
        swing = sign * np.sin(phase)
        walk[f"thigh_{side}", "rotation"] = turned(24 * swing)
        walk[f"shin_{side}", "rotation"] = turned(-90 * np.maximum(swing, 0))
        walk[f"upper_arm_{side}", "rotation"] = turned(-20 * swing)
    slid = np.zeros((n + 1, 3))
    slid[:, 1] = -0.15 if fault == "coat slides down" else 0
    offset = {j: np.subtract(JOINTS[j][1], JOINTS["hips"][1]) for j in ("skirt_front", "skirt_back")}
    crouch = {(j, "translation"): slid + o for j, o in offset.items()}
    return {"idle": {("hips", "translation"): hips}, "walk": walk, "crouch": crouch}


def write_figure(folder, fault="", edit=None):
    """figure.glb and figure.parts.json"""
    blob, views, accessors = bytearray(), [], []

    def store(values, kind, shape):
        data = np.asarray(values).astype(kind)
        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": data.nbytes})
        blob.extend(data.tobytes() + b"\0" * (-data.nbytes % 4))
        code = {"<f4": 5126, "<u2": 5123, "<u4": 5125}[kind]
        count = data.size // WIDTH[shape]
        accessors.append(
            {"bufferView": len(views) - 1, "componentType": code, "count": count, "type": shape}
        )
        return len(accessors) - 1

    parts, start, points, triangles, ids, weights = [], 0, [], [], [], []
    for name, p, t, i, w in meshes(fault):
        parts.append([name, start, len(p)])
        points.append(p)
        triangles.append(np.array(t) + start)
        ids.append(i)
        weights.append(w)
        start += len(p)
    primitive = {
        "attributes": {
            "POSITION": store(np.concatenate(points), "<f4", "VEC3"),
            "JOINTS_0": store(np.concatenate(ids), "<u2", "VEC4"),
            "WEIGHTS_0": store(np.concatenate(weights), "<f4", "VEC4"),
            "NORMAL": store(np.tile([0, 0, 1.0], (start, 1)), "<f4", "VEC3"),
            "TEXCOORD_0": store(np.zeros((start, 2)), "<f4", "VEC2"),
        },
        "indices": store(np.concatenate(triangles), "<u4", "SCALAR"),
        # The importer's skinned-morph format has a morph target. This one moves nothing.
        "targets": [{"POSITION": store(np.zeros((start, 3)), "<f4", "VEC3")}],
    }
    nodes = []
    for name, (parent, at) in JOINTS.items():
        origin = JOINTS[parent][1] if parent else (0, 0, 0)
        children = [NAMES.index(c) for c, (p, _) in JOINTS.items() if p == name]
        node = {"name": name, "translation": [float(a - b) for a, b in zip(at, origin, strict=True)]}
        nodes.append(node | ({"children": children} if children else {}))
    inverse = np.tile(np.eye(4), (len(NAMES), 1, 1))
    inverse[:, :3, 3] = [-np.array(at, float) for _, at in JOINTS.values()]
    skin = {
        "joints": list(range(len(NAMES))),
        "inverseBindMatrices": store(inverse.transpose(0, 2, 1), "<f4", "MAT4"),
    }
    nodes.append({"name": "figure", "mesh": 0, "skin": 0})
    animations = []
    for clip, tracks in clips(fault).items():
        channels, samplers = [], []
        for (joint, path), keys in tracks.items():
            times = store(np.arange(len(keys)) / RATE, "<f4", "SCALAR")
            values = store(keys, "<f4", "VEC4" if path == "rotation" else "VEC3")
            target = {"node": NAMES.index(joint), "path": path}
            channels.append({"sampler": len(samplers), "target": target})
            samplers.append({"input": times, "output": values})
        animations.append({"name": clip, "channels": channels, "samplers": samplers})
    document = {
        "asset": {"version": "2.0"},
        "nodes": nodes,
        "skins": [skin],
        "meshes": [{"primitives": [primitive], "extras": {"targetNames": ["puff"]}, "weights": [0.7]}],
        "animations": animations,
        "accessors": accessors,
        "bufferViews": views,
    }
    if edit:
        edit(document, store)
    document["buffers"] = [{"byteLength": len(blob)}]
    text = json.dumps(document).encode()
    text += b" " * (-len(text) % 4)
    size = 12 + 8 + len(text) + 8 + len(blob)
    data = struct.pack("<4sIIII", b"glTF", 2, size, len(text), 0x4E4F534A) + text
    glb, sidecar = Path(folder) / "figure.glb", Path(folder) / "figure.parts.json"
    glb.write_bytes(data + struct.pack("<II", len(blob), 0x004E4942) + blob)
    sidecar.write_text(
        json.dumps({"schema": tool.PARTS_SCHEMA, "vertices": start, "parts": parts}),
        encoding="utf-8",
    )
    return glb, sidecar




def random_model(folder, seed):
    """A random rig with random skinning, morph targets and clips, and what it should look like.
    Returns the GLB and a function that evaluates the source in double precision."""
    rng = np.random.default_rng(seed)
    joints, count, targets = int(rng.integers(5, 9)), int(rng.integers(30, 70)), 2
    parents = [-1] + [int(rng.integers(0, j)) for j in range(1, joints)]
    names = [f"j{j}" for j in range(joints)]

    def quat():
        q = rng.normal(size=4)
        return q / np.linalg.norm(q)

    def rotation(q):
        x, y, z, w = q
        return np.array(
            [
                [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)],
            ]
        )

    def local(t, q):
        m = np.eye(4)
        m[:3, :3], m[:3, 3] = rotation(q), t
        return m

    rest_t = [rng.uniform(-0.4, 0.4, 3) for _ in range(joints)]
    rest_q = [quat() for _ in range(joints)]
    world = []
    for j in range(joints):
        m = local(rest_t[j], rest_q[j])
        world.append(m if parents[j] < 0 else world[parents[j]] @ m)
    inverse = np.array([np.linalg.inv(m) for m in world])

    points = rng.uniform(-0.5, 0.5, (count, 3))
    skin = np.array([rng.choice(joints, 4, replace=False) for _ in range(count)])
    raw = rng.uniform(0.05, 1, (count, 4))
    raw[rng.random(count) < 0.3, 2:] = 0  # some vertices have only two joints
    skin_weights = raw / raw.sum(1, keepdims=True)
    deltas = rng.uniform(-0.1, 0.1, (targets, count, 3))
    default = rng.uniform(0, 1, targets)

    # Each clip is {(joint, path): (times, values, interpolation)}.
    def keys(path, n, wide=1.0):
        if path == "rotation":
            q = np.array([quat() for _ in range(n)])
            return q
        return rng.uniform(-wide, wide, (n, 3))

    times = np.array([0, 0.2, 0.5, 0.9, 1.4])
    walk = {
        (0, "rotation"): (times, keys("rotation", 5), "LINEAR"),
        (1, "translation"): (times, keys("translation", 5, 0.3), "LINEAR"),
        (2, "rotation"): (times, keys("rotation", 5), "STEP"),
        (3, "rotation"): (times, keys("rotation", 5), "LINEAR"),
        (4, "translation"): (times, keys("translation", 5, 0.3), "CUBICSPLINE"),
    }
    cubic = rng.uniform(-0.3, 0.3, (5, 3, 3))
    morph_times = np.array([0, 0.7, 1.4])
    morph_keys = rng.uniform(0, 1, (3, targets))

    def build(doc, store):
        prim = doc["meshes"][0]["primitives"][0]
        att = prim["attributes"]
        att["POSITION"] = store(points, "<f4", "VEC3")
        att["JOINTS_0"] = store(skin, "<u2", "VEC4")
        att["WEIGHTS_0"] = store(skin_weights, "<f4", "VEC4")
        att["NORMAL"] = store(np.tile([0, 0, 1.0], (count, 1)), "<f4", "VEC3")
        att["TEXCOORD_0"] = store(np.zeros((count, 2)), "<f4", "VEC2")
        prim["indices"] = store(np.arange(count - count % 3), "<u4", "SCALAR")
        prim["targets"] = [{"POSITION": store(d, "<f4", "VEC3")} for d in deltas]
        doc["meshes"][0]["extras"] = {"targetNames": ["a", "b"]}
        doc["meshes"][0]["weights"] = default.tolist()
        nodes = [{"name": n, "translation": rest_t[j].tolist(), "rotation": rest_q[j].tolist()}
                 for j, n in enumerate(names)]  # fmt: skip
        for j, p in enumerate(parents):
            if p >= 0:
                nodes[p].setdefault("children", []).append(j)
        mesh_node = {"name": "figure", "mesh": 0, "skin": 0}
        doc["nodes"] = [*nodes, mesh_node]
        doc["skins"] = [
            {
                "joints": list(range(joints)),
                "inverseBindMatrices": store(inverse.transpose(0, 2, 1), "<f4", "MAT4"),
            }
        ]
        channels, samplers = [], []
        for (joint, path), (at, values, kind) in walk.items():
            output = cubic if kind == "CUBICSPLINE" else values
            samplers.append(
                {"input": store(at, "<f4", "SCALAR"), "output": store(output, "<f4",
                 "VEC4" if path == "rotation" else "VEC3"), "interpolation": kind}
            )  # fmt: skip
            channels.append({"sampler": len(samplers) - 1, "target": {"node": joint, "path": path}})
        samplers.append(
            {"input": store(morph_times, "<f4", "SCALAR"), "output": store(morph_keys, "<f4", "SCALAR")}
        )
        channels.append({"sampler": len(samplers) - 1, "target": {"node": joints, "path": "weights"}})
        doc["animations"] = [{"name": "walk", "channels": channels, "samplers": samplers}]

    glb, _ = write_figure(folder, edit=build)

    def pose(time):
        """Skin matrices (joints, 4, 4) and morph weights in double precision at `time`."""
        t, q = list(rest_t), list(rest_q)
        for (joint, path), (at, values, kind) in walk.items():
            i = min(max(np.searchsorted(at, time, side="right") - 1, 0), len(at) - 2)
            u = np.clip((time - at[i]) / (at[i + 1] - at[i]), 0, 1)
            if time >= at[-1]:
                i, u = len(at) - 2, 1.0
            if kind == "STEP":
                value = values[i] if time < at[-1] else values[-1]
            elif kind == "CUBICSPLINE":
                span = at[i + 1] - at[i]
                p0, p1 = cubic[i, 1], cubic[i + 1, 1]
                m0, m1 = cubic[i, 2] * span, cubic[i + 1, 0] * span
                h = (2 * u**3 - 3 * u**2 + 1, u**3 - 2 * u**2 + u, -2 * u**3 + 3 * u**2, u**3 - u**2)
                value = h[0] * p0 + h[1] * m0 + h[2] * p1 + h[3] * m1
            elif path == "rotation":
                a, b = values[i], values[i + 1]
                if a @ b < 0:
                    b = -b
                value = slerp_reference(a, b, u)
            else:
                value = (1 - u) * values[i] + u * values[i + 1]
            if path == "rotation":
                q[joint] = value
            else:
                t[joint] = value
        global_m = []
        for j in range(joints):
            m = local(t[j], q[j] / np.linalg.norm(q[j]))
            global_m.append(m if parents[j] < 0 else global_m[parents[j]] @ m)
        i = min(max(np.searchsorted(morph_times, time, side="right") - 1, 0), len(morph_times) - 2)
        u = np.clip((time - morph_times[i]) / (morph_times[i + 1] - morph_times[i]), 0, 1)
        morph = (1 - u) * morph_keys[i] + u * morph_keys[i + 1]
        return np.array([g @ inv for g, inv in zip(global_m, inverse, strict=True)]), morph

    return glb, {"names": names, "points": points, "skin": skin, "weights": skin_weights,
                 "deltas": deltas, "default": default, "pose": pose, "duration": 1.4}  # fmt: skip


def slerp_reference(a, b, u):
    """Spherical interpolation in double precision between unit quaternions with a.b >= 0."""
    dot = min(float(a @ b), 1.0)
    theta = math.acos(dot)
    if theta < 1e-6:
        return (1 - u) * a + u * b
    return (math.sin((1 - u) * theta) * a + math.sin(u * theta) * b) / math.sin(theta)


class CharacterLookCheck(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.checks = self.folder / "checks.json"
        self.write_checks(CHECKS)

    def write_checks(self, checks, schema=tool.LOOKS_SCHEMA):
        self.checks.write_text(json.dumps({"schema": schema, "checks": checks}), encoding="utf-8")

    def run_tool(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = tool.main([str(a) for a in args] + ["--processor", str(PROCESSOR)])
        return code, out.getvalue() + err.getvalue()

    def figure(self, glb):
        """The figure as the importer compiled it. Its files are removed after the test."""
        figure = tool.Figure(glb, PROCESSOR)
        self.addCleanup(figure.close)
        return figure

    def failed(self, fault):
        """The names of the checks that a fault turns red."""
        glb, parts = write_figure(self.folder, fault)
        code, text = self.run_tool(glb, "--parts", parts, "--checks", self.checks)
        red = [line[5:].split(":")[0] for line in text.splitlines() if line.startswith("FAIL")]
        self.assertEqual(code, 1 if red else 0, text)
        self.assertGreater(text.count("PASS"), 0, text)
        return red

    def test_the_figure_as_generated_passes_every_check(self):
        self.assertEqual(self.failed(""), [])

    def test_each_fault_is_caught_by_the_check_made_for_it(self):
        for fault, red in (
            ("sinks into the floor", ["floor"]),
            ("leg through the coat", ["legs", "spots"]),
            ("hidden blade", ["blade"]),
            ("comb crest", ["crest"]),
            ("crumpled cowl", ["cowl"]),
            ("coat slides down", ["band"]),
            ("coat corner jumps", ["walk coat"]),
            ("cape jumps", ["walk cape"]),
        ):
            with self.subTest(fault):
                self.assertEqual(self.failed(fault), red)

    def test_cloth_movement_needs_no_limits_file(self):
        glb, _ = write_figure(self.folder)
        code, text = self.run_tool(glb)
        self.assertEqual(code, 0, text)
        self.assertEqual(text.count("PASS"), 6, "a coat and a cape in three clips\n" + text)
        glb, _ = write_figure(self.folder, "coat corner jumps")
        code, text = self.run_tool(glb)
        self.assertEqual(code, 1, text)

    def test_the_importer_decides_what_a_figure_is_and_its_refusals_are_errors(self):
        def edit_node(update):
            return lambda doc, _: doc["nodes"][1].update(update)

        for label, edit, message in (
            ("no clip channels", lambda d, _: d["animations"][0]["channels"].clear(), "animation.empty"),
            ("duplicate clip", lambda d, _: d["animations"][1].update(name="idle"), "animation.name"),
            ("coarse mesh only", lambda d, _: d["meshes"][0]["extras"].update(body_lod=1), "skin.lod"),
            ("hierarchy cycle", lambda d, _: d["nodes"][1].setdefault("children", []).append(0), "glTF"),
            ("two parents", lambda d, _: d["nodes"][0]["children"].append(NAMES.index("shin_l")), "glTF"),
            ("null animation", lambda d, _: d["animations"].append(None), "glTF"),
            ("huge translation", lambda d, _: d["nodes"][0].update(translation=[1e100, 0, 0]), "skin.transform"),
            ("null mesh extras", lambda d, _: d["meshes"][0].update(extras=None), "morph.metadata"),
            ("bad view bounds", lambda d, _: d["bufferViews"][0].update(byteLength=4), "mesh.accessor"),
            ("negative view", lambda d, _: d["accessors"][0].update(bufferView=-1), "mesh.accessor"),
            ("zero bind rotation", edit_node({"rotation": [0, 0, 0, 0]}), "skin.rotation"),
            ("unit-less bind rotation", edit_node({"rotation": [0, 2, 0, 0]}), "skin.rotation"),
        ):  # fmt: skip
            with self.subTest(label):
                glb, _ = write_figure(self.folder, edit=edit)
                code, text = self.run_tool(glb)
                self.assertEqual(code, 2, text)
                self.assertIn("asset_processor refused", text)
                self.assertIn(message, text)

        no_morph = write_figure(self.folder, edit=lambda d, _: d["meshes"][0].pop("extras"))[0]
        code, text = self.run_tool(no_morph)
        self.assertEqual(code, 2, text)
        self.assertIn("asset_processor refused", text)

    def test_step_keys_and_ancestor_matrices_are_the_importers_to_judge(self):
        def step_key(bad_quat):
            def edit(doc, store):
                walk = doc["animations"][1]
                walk["samplers"][0] = {
                    "input": store([0.0, 1.0], "<f4", "SCALAR"),
                    "output": store([bad_quat, [0.0, 0.0, 0.0, 1.0]], "<f4", "VEC4"),
                    "interpolation": "STEP",
                }

            return edit

        def ancestor_matrix(matrix):
            def edit(doc, _):
                node = {"name": "rig_root", "matrix": matrix.T.ravel().tolist(), "children": [0]}
                doc["nodes"].append(node)

            return edit

        non_affine, singular, sheared = np.eye(4), np.eye(4), np.eye(4)
        non_affine[3, 3] = 2.0
        singular[0, 0] = 0.0
        sheared[0, 1] = 0.5
        for label, edit, message in (
            ("STEP zero quaternion", step_key([0.0, 0.0, 0.0, 0.0]), "animation.keys"),
            ("STEP non-unit quaternion", step_key([0.0, 2.0, 0.0, 0.0]), "animation.keys"),
            ("non-affine matrix", ancestor_matrix(non_affine), "skin.transform"),
            ("singular matrix", ancestor_matrix(singular), "skin.transform"),
            ("sheared matrix", ancestor_matrix(sheared), "skin.shear"),
        ):
            with self.subTest(label):
                glb, _ = write_figure(self.folder, edit=edit)
                code, text = self.run_tool(glb)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

        glb, _ = write_figure(self.folder, edit=step_key(turned(np.array([45.0]))[0].tolist()))
        figure = self.figure(glb)
        palette, _ = figure.sample("walk", 4)
        # Halfway to the identity key the cape must still have the full 45-degree turn.
        c = math.sqrt(0.5)
        rot = figure.matrices(palette, NAMES.index("cape_back"))[2, :3, :3]
        np.testing.assert_allclose(rot, [[1, 0, 0], [0, c, c], [0, -c, c]], atol=1e-6)

    def test_a_figure_is_compiled_on_a_copy_so_no_neighbouring_rig_source_changes_it(self):
        glb, _ = write_figure(self.folder)
        (self.folder / "figure.body_rig_source.json").write_text("{}", encoding="utf-8")
        code, text = self.run_tool(glb)
        self.assertEqual(code, 0, text)
        self.assertTrue((self.folder / "figure.body_rig_source.json").is_file())
        self.assertEqual(sorted(p.name for p in self.folder.glob("figure.*lmesh")), [])

    def test_a_processor_named_relative_to_the_callers_folder_is_found(self):
        glb, _ = write_figure(self.folder)
        folder, name = PROCESSOR.absolute().parent, PROCESSOR.name
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(folder)
        with mock.patch.dict(globals(), PROCESSOR=Path(name)):
            code, text = self.run_tool(glb)
        self.assertEqual(code, 0, text)

    def test_a_missing_or_silent_processor_is_an_error_and_not_a_pass(self):
        glb, _ = write_figure(self.folder)
        for processor, message in (
            (self.folder / "absent", "is not a file"),
            (Path(sys.executable), f"{Path(sys.executable).name} refused"),
        ):
            with self.subTest(processor.name), mock.patch.dict(globals(), PROCESSOR=processor):
                code, text = self.run_tool(glb)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

    def test_a_matrix_on_a_joint_ancestor_moves_the_feet_below_the_floor(self):
        def sink(doc, _):
            transform = np.eye(4)
            transform[1, 3] = -0.04
            doc["nodes"].append({"matrix": transform.T.ravel().tolist(), "children": [0]})

        glb, parts = write_figure(self.folder, edit=sink)
        self.write_checks([CHECKS[0]])
        code, text = self.run_tool(glb, "--parts", parts, "--checks", self.checks)
        self.assertEqual(code, 1, text)
        self.assertIn("FAIL floor", text)

    def test_a_quarter_of_a_sparse_turn_follows_the_shortest_arc_at_constant_speed(self):
        def turn(doc, store):
            walk = doc["animations"][1]
            # The first channel turns the cape. Negating the last key gives the same rotation.
            keys = turned(np.array([0, 120]))
            keys[1] *= -1
            walk["samplers"][0] = {
                "input": store([0, 1], "<f4", "SCALAR"),
                "output": store(keys, "<f4", "VEC4"),
            }

        glb, _ = write_figure(self.folder, edit=turn)
        figure = self.figure(glb)
        palette, _ = figure.sample("walk", 4)
        rotation = figure.matrices(palette, NAMES.index("cape_back"))[1, :3, :3]
        c = math.cos(math.pi / 6)
        np.testing.assert_allclose(rotation, [[1, 0, 0], [0, c, 0.5], [0, -0.5, c]], atol=1e-6)

    def test_the_arc_is_chosen_by_the_runtimes_float_dot_and_not_by_an_exact_one(self):
        # The two keys are a quarter turn apart. In float32 their dot product is exactly 0, as the
        # runtime computes it, so b is not flipped. In exact arithmetic it is -5e-9, which flips b
        # and turns the midpoint by about 180 degrees.
        a = np.array([0.5, 0.5, 0.5, 0.5], np.float32)
        b = np.array([0.70710677, -1e-8, -0.70710677, 0], np.float32)
        self.assertLess(float(a.astype(float) @ b.astype(float)), 0)

        def arc(doc, store):
            walk = doc["animations"][1]
            walk["samplers"][0] = {
                "input": store([0, 1], "<f4", "SCALAR"),
                "output": store([a, b], "<f4", "VEC4"),
                "interpolation": "LINEAR",
            }

        glb, _ = write_figure(self.folder, edit=arc)
        figure = self.figure(glb)
        palette, _ = figure.sample("walk", 4)
        turn = figure.matrices(palette, NAMES.index("cape_back"))[2, :3, :3]

        def matrix(q):
            x, y, z, w = q / np.linalg.norm(q)
            return np.array(
                [
                    [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                    [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                    [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)],
                ]
            )

        a, b = a.astype(float), b.astype(float)
        np.testing.assert_allclose(turn, matrix(a + b), atol=1e-6)  # not flipped: dot is 0
        self.assertGreater(np.abs(turn - matrix(a - b)).max(), 1.0)

    def test_weights_are_the_importers_255_units_and_decide_the_ground_check(self):
        # Two joints that move 25 cm apart carry a vertex 9.5 mm below the floor with equal weights.
        # In exact weights it stays at -9.5 mm and passes the 1 cm limit. The importer cuts the
        # weights into 255 units, 128 and 127, which moves it to -10.48 mm: the game shows a fail.
        reference, _ = write_figure(self.folder)
        base = self.figure(reference)
        count = len(base.points)

        def pin(doc, store):
            prim = doc["meshes"][0]["primitives"][0]
            att = prim["attributes"]
            at = np.array([[0, -0.0095, 0.3], [0.05, -0.0095, 0.3], [0, -0.0095, 0.35]])
            front, back = NAMES.index("skirt_front"), NAMES.index("skirt_back")
            att["POSITION"] = store(np.vstack([base.points, at]), "<f4", "VEC3")
            att["JOINTS_0"] = store(
                np.vstack([base.skin_joints, np.tile([front, back, 0, 0], (3, 1))]), "<u2", "VEC4"
            )
            att["WEIGHTS_0"] = store(
                np.vstack([base.skin_weights, np.tile([0.5, 0.5, 0, 0], (3, 1))]), "<f4", "VEC4"
            )
            att["NORMAL"] = store(np.tile([0, 0, 1.0], (count + 3, 1)), "<f4", "VEC3")
            att["TEXCOORD_0"] = store(np.zeros((count + 3, 2)), "<f4", "VEC2")
            prim["targets"] = [{"POSITION": store(np.zeros((count + 3, 3)), "<f4", "VEC3")}]
            prim["indices"] = store(
                np.concatenate([base.triangles.ravel(), [count, count + 1, count + 2]]),
                "<u4",
                "SCALAR",
            )
            idle = doc["animations"][0]
            for joint, dy in (("skirt_front", -0.25), ("skirt_back", 0.25)):
                rest = np.subtract(JOINTS[joint][1], JOINTS["hips"][1])
                target = {"node": NAMES.index(joint), "path": "translation"}
                idle["channels"].append({"sampler": len(idle["samplers"]), "target": target})
                idle["samplers"].append(
                    {
                        "input": store([0, 1 / RATE], "<f4", "SCALAR"),
                        "output": store([rest + [0, dy, 0]] * 2, "<f4", "VEC3"),
                    }
                )

        glb, parts = write_figure(self.folder, edit=pin)
        sidecar = json.loads(parts.read_text(encoding="utf-8"))
        sidecar["parts"].append(["pin", count, 3])
        sidecar["vertices"] += 3
        parts.write_text(json.dumps(sidecar), encoding="utf-8")
        figure = self.figure(glb)
        units = np.rint(figure.skin_weights[count] * 255)
        np.testing.assert_array_equal(units[:2], [128, 127])
        palette, morphs = figure.sample("idle", 1)
        low = figure.skinned(palette, morphs)[0, count:, 1]
        np.testing.assert_allclose(low, -0.0095 - 0.25 / 255, atol=2e-6)
        self.assertLess(low.max(), -0.01)
        self.write_checks([CHECKS[0]])
        code, text = self.run_tool(glb, "--parts", parts, "--checks", self.checks)
        self.assertEqual(code, 1, text)
        self.assertIn("FAIL floor: lowest point between -1.0 and", text)

    def test_the_morph_default_is_the_importers_byte_and_a_morph_can_make_cloth_jump(self):
        glb, _ = write_figure(self.folder)
        _, defaults = self.figure(glb).sample("walk", 1)
        # 0.7 is converted to float32 first: 0.699999988 * 255 + 0.5 is 178.9999, which is 178.
        # An exact 0.7 would round to 179.
        self.assertEqual(defaults[0, 0], 178)

        def jump(doc, store):
            mesh = doc["meshes"][0]
            primitive = mesh["primitives"][0]
            count = doc["accessors"][primitive["attributes"]["POSITION"]]["count"]
            delta = np.tile([0, 0, 0.4], (count, 1))
            primitive["targets"] = [{"POSITION": store(delta, "<f4", "VEC3")}]
            mesh["weights"] = [1]
            doc["nodes"][-1]["weights"] = [0.5]
            idle = doc["animations"][0]
            target = {"node": len(doc["nodes"]) - 1, "path": "weights"}
            idle["channels"].append({"sampler": len(idle["samplers"]), "target": target})
            idle["samplers"].append(
                {
                    "input": store([0, 0.5, 0.75], "<f4", "SCALAR"),
                    "output": store([0, 1, 0], "<f4", "SCALAR"),
                    "interpolation": "STEP",
                }
            )

        glb, _ = write_figure(self.folder, edit=jump)
        figure = self.figure(glb)
        _, defaults = figure.sample("walk", 1)
        self.assertEqual(defaults[0, 0], 128)
        code, text = self.run_tool(glb)
        self.assertEqual(code, 1, text)
        self.assertIn("FAIL idle coat", text)
        self.assertIn("FAIL idle cape", text)

    def test_every_unnamed_clip_and_half_weight_cloth_point_is_checked(self):
        def unnamed(doc, _):
            for animation in doc["animations"]:
                del animation["name"]

        glb, _ = write_figure(self.folder, "half-weight cape jumps", unnamed)
        code, text = self.run_tool(glb)
        self.assertEqual(code, 1, text)
        self.assertIn("PASS anim0 cape", text)
        self.assertIn("FAIL anim1 cape", text)
        self.assertIn("PASS anim2 cape", text)

    def test_unmeasurable_clothing_is_an_error(self):
        def no_cloth(doc, _):
            for node in doc["nodes"]:
                node.pop("name", None)

        for fault, edit, message in (
            ("", no_cloth, "no coat or cape"),
            ("unweighted cape", None, "no vertices"),
            ("", lambda d, _: d.pop("animations"), "no clips"),
        ):
            with self.subTest(message):
                glb, _ = write_figure(self.folder, fault, edit)
                code, text = self.run_tool(glb)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

    def test_a_file_that_cannot_be_judged_is_an_error_and_not_a_pass(self):
        glb, parts = write_figure(self.folder)
        args = (glb, "--parts", parts, "--checks", self.checks)
        for checks, message in (
            ([CHECKS[0] | {"clip": "fly"}], "no 'fly' clip"),
            ([CHECKS[1] | {"frames": 0}], "positive integer"),
            ([CHECKS[2] | {"frames": -1}], "positive integer"),
            ([CHECKS[2] | {"views": []}], "finite angle"),
            ([CHECKS[3] | {"views": []}], "finite angle"),
            ([CHECKS[5] | {"parts": ["hat"]}], "no part begins with hat"),
            ([{"kind": "taste"}], "unknown kind"),
            ([{"kind": "run"}], "unknown kind"),
            ([CHECKS[0] | {"colour": 1}], "check 'floor'"),
            ([], "at least one check"),
        ):
            with self.subTest(message):
                self.write_checks(checks)
                code, text = self.run_tool(*args)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)
        self.write_checks(CHECKS)
        sidecar = json.loads(parts.read_text(encoding="utf-8"))
        sidecar["vertices"] += 1
        parts.write_text(json.dumps(sidecar), encoding="utf-8")
        code, text = self.run_tool(*args)
        self.assertEqual(code, 2, text)
        self.assertIn("another export", text)
        glb.write_bytes(b"not a model")
        self.assertEqual(self.run_tool(glb)[0], 2)

    def test_every_empty_view_or_sample_guard_is_an_error(self):
        glb, parts = write_figure(self.folder)
        figure = self.figure(glb)
        args = (glb, "--parts", parts, "--checks", self.checks)

        # islands: hidden blade is completely occluded by head from view 0.
        hidden_glb, hidden_parts = write_figure(self.folder, "hidden blade")
        self.write_checks([CHECKS[2] | {"cover": ["blade"], "frames": 1, "views": [0]}])
        code, text = self.run_tool(hidden_glb, "--parts", hidden_parts, "--checks", self.checks)
        self.assertEqual(code, 2, text)
        self.assertIn("no cover visible", text)

        # visible_share: blade on the head is off-frame when framed around foot.
        self.write_checks([CHECKS[3] | {"parts": ["blade"], "around": ["foot"], "views": [0]}])
        code, text = self.run_tool(*args)
        self.assertEqual(code, 2, text)
        self.assertIn("no part to measure", text)

        # bare_band (no triangles in band): foot sits far below the band under coat top.
        self.write_checks([CHECKS[6] | {"parts": ["foot"], "frames": 1}])
        code, text = self.run_tool(*args)
        self.assertEqual(code, 2, text)
        self.assertIn("no triangles to measure in the band", text)

        # bare_band (no cover or band visible in view): camera framed on head misses coat and leg.
        self.write_checks([CHECKS[6] | {"around": ["head"], "frames": 1}])
        code, text = self.run_tool(*args)
        self.assertEqual(code, 2, text)
        self.assertIn("no cover or band visible", text)

        def crest_at(positions):
            def edit(doc, store):
                sidecar = json.loads(parts.read_text(encoding="utf-8"))
                start, count = next((s, c) for name, s, c in sidecar["parts"] if name == "crest")
                prim = doc["meshes"][0]["primitives"][0]
                pos = figure.points.copy()
                pos[start : start + count] = positions[0]
                for i, value in positions[1].items():
                    pos[start + i] = value
                prim["attributes"]["POSITION"] = store(pos, "<f4", "VEC3")

            return edit

        # outline (completely occluded): collapse crest inside the opaque head box.
        buried_glb, buried_parts = write_figure(self.folder, edit=crest_at(([0.0, 1.56, 0.0], {})))
        self.write_checks([CHECKS[4]])
        code, text = self.run_tool(buried_glb, "--parts", buried_parts, "--checks", self.checks)
        self.assertEqual(code, 2, text)
        self.assertIn("no outline to measure", text)

        # outline (too narrow to span an angular bin): one sub-pixel crest sliver outside head.
        sliver = crest_at(([0.0, 1.56, 0.09], {1: [0.0, 1.5602, 0.09], 2: [0.0, 1.56, 0.0902]}))
        sliver_glb, sliver_parts = write_figure(self.folder, edit=sliver)
        self.write_checks([CHECKS[4]])
        code, text = self.run_tool(sliver_glb, "--parts", sliver_parts, "--checks", self.checks)
        self.assertEqual(code, 2, text)
        self.assertIn("no outline to measure", text)

        # folds: a part with only one isolated triangle has no shared edges to measure.
        def isolated_triangle(doc, store):
            prim = doc["meshes"][0]["primitives"][0]
            att = prim["attributes"]
            n = len(figure.points)
            extra_pos = np.array([[0.0, 1.5, 0.3], [0.05, 1.5, 0.3], [0.0, 1.55, 0.3]], float)
            extra_jnt = np.tile([NAMES.index("chest"), 0, 0, 0], (3, 1))
            extra_wgt = np.tile([1.0, 0.0, 0.0, 0.0], (3, 1))
            att["POSITION"] = store(np.vstack([figure.points, extra_pos]), "<f4", "VEC3")
            att["JOINTS_0"] = store(np.vstack([figure.skin_joints, extra_jnt]), "<u2", "VEC4")
            att["WEIGHTS_0"] = store(np.vstack([figure.skin_weights, extra_wgt]), "<f4", "VEC4")
            att["NORMAL"] = store(np.tile([0, 0, 1.0], (n + 3, 1)), "<f4", "VEC3")
            att["TEXCOORD_0"] = store(np.zeros((n + 3, 2)), "<f4", "VEC2")
            prim["targets"] = [{"POSITION": store(np.zeros((n + 3, 3)), "<f4", "VEC3")}]
            prim["indices"] = store(
                np.vstack([figure.triangles, [[n, n + 1, n + 2]]]).ravel(), "<u4", "SCALAR"
            )

        chip_glb, chip_parts = write_figure(self.folder, edit=isolated_triangle)
        chip_sidecar = json.loads(chip_parts.read_text(encoding="utf-8"))
        chip_sidecar["parts"].append(["chip", chip_sidecar["vertices"], 3])
        chip_sidecar["vertices"] += 3
        chip_parts.write_text(json.dumps(chip_sidecar), encoding="utf-8")
        self.write_checks([CHECKS[5] | {"parts": ["chip"]}])
        code, text = self.run_tool(chip_glb, "--parts", chip_parts, "--checks", self.checks)
        self.assertEqual(code, 2, text)
        self.assertIn("no shared edges", text)

    def test_compiled_geometry_is_charged_to_the_array_budget_and_limited(self):
        glb, _ = write_figure(self.folder)
        figure = self.figure(glb)
        used = figure.geometry.used
        # Points, joints, weights, triangles, inverse matrices and the morph targets, at 8 bytes.
        joints = len(NAMES)
        parts = (
            figure.points.size, figure.skin_joints.size, figure.skin_weights.size,
            figure.triangles.size, 16 * joints, figure.deltas.size,
        )  # fmt: skip
        self.assertEqual(used, 8 * sum(parts))
        with mock.patch.object(tool, "MAX_ARRAY_BYTES", used):
            self.figure(glb)
        with mock.patch.object(tool, "MAX_ARRAY_BYTES", used - 1):
            with self.assertRaisesRegex(tool.CheckError, "array budget"):
                tool.Figure(glb, PROCESSOR)
        for field, count in (
            ("MAX_VERTICES", len(figure.points)),
            ("MAX_INDICES", figure.triangles.size),
        ):
            with self.subTest(field=field):
                with mock.patch.object(tool, field, count):
                    self.figure(glb)
                with mock.patch.object(tool, field, count - 1):
                    with self.assertRaisesRegex(tool.CheckError, "LOD0 geometry limit"):
                        tool.Figure(glb, PROCESSOR)
        with mock.patch.object(tool, "MAX_COMPILED_BYTES", 64):
            with self.assertRaisesRegex(tool.CheckError, "exceeds"):
                tool.Figure(glb, PROCESSOR)

    def test_the_compiled_file_is_not_kept_after_the_figure_is_read(self):
        glb, _ = write_figure(self.folder)
        files = []
        read_file = runtime.read_file

        def spy(path, limit):
            data = read_file(path, limit)
            files.append((Path(path).suffix, weakref.ref(data)))
            return data

        with mock.patch.object(runtime, "read_file", spy):
            figure = self.figure(glb)
            figure.sample("walk", 4)
        self.assertEqual([suffix for suffix, _ in files], [".lmesh", ".lanim"])
        self.assertIsNone(files[0][1](), "the mesh file is still in memory")
        self.assertIsNotNone(files[1][1](), "the clip being sampled is the one kept")
        figure.close()
        self.assertFalse(Path(figure.work.name).exists())

    def test_batched_measurements_keep_depth_order_crossings_and_peak_frame(self):
        points = np.array([[1, 1], [3, 1], [1, 3]] * 3)
        triangles = np.arange(9).reshape(3, 3)
        depth = np.repeat([1.0, 1.0, 0.0], 3)
        sheet = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0], [0.2, 0.2, -1], [0.2, 0.2, 1]])
        edges = np.array([[3, 4], [0, 1], [4, 3]])
        sizes = []
        real = tool.batches

        def spy(indices, samples_per_item):
            for batch in real(indices, samples_per_item):
                sizes.append((len(indices), len(batch)))
                yield batch

        with mock.patch.object(tool, "MAX_BATCH_SAMPLES", 2), mock.patch.object(tool, "batches", spy):
            self.assertEqual(tool.drawn(points, depth, triangles, 5)[1, 1], 1)
            drawn_sizes, sizes[:] = list(sizes), []
            self.assertEqual(tool.crossings(sheet, edges, np.array([[0, 1, 2]])), 2)
        # Three triangles are drawn one at a time: no batch holds more than the limit allows.
        self.assertEqual(drawn_sizes, [(3, 1)] * 3)
        # Three edges cross-checked against one triangle in batches of two samples at most.
        self.assertGreater(len(sizes), 1)
        self.assertEqual(max(length for _, length in sizes), 2)
        self.assertEqual(sum(length for _, length in sizes), 3)

        glb, _ = write_figure(self.folder, "coat corner jumps")
        figure = self.figure(glb)
        expected = tool.cloth_movement(figure)
        self.assertTrue(any(not row["ok"] and row["frame"] > 0 for row in expected))
        with mock.patch.object(tool, "MAX_BATCH_SAMPLES", 100 * RATE), mock.patch.object(
            figure, "skinned", wraps=figure.skinned
        ) as skinned:
            self.assertEqual(tool.cloth_movement(figure), expected)
            self.assertEqual(max(len(call.args[2]) for call in skinned.call_args_list), 100)
            self.assertGreater(len(skinned.call_args_list), 6, "every clip needs several batches")

    def test_every_clip_is_sampled_with_the_previous_one_released(self):
        glb, parts = write_figure(self.folder)
        figure = self.figure(glb)
        seen = []
        sample = figure.sample

        def spy(*args, **kwargs):
            self.assertEqual([ref() for ref in seen if ref() is not None], [], "kept a palette")
            result = sample(*args, **kwargs)
            seen.append(weakref.ref(result[0]))
            return result

        with mock.patch.object(figure, "sample", spy):
            rows = tool.cloth_movement(figure)
        self.assertEqual(len(seen), 3)
        self.assertEqual(len(rows), 6)
        self.assertEqual([ref() for ref in seen], [None] * 3)

        # The pose cache keeps the skinned vertices of a pose and not the palette they came from.
        seen.clear()
        looks = tool.Looks(figure, tool.read_json(parts, "parts"))
        with mock.patch.object(figure, "sample", spy):
            looks.pose("idle", 1)
            looks.pose("walk", 2)
        self.assertEqual(len(seen), 2)
        self.assertEqual([ref() for ref in seen], [None] * 2)

    def test_a_clip_is_read_without_expanding_its_keys(self):
        glb, _ = write_figure(self.folder)
        figure = self.figure(glb)
        keys, frames = 1_000_000, 60
        hips = int(figure.skeleton.joints["hash"][0])
        head = struct.pack("<4sIIf", runtime.LANM_MAGIC, 3, 1, 1.0)
        track = struct.pack("<5I", hips, 1, keys, 4, runtime.LINEAR)
        at = np.linspace(0, 1, keys, dtype="<f4")
        values = np.tile(np.array([0, 0, 0, 1], "<f4"), (keys, 1))
        big = Path(figure.work.name) / "figure.big.lanim"
        big.write_bytes(head + track + at.tobytes() + values.tobytes())
        figure.clips["big"] = big
        del at, values
        size = big.stat().st_size
        self.assertEqual(size, 36 + 20 * keys)
        tracemalloc.start()
        try:
            palette, _ = figure.sample("big", frames)
            peak = tracemalloc.get_traced_memory()[1]
        finally:
            tracemalloc.stop()
        self.assertEqual(palette.shape, (frames, len(NAMES), 16))
        # The file's bytes once and a small palette. Keys held as float64 would be 1.6 times the
        # file again, and the square of every key another 0.4.
        self.assertLess(peak, size + 2**21)
        # Its bytes are charged to the budget before they are read.
        used = figure.geometry.used + size + 8 * frames * 2 * len(NAMES) * 16 + 8 * frames
        figure.loaded = None
        with mock.patch.object(tool, "MAX_ARRAY_BYTES", used):
            figure.sample("big", frames)
        with mock.patch.object(tool, "MAX_ARRAY_BYTES", used - 1):
            with self.assertRaisesRegex(tool.CheckError, "array budget"):
                figure.sample("big", frames)

    def test_pose_cache_counts_distinct_poses_before_sampling(self):
        glb, parts = write_figure(self.folder)
        figure = self.figure(glb)
        looks = tool.Looks(figure, tool.read_json(parts, "parts"))
        # One pose plus the clip and the temporary matrices fits. Two cached poses alone do not.
        extra = figure.clips["idle"].stat().st_size + 8 * 2 * len(NAMES) * 16 + 8
        self.assertLess(extra, figure.points.nbytes)
        limit = figure.geometry.used + figure.points.nbytes + extra
        with mock.patch.object(tool, "MAX_ARRAY_BYTES", limit):
            pose = looks.pose("idle", 1)
            self.assertIs(looks.pose("idle", 1), pose)
            with mock.patch.object(figure, "sample", wraps=figure.sample) as sample:
                with self.assertRaisesRegex(tool.CheckError, "pose cache.*array budget"):
                    looks.pose("crouch", 1)
                sample.assert_not_called()
        with mock.patch.object(tool, "MAX_SKINNED_SAMPLES", len(figure.points)):
            with self.assertRaisesRegex(tool.CheckError, "too many skinned"):
                looks.pose("crouch", 1)
        self.assertEqual(looks.pose("crouch", 1).shape, pose.shape)

    def test_matrix_budget_is_checked_before_sampling(self):
        glb, _ = write_figure(self.folder)
        figure = self.figure(glb)
        matrices = 8 * 2 * len(NAMES) * 16 * 2  # world and joint matrices of two frames
        morphs = 8 * 2
        before = figure.geometry.used + figure.clips["idle"].stat().st_size
        with mock.patch.object(tool, "MAX_ARRAY_BYTES", before + matrices + morphs):
            figure.sample("idle", 2)
        for limit, message in (
            (before + matrices + morphs - 1, "morph weights.*array budget"),
            (before + matrices - 1, "matrices.*array budget"),
            (before - 1, "clip 'idle'.*array budget"),
        ):
            with self.subTest(message), mock.patch.object(tool, "MAX_ARRAY_BYTES", limit):
                with self.assertRaisesRegex(tool.CheckError, message):
                    figure.sample("idle", 2)

    def test_out_of_range_json_numbers_are_cli_errors(self):
        huge = 10**400
        glb, _ = write_figure(
            self.folder, edit=lambda d, _: d["nodes"][0].update(translation=[huge, 0, 0])
        )
        code, text = self.run_tool(glb)
        self.assertEqual(code, 2, text)
        self.assertIn("JSON numbers must be finite", text)

        glb, parts = write_figure(self.folder, "sinks into the floor")
        args = (glb, "--parts", parts, "--checks", self.checks)
        self.write_checks([CHECKS[0]])
        code, text = self.run_tool(*args)
        self.assertEqual(code, 1, text)
        self.assertIn("FAIL floor", text)
        for check, token, message in (
            (CHECKS[0] | {"below_cm": "number"}, "1e999", "JSON numbers must be finite"),
            (CHECKS[2] | {"views": ["number"]}, str(huge), "JSON numbers must be finite"),
            (CHECKS[0] | {"above_cm": "number"}, "true", "above_cm must be a finite number"),
            (CHECKS[0] | {"above_cm": "number"}, "[5]", "above_cm must be a finite number"),
        ):
            with self.subTest(token=token):
                self.write_checks([check])
                raw = self.checks.read_text(encoding="utf-8").replace('"number"', token)
                self.checks.write_text(raw, encoding="utf-8")
                code, text = self.run_tool(*args)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

    def test_oversized_checks_file_is_refused_with_admissible_parts(self):
        glb, parts = write_figure(self.folder)
        limit = parts.stat().st_size
        self.assertGreater(self.checks.stat().st_size, limit)
        with mock.patch.object(tool, "MAX_JSON_BYTES", limit):
            code, text = self.run_tool(glb, "--parts", parts, "--checks", self.checks)
            self.assertEqual(code, 2, text)
            self.assertIn(f"{self.checks} exceeds the JSON size limit", text)

    def test_untrusted_glb_and_json_inputs_are_refused_cleanly(self):
        glb, parts = write_figure(self.folder)
        args = (glb, "--parts", parts, "--checks", self.checks)

        # File size bounds on the GLB, its embedded document and --parts.
        with mock.patch.object(tool, "MAX_GLB_BYTES", 64):
            code, text = self.run_tool(glb)
            self.assertEqual(code, 2, text)
            self.assertIn("size limit", text)
        with mock.patch.object(tool, "MAX_GLB_JSON_BYTES", 64):
            code, text = self.run_tool(glb)
            self.assertEqual(code, 2, text)
            self.assertIn("GLB JSON size limit", text)
        with mock.patch.object(tool, "MAX_JSON_BYTES", 32):
            code, text = self.run_tool(*args)
            self.assertEqual(code, 2, text)
            self.assertIn(f"{parts} exceeds the JSON size limit", text)

        # Malformed GLB container headers and chunks.
        raw_glb = glb.read_bytes()
        json_len = struct.unpack_from("<I", raw_glb, 12)[0]
        for label, payload, message in (
            ("version", raw_glb[:4] + struct.pack("<I", 1) + raw_glb[8:], "unsupported GLB version"),
            (
                "header length",
                raw_glb[:8] + struct.pack("<I", len(raw_glb) + 4) + raw_glb[12:],
                "GLB header length",
            ),
            (
                "chunk 0 type",
                raw_glb[:16] + struct.pack("<I", 0x004E4942) + raw_glb[20:],
                "JSON chunk",
            ),
            (
                "truncated chunk",
                raw_glb[:8] + struct.pack("<I", 20 + json_len) + raw_glb[12 : 20 + json_len - 4],
                "truncated",
            ),
        ):
            with self.subTest(label):
                bad_path = self.folder / "bad.glb"
                bad_path.write_bytes(payload)
                code, text = self.run_tool(bad_path)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

        # Untrusted --parts and --checks JSON shapes, deep nesting, and excessive frames.
        good_glb, good_parts = write_figure(self.folder)
        self.write_checks([CHECKS[0] | {"frames": tool.MAX_FRAMES + 1}])
        code, text = self.run_tool(good_glb, "--parts", good_parts, "--checks", self.checks)
        self.assertEqual(code, 2, text)
        self.assertIn("exceeds the limit", text)

        for label, bad_parts, bad_checks, message in (
            ("parts array", "[]", None, "JSON object"),
            (
                "negative part range",
                json.dumps({"schema": tool.PARTS_SCHEMA, "vertices": 1, "parts": [["a", -1, 1]]}),
                None,
                "invalid part range",
            ),
            ("checks array", None, "[]", "JSON object"),
            (
                "null check item",
                None,
                json.dumps({"schema": tool.LOOKS_SCHEMA, "checks": [None]}),
                "JSON objects",
            ),
            ("deeply nested json", '{"a":' * 10000 + "0" + "}" * 10000, None, "nested too deeply"),
            (
                "non-finite json constant",
                None,
                '{"schema": "luminumbra.character_looks.v1", "checks": [{"kind": "ground", "clip": "idle", "frames": 1, "below_cm": NaN, "above_cm": 1}]}',
                "invalid JSON constant",
            ),
        ):
            with self.subTest(label):
                p = self.folder / "u_parts.json"
                c = self.folder / "u_checks.json"
                p.write_text(
                    bad_parts if bad_parts is not None else good_parts.read_text(encoding="utf-8"),
                    encoding="utf-8",
                )
                c.write_text(
                    bad_checks
                    if bad_checks is not None
                    else json.dumps({"schema": tool.LOOKS_SCHEMA, "checks": CHECKS[:1]}),
                    encoding="utf-8",
                )
                code, text = self.run_tool(good_glb, "--parts", p, "--checks", c)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

    def test_only_interpolated_rotations_are_normalized(self):
        cape = NAMES.index("cape_back")

        def rotations(doc, store):
            doc["nodes"][cape]["rotation"] = [1.00004, 0, 0, 0]
            walk = doc["animations"][1]
            walk["samplers"][0] = {
                "input": store([0, 0.25, 0.75], "<f4", "SCALAR"),
                "output": store([[0, 0, 0, 1], [1.0004, 0, 0, 0], [0, 0, 0, 1]], "<f4", "VEC4"),
                "interpolation": "STEP",
            }
            walk["samplers"][1] = {
                "input": store([0, 0.5], "<f4", "SCALAR"),
                "output": store([[1.0004, 0, 0, 0]] * 2, "<f4", "VEC4"),
                "interpolation": "LINEAR",
            }

        def copied(x):
            # MatrixFromJointPose multiplies the stored float32 components without rescaling.
            x = np.float32(x)
            scale = np.float32(1) - np.float32(2) * (x * x)
            return np.diag([1, scale, scale]).astype(float)

        glb, _ = write_figure(self.folder, edit=rotations)
        figure = self.figure(glb)
        idle, _ = figure.sample("idle", 1)
        np.testing.assert_array_equal(figure.matrices(idle, cape)[0, :3, :3], copied(1.00004))
        walk, _ = figure.sample("walk", 4)
        np.testing.assert_array_equal(figure.matrices(walk, cape)[2, :3, :3], copied(1.0004))
        linear = figure.matrices(walk, NAMES.index("skirt_front"))[:, :3, :3]
        for frame in (0, 2, 3):
            np.testing.assert_array_equal(linear[frame], copied(1.0004))
        np.testing.assert_array_equal(linear[1], np.diag([1.0, -1, -1]))

    def test_the_shipped_limits_have_all_arguments_and_keep_their_sample_counts(self):
        common = [
            ("ground", "crawl", 16, (), (1.0, 1.2)),
            ("bare_band", "crawl", 4, (), (27, 12)),
        ]
        # Kind, clip, frames, camera angles and numeric limits in argument order.
        expected = {
            "sen": [*common, ("outline", "idle", 1, (), (1.2,))],
            "ilo": [
                *common,
                ("visible_share", "idle", 1, (0, 20, -20), (0.5,)),
                ("crossings", "crouch_walk", 12, (), (500,)),
                ("crossings", "crouch_walk", 12, (), (1500,)),
                ("crossings", "crouch", 4, (), (200,)),
                ("islands", "run", 24, (0, 30, -30, 90, -90), (0.8,)),
                ("folds", "idle", 1, (), (550,)),
            ],
        }
        files = {p.stem: p for p in (HERE / "character_looks").glob("*.json")}
        self.assertTrue(expected.keys() <= files.keys())
        for race, path in files.items():
            with self.subTest(path.name):
                recipe = HERE / "character_kits" / path.name
                self.assertTrue(recipe.is_file(), "limits belong to a character with a recipe")
                samples = []
                for check in tool.read_looks(path):
                    self.assertTrue(check.pop("name"))
                    kind = check.pop("kind")
                    self.assertIn(kind, tool.Looks.KINDS)
                    signature = inspect.signature(getattr(tool.Looks, kind))
                    args = signature.bind(None, **check).arguments
                    self.assertTrue(args["clip"])
                    frames = args.get("frames", 1)
                    self.assertIs(type(frames), int)
                    self.assertGreater(frames, 0)
                    angles = tuple(tool.view_angles(args["views"])) if "views" in args else ()
                    limits = []
                    for key, value in args.items():
                        if key in ("parts", "cover", "around", "body"):
                            self.assertIsInstance(value, list)
                            self.assertTrue(value)
                            self.assertTrue(all(isinstance(p, str) and p for p in value))
                        elif key not in ("self", "clip", "frames", "views"):
                            self.assertIn(type(value), (int, float))
                            self.assertTrue(math.isfinite(value) and value > 0)
                            limits.append(value)
                    samples.append((kind, args["clip"], frames, angles, tuple(limits)))
                if race in expected:
                    self.assertCountEqual(samples, expected[race])


class CharacterRuntime(unittest.TestCase):
    """What the compiled files hold and what the game makes of them, on random rigs."""

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)

    def test_the_compiled_mesh_is_the_source_with_weights_cut_into_255_units(self):
        for seed in range(6):
            with self.subTest(seed=seed):
                glb, source = random_model(self.folder, seed)
                figure = tool.Figure(glb, PROCESSOR)
                self.addCleanup(figure.close)
                np.testing.assert_array_equal(figure.points, source["points"].astype(np.float32))
                np.testing.assert_array_equal(figure.deltas, source["deltas"].astype(np.float32))
                self.assertEqual(figure.names, source["names"])
                want = np.floor(source["default"].astype(np.float32).astype(float) * 255 + 0.5)
                np.testing.assert_array_equal(figure.skeleton.defaults, want)
                units = np.rint(figure.skin_weights * 255)
                np.testing.assert_array_equal(units.sum(1), 255)
                for v in range(len(units)):
                    got = {figure.names[j]: u for j, u in zip(figure.skin_joints[v], units[v]) if u}
                    exact = {
                        source["names"][j]: 255 * w
                        for j, w in zip(source["skin"][v], source["weights"][v])
                        if w
                    }
                    self.assertEqual(got.keys(), exact.keys())
                    for name, unit in got.items():
                        self.assertLess(abs(unit - exact[name]), 1, (v, name))
                    # The largest remainder: whoever gets the extra unit had the largest fraction.
                    gained = [n for n in got if got[n] > exact[n]]
                    lost = [n for n in got if got[n] < exact[n]]
                    for g in gained:
                        for n in lost:
                            self.assertGreaterEqual(exact[g] % 1, exact[n] % 1 - 1e-9)

    def test_sampled_clips_follow_the_source_in_the_games_float32_arithmetic(self):
        for seed in range(6):
            with self.subTest(seed=seed):
                glb, source = random_model(self.folder, seed)
                figure = tool.Figure(glb, PROCESSOR)
                self.addCleanup(figure.close)
                frames = 23
                times = runtime.frame_times(figure.clip("walk", tool.ArrayBudget()).duration, frames)
                palette, morphs = figure.sample("walk", frames)
                self.assertEqual(palette.dtype, np.float32)
                self.assertEqual(morphs.dtype, np.uint8)
                self.assertAlmostEqual(float(times[-1]), source["duration"], delta=source["duration"])
                for f, time in enumerate(times):
                    skin, morph = source["pose"](float(time))
                    for j in range(len(source["names"])):
                        np.testing.assert_allclose(
                            figure.matrices(palette, j)[f], skin[j], atol=3e-5, err_msg=(f, j)
                        )
                    np.testing.assert_allclose(morphs[f], np.floor(morph * 255 + 0.5), atol=1)
                # The skinned vertices, with the weights the importer wrote.
                skinned = figure.skinned(palette, morphs)
                for f in (0, 7, 22):
                    skin, _ = source["pose"](float(times[f]))
                    base = source["points"].astype(np.float32).astype(float)
                    for t in range(len(morphs[f])):
                        base = base + morphs[f][t] / 255 * source["deltas"][t].astype(np.float32)
                    homogeneous = np.c_[base, np.ones(len(base))]
                    out = np.zeros_like(base)
                    for k in range(4):
                        names = [figure.names[j] for j in figure.skin_joints[:, k]]
                        matrix = np.array([skin[source["names"].index(n)] for n in names])
                        out += figure.skin_weights[:, k : k + 1] * np.einsum(
                            "vij,vj->vi", matrix, homogeneous
                        )[:, :3]
                    np.testing.assert_allclose(skinned[f], out, atol=5e-5)

    def test_the_deterministic_sine_and_arctangent_follow_the_math_library(self):
        rng = np.random.default_rng(7)
        x = rng.uniform(-8, 8, 100_000).astype(np.float32)
        y, z = (rng.uniform(-1, 1, 100_000).astype(np.float32) for _ in range(2))
        sine = runtime.det_sin(x).astype(float) - np.sin(x.astype(float))
        angle = runtime.det_atan2(y, z).astype(float) - np.arctan2(y.astype(float), z.astype(float))
        self.assertLess(np.abs(sine).max(), 1.5e-6)
        self.assertLess(np.abs(angle).max(), 3e-6)
        # The ordering of the polynomial is part of the rules: a wrong coefficient is far larger.
        self.assertEqual(runtime.det_sin(np.float32(0)), 0)
        self.assertEqual(runtime.det_atan2(np.float32(0), np.float32(1)), 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--processor", type=Path, required=True)
    options, rest = parser.parse_known_args()
    PROCESSOR = options.processor
    unittest.main(argv=[sys.argv[0], *rest])
