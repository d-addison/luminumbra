#!/usr/bin/env python3
"""Tests of character_look_check.py on a small generated figure.

The figure is a stick of boxes with a coat, a cape and a crest. As generated it passes every
check. Each `fault` below is one of the mistakes the checks exist for and must be caught by the
check made for it, and by no other.
"""

from __future__ import annotations

import contextlib
import io
import json
import math
import struct
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import character_look_check as tool  # noqa: E402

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
    add("cape", sheet(cape), ("cape_back", 1))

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
    if fault == "cape jumps":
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


def write_figure(folder, fault=""):
    """figure.glb and figure.parts.json"""
    blob, views, accessors = bytearray(), [], []

    def store(values, kind, shape):
        data = np.asarray(values).astype(kind)
        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": data.nbytes})
        blob.extend(data.tobytes() + b"\0" * (-data.nbytes % 4))
        code = {"<f4": 5126, "<u2": 5123, "<u4": 5125}[kind]
        count = data.size // tool.WIDTH[shape]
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
        },
        "indices": store(np.concatenate(triangles), "<u4", "SCALAR"),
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
        "meshes": [{"primitives": [primitive]}],
        "animations": animations,
        "accessors": accessors,
        "bufferViews": views,
        "buffers": [{"byteLength": len(blob)}],
    }
    text = json.dumps(document).encode()
    text += b" " * (-len(text) % 4)
    size = 12 + 8 + len(text) + 8 + len(blob)
    data = struct.pack("<4sIIII", b"glTF", 2, size, len(text), 0x4E4F534A) + text
    glb, sidecar = Path(folder) / "figure.glb", Path(folder) / "figure.parts.json"
    glb.write_bytes(data + struct.pack("<II", len(blob), 0x004E4942) + blob)
    sidecar.write_text(json.dumps({"schema": tool.PARTS_SCHEMA, "vertices": start, "parts": parts}))
    return glb, sidecar


class CharacterLookCheck(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.checks = self.folder / "checks.json"
        self.write_checks(CHECKS)

    def write_checks(self, checks, schema=tool.LOOKS_SCHEMA):
        self.checks.write_text(json.dumps({"schema": schema, "checks": checks}))

    def run_tool(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = tool.main([str(a) for a in args])
        return code, out.getvalue() + err.getvalue()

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

    def test_a_file_that_cannot_be_judged_is_an_error_and_not_a_pass(self):
        glb, parts = write_figure(self.folder)
        args = (glb, "--parts", parts, "--checks", self.checks)
        for checks, message in (
            ([CHECKS[0] | {"clip": "fly"}], "no 'fly' clip"),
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
        sidecar = json.loads(parts.read_text())
        sidecar["vertices"] += 1
        parts.write_text(json.dumps(sidecar))
        code, text = self.run_tool(*args)
        self.assertEqual(code, 2, text)
        self.assertIn("another export", text)
        glb.write_bytes(b"not a model")
        self.assertEqual(self.run_tool(glb)[0], 2)

    def test_the_shipped_limits_can_be_read(self):
        files = sorted((HERE / "character_looks").glob("*.json"))
        self.assertTrue(files)
        for path in files:
            with self.subTest(path.name):
                recipe = HERE / "character_kits" / path.name
                self.assertTrue(recipe.is_file(), "limits belong to a character with a recipe")
                for check in tool.read_looks(path):
                    self.assertIn(check["kind"], tool.Looks.KINDS)
                    self.assertTrue(check["name"])


if __name__ == "__main__":
    unittest.main()
