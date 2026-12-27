#!/usr/bin/env python3
"""Tests of character_look_check.py on a small generated figure.

The figure is a stick of boxes with a coat, a cape and a crest. As generated it passes every
check. Each `fault` below is one of the mistakes the checks exist for and must be caught by the
check made for it, and by no other.
"""

from __future__ import annotations

import contextlib
import inspect
import io
import json
import math
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

os.environ["OPENBLAS_NUM_THREADS"] = "1"
import numpy as np  # noqa: E402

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


class CharacterLookCheck(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.checks = self.folder / "checks.json"
        self.write_checks(CHECKS)

    def write_checks(self, checks, schema=tool.LOOKS_SCHEMA):
        self.checks.write_text(
            json.dumps({"schema": schema, "checks": checks}), encoding="utf-8"
        )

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

    def test_lod_zero_is_checked_even_when_a_coarser_mesh_comes_first(self):
        def coarse_first(doc, store):
            doc["meshes"][0]["extras"] = {"body_lod": 0}
            triangle = {
                "attributes": {
                    "POSITION": store(np.eye(3), "<f4", "VEC3"),
                    "JOINTS_0": store(np.zeros((3, 4)), "<u2", "VEC4"),
                    "WEIGHTS_0": store([[1, 0, 0, 0]] * 3, "<f4", "VEC4"),
                },
                "indices": store([0, 1, 2], "<u2", "SCALAR"),
            }
            doc["meshes"].append({"extras": {"body_lod": 1}, "primitives": [triangle]})
            doc["nodes"].insert(-1, {"name": "coarse", "mesh": 1, "skin": 0})

        glb, _ = write_figure(self.folder, "cape jumps", coarse_first)
        code, text = self.run_tool(glb)
        self.assertEqual(code, 1, text)
        self.assertIn("FAIL walk cape", text)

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
        matrices, _ = tool.Figure(glb).sample("walk", 4)
        rotation = matrices[1, NAMES.index("cape_back"), :3, :3]
        c = math.cos(math.pi / 6)
        np.testing.assert_allclose(rotation, [[1, 0, 0], [0, c, 0.5], [0, -0.5, c]], atol=1e-6)

    def test_a_morph_can_make_the_cloth_jump_without_moving_any_joint(self):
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
        figure = tool.Figure(glb)
        _, defaults = figure.sample("walk", 1)
        self.assertAlmostEqual(defaults[0, 0], 128 / 255)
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

        def cubic(doc, _):
            doc["animations"][0]["samplers"][0]["interpolation"] = "CUBICSPLINE"

        for fault, edit, message in (
            ("", no_cloth, "no coat or cape"),
            ("", cubic, "unsupported CUBICSPLINE"),
            ("unweighted cape", None, "no vertices"),
            ("", lambda d, _: d.pop("animations"), "no clips"),
            ("", lambda d, _: d["animations"][0]["channels"].clear(), "no duration"),
            ("", lambda d, _: d["animations"][1].update(name="idle"), "duplicate clip"),
            ("", lambda d, _: d["meshes"][0].update(extras={"body_lod": 1}), "LOD0"),
            ("", lambda d, _: d["nodes"].append(d["nodes"][-1]), "LOD0"),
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

        # outline (completely occluded): collapse crest inside the opaque head box.
        def bury_crest(doc, store):
            sidecar = json.loads(parts.read_text(encoding="utf-8"))
            start, count = next((s, c) for name, s, c in sidecar["parts"] if name == "crest")
            prim = doc["meshes"][0]["primitives"][0]
            pos = tool.Figure(glb).points.copy()
            pos[start : start + count] = [0.0, 1.56, 0.0]
            prim["attributes"]["POSITION"] = store(pos, "<f4", "VEC3")

        buried_glb, buried_parts = write_figure(self.folder, edit=bury_crest)
        self.write_checks([CHECKS[4]])
        code, text = self.run_tool(buried_glb, "--parts", buried_parts, "--checks", self.checks)
        self.assertEqual(code, 2, text)
        self.assertIn("no outline to measure", text)

        # outline (too narrow to span an angular bin): one sub-pixel crest sliver outside head.
        def pinpoint_crest(doc, store):
            sidecar = json.loads(parts.read_text(encoding="utf-8"))
            start, count = next((s, c) for name, s, c in sidecar["parts"] if name == "crest")
            prim = doc["meshes"][0]["primitives"][0]
            pos = tool.Figure(glb).points.copy()
            pos[start : start + count] = [0.0, 1.56, 0.09]
            pos[start + 1] = [0.0, 1.5602, 0.09]
            pos[start + 2] = [0.0, 1.56, 0.0902]
            prim["attributes"]["POSITION"] = store(pos, "<f4", "VEC3")

        sliver_glb, sliver_parts = write_figure(self.folder, edit=pinpoint_crest)
        self.write_checks([CHECKS[4]])
        code, text = self.run_tool(sliver_glb, "--parts", sliver_parts, "--checks", self.checks)
        self.assertEqual(code, 2, text)
        self.assertIn("no outline to measure", text)

        # folds: a part with only one isolated triangle has no shared edges to measure.
        def isolated_triangle(doc, store):
            prim = doc["meshes"][0]["primitives"][0]
            fig = tool.Figure(glb)
            n = len(fig.points)
            extra_pos = np.array([[0.0, 1.5, 0.3], [0.05, 1.5, 0.3], [0.0, 1.55, 0.3]], float)
            extra_jnt = np.tile([NAMES.index("chest"), 0, 0, 0], (3, 1))
            extra_wgt = np.tile([1.0, 0.0, 0.0, 0.0], (3, 1))
            prim["attributes"]["POSITION"] = store(
                np.vstack([fig.points, extra_pos]), "<f4", "VEC3"
            )
            prim["attributes"]["JOINTS_0"] = store(
                np.vstack([fig.skin_joints, extra_jnt]), "<u2", "VEC4"
            )
            prim["attributes"]["WEIGHTS_0"] = store(
                np.vstack([fig.skin_weights, extra_wgt]), "<f4", "VEC4"
            )
            prim["indices"] = store(
                np.vstack([fig.triangles, [[n, n + 1, n + 2]]]).ravel(), "<u4", "SCALAR"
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

    def test_skeleton_limit_includes_shared_ancestors_once(self):
        def ancestor(doc, _):
            doc["nodes"].append({"children": [NAMES.index("hips")]})

        glb, _ = write_figure(self.folder, edit=ancestor)
        with mock.patch.object(tool, "MAX_JOINTS", len(NAMES) + 1):
            tool.Figure(glb).sample("idle", 1)
        with mock.patch.object(tool, "MAX_JOINTS", len(NAMES)):
            with self.assertRaisesRegex(tool.CheckError, "ancestors.*transform limit"):
                tool.Figure(glb)

    def test_repeated_morph_accessors_count_against_the_target_limit(self):
        def repeated(doc, _):
            prim = doc["meshes"][0]["primitives"][0]
            prim["targets"] = [{"POSITION": prim["attributes"]["POSITION"]}] * 2

        glb, _ = write_figure(self.folder, edit=repeated)
        self.assertEqual(len(tool.Figure(glb).deltas), 2)
        with mock.patch.object(tool, "MAX_MORPHS", 1):
            with self.assertRaisesRegex(tool.CheckError, "at most 1 morph"):
                tool.Figure(glb)

    def test_geometry_budget_counts_each_expansion_of_shared_data(self):
        glb, _ = write_figure(self.folder)
        figure = tool.Figure(glb)
        fields = (
            figure.inverse, figure.points, figure.skin_joints, figure.skin_weights, figure.triangles
        )
        # Room for the whole primitive and exactly one extra VEC3 per vertex.
        limit = 8 * sum(field.size for field in fields) + figure.points.nbytes

        def duplicate(doc, _):
            primitives = doc["meshes"][0]["primitives"]
            primitives.append(primitives[0])

        def morphs(doc, _):
            prim = doc["meshes"][0]["primitives"][0]
            prim["targets"] = [{"POSITION": prim["attributes"]["POSITION"]}, {}]

        for edit in (duplicate, morphs):
            with self.subTest(edit=edit.__name__):
                glb, _ = write_figure(self.folder, edit=edit)
                tool.Figure(glb)
                with mock.patch.object(tool, "MAX_ARRAY_BYTES", limit):
                    with self.assertRaisesRegex(tool.CheckError, "array budget"):
                        tool.Figure(glb)

        glb, _ = write_figure(self.folder, edit=duplicate)
        for field, count in (
            ("MAX_VERTICES", len(figure.points)),
            ("MAX_INDICES", figure.triangles.size),
        ):
            with self.subTest(field=field), mock.patch.object(tool, field, count):
                with self.assertRaisesRegex(tool.CheckError, "LOD0 geometry limit"):
                    tool.Figure(glb)

    def test_batched_measurements_keep_depth_order_crossings_and_peak_frame(self):
        points = np.array([[1, 1], [3, 1], [1, 3]] * 3)
        triangles = np.arange(9).reshape(3, 3)
        depth = np.repeat([1.0, 1.0, 0.0], 3)
        sheet = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0], [0.2, 0.2, -1], [0.2, 0.2, 1]])
        edges = np.array([[3, 4], [0, 1], [4, 3]])
        with mock.patch.object(tool, "MAX_BATCH_SAMPLES", 2):
            self.assertEqual(tool.drawn(points, depth, triangles, 5)[1, 1], 1)
            self.assertEqual(tool.crossings(sheet, edges, np.array([[0, 1, 2]])), 2)

        glb, _ = write_figure(self.folder, "coat corner jumps")
        figure = tool.Figure(glb)
        expected = tool.cloth_movement(figure)
        self.assertTrue(any(not row["ok"] and row["frame"] > 0 for row in expected))
        with mock.patch.object(tool, "MAX_BATCH_SAMPLES", 100 * RATE), mock.patch.object(
            figure, "skinned", wraps=figure.skinned
        ) as skinned:
            self.assertEqual(tool.cloth_movement(figure), expected)
            self.assertEqual(max(len(call.args[2]) for call in skinned.call_args_list), 100)

    def test_pose_cache_counts_distinct_poses_before_sampling(self):
        glb, parts = write_figure(self.folder)
        figure = tool.Figure(glb)
        looks = tool.Looks(figure, tool.read_json(parts, "parts"))
        # One pose plus its temporary matrices fits. Two cached poses alone do not.
        limit = figure.geometry.used + 2 * figure.points.nbytes - 1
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
        figure = tool.Figure(glb)
        limit = figure.geometry.used + len(NAMES) * 16 * 8 * 2
        with mock.patch.object(tool, "MAX_ARRAY_BYTES", limit):
            with self.assertRaisesRegex(tool.CheckError, "matrices.*array budget"):
                figure.sample("idle", 2)

    def test_out_of_range_json_numbers_are_cli_errors(self):
        huge = 10**400
        for value, message in ((huge, "JSON numbers must be finite"), (1e100, "finite numbers")):
            with self.subTest(translation=value):
                glb, _ = write_figure(
                    self.folder, edit=lambda d, _: d["nodes"][0].update(translation=[value, 0, 0])
                )
                code, text = self.run_tool(glb)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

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
        bad_version = raw_glb[:4] + struct.pack("<I", 1) + raw_glb[8:]
        bad_length = raw_glb[:8] + struct.pack("<I", len(raw_glb) + 4) + raw_glb[12:]
        bad_chunk0 = raw_glb[:16] + struct.pack("<I", 0x004E4942) + raw_glb[20:]
        json_len = struct.unpack_from("<I", raw_glb, 12)[0]
        no_bin = raw_glb[:8] + struct.pack("<I", 20 + json_len) + raw_glb[12 : 20 + json_len]
        bad_bin_type = (
            raw_glb[: 20 + json_len + 4]
            + struct.pack("<I", 0x12345678)
            + raw_glb[20 + json_len + 8 :]
        )
        for label, payload, message in (
            ("version", bad_version, "unsupported GLB version"),
            ("header length", bad_length, "GLB header length"),
            ("chunk 0 type", bad_chunk0, "JSON chunk"),
            ("missing BIN", no_bin, "BIN chunk"),
            ("bad BIN type", bad_bin_type, "BIN chunk"),
        ):
            with self.subTest(label):
                bad_path = self.folder / "bad.glb"
                bad_path.write_bytes(payload)
                code, text = self.run_tool(bad_path)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

        # Node cycles, multiple parents, null JSON entries, huge clip durations, bad accessors.
        def cycle(doc, _):
            # hips (0) <-> chest (1)
            doc["nodes"][1].setdefault("children", []).append(0)

        def multi_parent(doc, _):
            doc["nodes"][0]["children"].append(NAMES.index("shin_l"))

        def huge_duration(doc, store):
            walk = doc["animations"][1]
            walk["samplers"][0]["input"] = store([0.0, 1e7], "<f4", "SCALAR")
            walk["samplers"][0]["output"] = store(turned(np.array([0.0, 10.0])), "<f4", "VEC4")

        def negative_stride(doc, _):
            doc["bufferViews"][0]["byteStride"] = -4

        def cross_view_read(doc, _):
            doc["bufferViews"][0]["byteLength"] = 4

        def negative_view(doc, _):
            doc["accessors"][0]["bufferView"] = -1

        def negative_offset(doc, _):
            doc["accessors"][0]["byteOffset"] = -4

        def signed_joints(doc, store):
            prim = doc["meshes"][0]["primitives"][0]
            count = doc["accessors"][prim["attributes"]["POSITION"]]["count"]
            data = np.full((count, 4), -1, dtype="<i2")
            prim["attributes"]["JOINTS_0"] = store(data, "<u2", "VEC4")
            doc["accessors"][prim["attributes"]["JOINTS_0"]]["componentType"] = 5122

        def oob_joint(doc, store):
            prim = doc["meshes"][0]["primitives"][0]
            count = doc["accessors"][prim["attributes"]["POSITION"]]["count"]
            data = np.full((count, 4), len(NAMES), dtype="<u2")
            prim["attributes"]["JOINTS_0"] = store(data, "<u2", "VEC4")

        def signed_indices(doc, _):
            prim = doc["meshes"][0]["primitives"][0]
            doc["accessors"][prim["indices"]]["componentType"] = 5122

        def oob_index(doc, store):
            prim = doc["meshes"][0]["primitives"][0]
            count = doc["accessors"][prim["attributes"]["POSITION"]]["count"]
            prim["indices"] = store([0, 1, count], "<u4", "SCALAR")

        for label, edit, message in (
            ("node cycle", cycle, "hierarchy cycle"),
            ("multiple parents", multi_parent, "more than one parent"),
            ("null animation", lambda d, _: d["animations"].append(None), "list of JSON objects"),
            (
                "body_role with null mesh extras",
                lambda d, _: (
                    d["asset"].update(extras={"body_role": "player"}),
                    d["meshes"][0].update(extras=None),
                ),
                "LOD0",
            ),
            ("huge clip duration", huge_duration, "frame limit"),
            ("negative byteStride", negative_stride, "byteStride"),
            ("cross-view accessor read", cross_view_read, "exceeds its bufferView"),
            ("negative bufferView", negative_view, "invalid bufferView index"),
            ("negative byteOffset", negative_offset, "invalid byte offsets"),
            ("signed JOINTS_0", signed_joints, "unsupported componentType"),
            ("out-of-range JOINTS_0", oob_joint, "outside the skin"),
            ("signed indices", signed_indices, "unsupported componentType"),
            ("out-of-range indices", oob_index, "vertex range"),
        ):
            with self.subTest(label):
                bad_glb, _ = write_figure(self.folder, edit=edit)
                code, text = self.run_tool(bad_glb)
                self.assertEqual(code, 2, text)
                self.assertIn(message, text)

        # Standalone GLB with null extras matches C++ SkinProfile (no AttributeError).
        null_extras_glb, _ = write_figure(
            self.folder,
            edit=lambda d, _: (d["asset"].update(extras=None), d["meshes"][0].update(extras=None)),
        )
        code, text = self.run_tool(null_extras_glb)
        self.assertEqual(code, 0, text)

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

    def test_step_rotations_bind_rotations_and_matrix_nodes_are_validated_by_name(self):
        with self.assertRaises(tool.CheckError):
            tool.rotations(np.array([[0.0, 0.0, 0.0, 0.0]]))
        np.testing.assert_array_equal(tool.unit([[0.0, 2.0, 0.0, 0.0]]), [[0, 1, 0, 0]])

        def step_key(bad_quat):
            def edit(doc, store):
                walk = doc["animations"][1]
                walk["samplers"][0] = {
                    "input": store([0.0, 1.0], "<f4", "SCALAR"),
                    "output": store([bad_quat, [0.0, 0.0, 0.0, 1.0]], "<f4", "VEC4"),
                    "interpolation": "STEP",
                }

            return edit

        def bind_rot(bad_quat):
            def edit(doc, _):
                doc["nodes"][NAMES.index("cape_back")]["rotation"] = bad_quat

            return edit

        def ancestor_matrix(matrix):
            def edit(doc, _):
                doc["nodes"].append(
                    {
                        "name": "rig_root",
                        "matrix": matrix.T.ravel().tolist(),
                        "children": [0],
                    }
                )

            return edit

        non_affine = np.eye(4)
        non_affine[3, 3] = 2.0
        singular = np.eye(4)
        singular[0, 0] = 0.0
        sheared = np.eye(4)
        sheared[0, 1] = 0.5

        for label, edit, expected in (
            ("STEP zero quaternion", step_key([0.0, 0.0, 0.0, 0.0]), ("STEP", "cape_back")),
            ("STEP non-unit quaternion", step_key([0.0, 2.0, 0.0, 0.0]), ("STEP", "cape_back")),
            ("bind zero quaternion", bind_rot([0.0, 0.0, 0.0, 0.0]), ("cape_back", "bind rotation")),
            (
                "bind non-unit quaternion",
                bind_rot([0.0, 2.0, 0.0, 0.0]),
                ("cape_back", "bind rotation"),
            ),
            ("non-affine matrix", ancestor_matrix(non_affine), ("rig_root", "non-affine")),
            ("singular matrix", ancestor_matrix(singular), ("rig_root", "singular")),
            ("sheared matrix", ancestor_matrix(sheared), ("rig_root", "sheared")),
        ):
            with self.subTest(label):
                bad_glb, _ = write_figure(self.folder, edit=edit)
                code, text = self.run_tool(bad_glb)
                self.assertEqual(code, 2, text)
                for needle in expected:
                    self.assertIn(needle, text)

        valid_step_glb, _ = write_figure(
            self.folder,
            edit=step_key(turned(np.array([45.0]))[0].tolist()),
        )
        matrices, _ = tool.Figure(valid_step_glb).sample("walk", 4)
        # Halfway to the identity key the cape must still have the full 45-degree turn.
        rot = matrices[2, NAMES.index("cape_back"), :3, :3]
        c = math.sqrt(0.5)
        np.testing.assert_allclose(rot, [[1, 0, 0], [0, c, c], [0, -c, c]], atol=1e-6)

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
            return np.diag([1, scale, scale])

        glb, _ = write_figure(self.folder, edit=rotations)
        figure = tool.Figure(glb)
        idle, _ = figure.sample("idle", 1)
        np.testing.assert_array_equal(idle[0, cape, :3, :3], copied(1.00004))
        walk, _ = figure.sample("walk", 4)
        np.testing.assert_array_equal(walk[2, cape, :3, :3], copied(1.0004))
        linear = walk[:, NAMES.index("skirt_front"), :3, :3]
        for frame in (0, 2, 3):
            np.testing.assert_array_equal(linear[frame], copied(1.0004))
        np.testing.assert_array_equal(linear[1], np.diag([1, -1, -1]))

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


if __name__ == "__main__":
    unittest.main()
