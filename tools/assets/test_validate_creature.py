#!/usr/bin/env python3
"""The creature delivery gate admits a planted gait and refuses each way of breaking it (#2257)."""

from __future__ import annotations

import base64
import json
import math
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_creature as gate  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
FEET = {"foot_fl": (0.2, 0.3, 0.0), "foot_fr": (-0.2, 0.3, 0.5),
        "foot_bl": (0.2, -0.3, 0.75), "foot_br": (-0.2, -0.3, 0.25)}
DUTY, SPEED, LIFT = 0.6, 1.0, 0.2
PNG = ("data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNg"
       "YPgPAAEDAQAIicLsAAAAAElFTkSuQmCC")


def foot_pose(phase):
    """Foot offset at a cycle phase that starts with touchdown: planted, then swung forward."""
    half = SPEED * DUTY / 2
    if phase <= DUTY:
        return (half - SPEED * phase, 0.0)
    u = (phase - DUTY) / (1 - DUTY)
    return (-half + 2 * half * u, LIFT * (1 - abs(2 * u - 1)))


def document(extra_joints=0, triangles=None, weight=1.0, stance_height=0.0, idle_slide=0.0):
    blob = bytearray()
    views, accessors = [], []

    def add(rows, kind, component="f"):
        width = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}[kind]
        flat = [v for row in rows for v in (row if width > 1 else [row])]
        while len(blob) % 4:
            blob.append(0)
        data = struct.pack(f"<{len(flat)}{component}", *flat)
        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data)})
        blob.extend(data)
        accessor = {"bufferView": len(views) - 1, "count": len(rows), "type": kind,
                    "componentType": {"f": 5126, "H": 5123}[component]}
        if component == "f" and kind != "MAT4":
            columns = list(zip(*rows)) if width > 1 else [rows]
            accessor["min"] = [min(c) for c in columns]
            accessor["max"] = [max(c) for c in columns]
        accessors.append(accessor)
        return len(accessors) - 1

    # joint 0 is the body at 0.5 m; each foot hangs from it, resting on y = 0.
    nodes = [{"name": "body", "translation": [0, 0.5, 0], "children": []}]
    world = [(0.0, 0.5, 0.0)]
    for name, (x, z, _) in FEET.items():
        nodes[0]["children"].append(len(nodes))
        nodes.append({"name": name, "translation": [x, -0.45, z]})
        world.append((x, 0.05, z))
    parent = 0
    for i in range(extra_joints):
        nodes[parent].setdefault("children", []).append(len(nodes))
        parent = len(nodes)
        nodes.append({"name": f"tail{i}"})
        world.append(world[0] if i == 0 else world[-1])
    joints = list(range(len(nodes)))
    inverse = [[1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -x, -y, -z, 1] for x, y, z in world]

    positions, joint_rows, weights, indices = [], [], [], []
    corners = [(x, y, z) for x in (-0.05, 0.05) for y in (-0.05, 0.05) for z in (-0.05, 0.05)]
    faces = [(0, 1, 3, 2), (4, 6, 7, 5), (0, 4, 5, 1), (2, 3, 7, 6), (0, 2, 6, 4), (1, 5, 7, 3)]
    for joint in range(5):
        base = len(positions)
        for corner in corners:
            positions.append([world[joint][k] + corner[k] for k in range(3)])
            joint_rows.append([joint, 0, 0, 0])
            weights.append([weight, 0, 0, 0])
        for a, b, c, d in faces:
            indices += [base + a, base + b, base + c, base + a, base + c, base + d]
    attributes = {
        "POSITION": add(positions, "VEC3"),
        "NORMAL": add([[0, 1, 0]] * len(positions), "VEC3"),
        "TEXCOORD_0": add([[0, 0]] * len(positions), "VEC2"),
        "JOINTS_0": add(joint_rows, "VEC4", "H"),
        "WEIGHTS_0": add(weights, "VEC4"),
    }
    skin = {"joints": joints, "inverseBindMatrices": add(inverse, "MAT4")}
    meshes, scene = [], [0]
    for level in range(4):
        count = (triangles or {}).get(level, len(indices) // 3)
        rows = (indices * (count * 3 // len(indices) + 1))[:count * 3]
        meshes.append({"extras": {"body_lod": level}, "primitives": [
            {"attributes": attributes, "indices": add(rows, "SCALAR", "H"), "material": 0}]})
        scene.append(len(nodes))
        nodes.append({"name": f"lod{level}", "mesh": level, "skin": 0})

    animations = []
    for clip in ("idle", "walk"):
        channels, samplers = [], []
        for node, (name, (x, z, offset)) in enumerate(FEET.items(), start=1):
            if clip == "idle":
                times, values = [0.0, 1.0], [[x, -0.45, z]] * 2
                if idle_slide:  # out and back, so the clip still loops
                    times, values = [0.0, 0.5, 1.0], [values[0], [x, -0.45, z + idle_slide], values[0]]
            else:
                breaks = [(offset + p) % 1.0 for p in (0.0, DUTY, (1 + DUTY) / 2)]
                times = sorted({0.0, 1.0, *(round(b, 4) for b in breaks)})
                values = []
                for t in times:
                    forward, up = foot_pose((t - offset) % 1.0)
                    values.append([x, -0.45 + up + stance_height, z + forward])
            samplers.append({"input": add(times, "SCALAR"), "output": add(values, "VEC3")})
            channels.append({"sampler": len(samplers) - 1,
                             "target": {"node": node, "path": "translation"}})
        animations.append({"name": clip, "channels": channels, "samplers": samplers})

    return {
        "asset": {"version": "2.0", "extras": {"body_role": "creature"}},
        "scene": 0, "scenes": [{"nodes": scene}], "nodes": nodes, "meshes": meshes,
        "skins": [skin], "animations": animations,
        "images": [{"uri": PNG}], "textures": [{"source": 0}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture": {"index": 0}},
                       "normalTexture": {"index": 0}}],
        "accessors": accessors, "bufferViews": views,
        "buffers": [{"byteLength": len(blob), "uri": "data:application/octet-stream;base64,"
                     + base64.b64encode(bytes(blob)).decode()}],
    }


def gait():
    return {"schema": gate.GAIT_SCHEMA, "species": {"testling": {
        "source": "synthetic fixture", "profile": "ground", "speed_mps": SPEED,
        "speed_range_mps": [0.8, 1.2], "cadence_hz": [0.9, 1.1], "duty_factor": [0.55, 0.65],
        "height_m": [0.4, 0.7], "contact_sound": "creature_grovestrider_footstep",
        "feet": {name: {"stance": [[offset, round((offset + DUTY) % 1.0, 4)]], "events": [offset]}
                 for name, (_, _, offset) in FEET.items()}}}}


class CreatureGateTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.folder = self.root / gate.MODELS / "testling"
        self.folder.mkdir(parents=True)

    def deliver(self, model=None, spec=None, table=None, approve=True):
        source = self.folder / "testling.gltf"
        source.write_text(json.dumps(model or document()), encoding="utf-8")
        gait_path = self.folder / "testling.gait.json"
        gait_path.write_text(json.dumps(spec or gait()), encoding="utf-8")
        if approve:
            (self.folder / "testling.motion_review.json").write_text(json.dumps({
                "schema": gate.REVIEW_SCHEMA, "reviewer": "producer", "verdict": "approved",
                "source_sha256": gate.digest(source), "gait_sha256": gate.digest(gait_path)}),
                encoding="utf-8")
        return gate.check_delivery(self.folder, table)

    def refused(self, errors, *rules):
        for rule in rules:
            self.assertTrue(any(line.startswith(rule + ":") for line in errors),
                            f"expected {rule} in {errors}")

    def species(self, **changes):
        spec = gait()
        spec["species"]["testling"].update(changes)
        return spec

    def test_planted_gait_is_admitted(self):
        self.assertEqual(self.deliver(), [])

    def test_sliding_feet(self):
        self.refused(self.deliver(spec=self.species(speed_mps=1.1)), "gait.sliding")

    def test_stance_drift_limit_is_two_centimetres(self):
        # A 0.6 s stance: 3 cm/s too fast drifts 1.8 cm, 4 cm/s drifts 2.4 cm.
        self.assertEqual(self.deliver(spec=self.species(speed_mps=1.03)), [])
        self.refused(self.deliver(spec=self.species(speed_mps=1.04)), "gait.sliding")

    def test_stance_height_limit_is_two_centimetres(self):
        for height in (0.018, -0.018):
            with self.subTest(height=height):
                self.assertEqual(self.deliver(model=document(stance_height=height)), [])
        self.refused(self.deliver(model=document(stance_height=0.022)), "gait.height")
        self.refused(self.deliver(model=document(stance_height=-0.022)),
                     "gait.height", "gait.penetration")

    def test_feet_stay_planted_through_idle(self):
        self.assertEqual(self.deliver(model=document(idle_slide=0.018)), [])
        errors = self.deliver(model=document(idle_slide=0.022))
        self.refused(errors, "gait.sliding")
        self.assertTrue(all("'idle'" in line for line in errors), errors)

    def test_missing_gait_source(self):
        self.refused(self.deliver(spec=self.species(source="")), "gait.source")

    def test_bad_weight(self):
        self.refused(self.deliver(model=document(weight=0.999)), "skin.weights_normalized")

    def test_129_joints_counting_ancestors(self):
        self.refused(self.deliver(model=document(extra_joints=124)), "skin.joint_limit")

    def test_triangle_limits(self):
        limits = {0: 35000, 1: 21000, 2: 12250, 3: 5600}
        self.assertEqual(self.deliver(model=document(triangles=limits)), [])
        for level, rule in ((0, "skin.lod.triangles"), (1, "skin.lod.triangles"),
                            (2, "skin.lod.triangles"), (3, "skin.lod.chain")):
            with self.subTest(level=level):
                over = {**limits, level: limits[level] + 1}
                self.refused(self.deliver(model=document(triangles=over)), rule)

    def test_importer_and_runtime_share_the_creature_limits(self):
        runtime = (ROOT / "src/luminumbra_common/animation/SkinLod.h").read_text(encoding="utf-8")

        def read(pattern):
            found = re.findall(pattern, runtime)
            self.assertEqual(len(found), 1, f"SkinLod.h must state one {pattern}")
            return found[0]

        roles = re.findall(r'"(\w+)"', read(r"kSkinRoles = [^{]*\{([^}]*)\}"))
        self.assertEqual(tuple(roles), gate.validate_glb.BODY_ROLES)
        caps = read(r"kSkinRoles\.begin\(\) < (\d+) \? (\d+) : (\d+);")
        targets = read(r"target = role < (\d+) \? (\d+) : (\d+);")
        percent = [int(value) for value in read(r"percent = [^{]*\{([^}]*)\}").split(",")]
        self.assertIn("const uint32_t cap = SkinTriangleCap(kSkinRoles[role]);", runtime)

        def importer(role, counts):
            nodes = [{"mesh": level} for level in range(len(counts))]
            checker = gate.validate_glb.Validator(Path("limits.glb"), {"nodes": nodes}, b"")
            checker.body_role = role
            checker.body_levels = {level: level for level in range(len(counts))}
            checker._body_counts = dict(enumerate(counts))
            checker._check_body_chain()
            return checker.findings

        for index, role in enumerate(roles):
            cap = int(caps[1] if index < int(caps[0]) else caps[2])
            target = int(targets[1] if index < int(targets[0]) else targets[2])
            full = [cap * value // 100 for value in percent]
            # Four levels end at the target; a heavier fourth level needs a fifth.
            for chain in ([*full[:3], target], [*full, target]):
                with self.subTest(role=role, chain=chain):
                    self.assertEqual(importer(role, chain), [])
                    for level in range(len(chain)):
                        over = [count + (at == level) for at, count in enumerate(chain)]
                        self.assertTrue(importer(role, over), f"LOD{level} accepts {over[level]}")

    def test_missing_lod_material_and_clip(self):
        model = document()
        del model["meshes"][3]["extras"]["body_lod"]
        self.refused(self.deliver(model=model), "skin.lod.level")
        model = document()
        del model["materials"][0]["normalTexture"]
        self.refused(self.deliver(model=model), "material.normal")
        model = document()
        model["animations"].pop(0)
        self.refused(self.deliver(model=model), "clip.missing")

    def test_cadence_duty_height_and_speed_bounds(self):
        self.refused(self.deliver(spec=self.species(cadence_hz=[1.5, 2.0])), "gait.cadence")
        self.refused(self.deliver(spec=self.species(duty_factor=[0.3, 0.4])), "gait.duty")
        self.refused(self.deliver(spec=self.species(height_m=[1.0, 2.0])), "scale.height")
        self.refused(self.deliver(spec=self.species(speed_range_mps=[2, 3])), "gait.speed")

    def test_declared_duty_must_match_the_motion(self):
        spec = self.species(duty_factor=[0.1, 0.65])
        for foot in spec["species"]["testling"]["feet"].values():
            start = foot["stance"][0][0]
            foot["stance"] = [[start, round((start + 0.3) % 1.0, 4)]]
        self.refused(self.deliver(spec=spec), "gait.duty")

    def test_one_contact_event_per_step(self):
        for events in ([], [0.0, 0.0], [0.3]):
            with self.subTest(events=events):
                spec = gait()
                spec["species"]["testling"]["feet"]["foot_fl"]["events"] = events
                self.refused(self.deliver(spec=spec), "gait.events")

    def test_clip_must_loop(self):
        model = document()
        model["animations"][0]["channels"][0]["target"]["path"] = "scale"
        accessor = model["accessors"][model["animations"][0]["samplers"][0]["output"]]
        view = model["bufferViews"][accessor["bufferView"]]
        blob = bytearray(base64.b64decode(model["buffers"][0]["uri"].split(",")[1]))
        blob[view["byteOffset"]:view["byteOffset"] + 24] = struct.pack("<6f", 1, 1, 1, 2, 2, 2)
        accessor["min"], accessor["max"] = [1, 1, 1], [2, 2, 2]
        model["buffers"][0]["uri"] = ("data:application/octet-stream;base64,"
                                      + base64.b64encode(bytes(blob)).decode())
        self.refused(self.deliver(model=model), "clip.loop")

    def test_flight_profile_needs_no_feet(self):
        spec = self.species(profile="flight", beats_per_cycle=1)
        del spec["species"]["testling"]["feet"]
        self.assertEqual(self.deliver(spec=spec), [])
        spec["species"]["testling"]["beats_per_cycle"] = 4
        self.refused(self.deliver(spec=spec), "gait.cadence")

    def test_motion_review_is_required_and_bound_to_the_files(self):
        self.refused(self.deliver(approve=False), "review.missing")
        self.assertEqual(self.deliver(), [])
        self.refused(self.deliver(spec=self.species(height_m=[0.3, 0.8]), approve=False),
                     "review.stale")

    def test_species_table_proportions_are_measured(self):
        row = {"model": "testling", "scale": [1, 1, 1], "gait_speed": SPEED}
        self.assertEqual(self.deliver(table={"species": {"testling": row}}), [])
        stretched = dict(row, scale=[1, 1, 1.5])
        self.refused(self.deliver(table={"species": {"testling": stretched}}), "gait.sliding")
        unknown = dict(row, joints={"wing": {"scale": [2, 2, 2]}})
        self.refused(self.deliver(table={"species": {"testling": unknown}}), "skeleton.joint")
        self.refused(self.deliver(table={"species": {"testling": row, "other": row}}),
                     "gait.species")

    def test_repository_gate_and_pinned_placeholder(self):
        self.assertEqual(gate.check_repository(ROOT), [])
        stand_in = self.root / gate.MODELS / "grovestrider"
        stand_in.mkdir()
        source = stand_in / "grovestrider.gltf"
        original = ROOT / gate.MODELS / "grovestrider" / "grovestrider.gltf"
        shutil.copy(original, source)
        self.deliver()
        # The tree being checked supplies its own sound banks.
        self.refused([line.split(": ", 1)[1] for line in gate.check_repository(self.root)],
                     "contact.unhandled")
        shutil.copytree(ROOT / gate.BANKS, self.root / gate.BANKS)
        self.assertEqual(gate.check_repository(self.root), [])
        source.write_bytes(original.read_bytes().replace(b"leg_fl", b"leg_xx"))
        self.assertTrue(any(line.startswith("grovestrider: ")
                            for line in gate.check_repository(self.root)))
        table = self.root / gate.TABLE
        table.parent.mkdir(parents=True)
        shutil.copy(original, source)
        table.write_text(json.dumps({"models": {"elsewhere": {
            "mesh": "data/models/other.lmesh"}}, "species": {}}), encoding="utf-8")
        self.refused([line.split(": ", 1)[-1] if line.startswith("elsewhere") else line
                      for line in gate.check_repository(self.root)], "table.path")


    def test_contact_event_nothing_handles(self):
        self.refused(self.deliver(spec=self.species(contact_sound=None)), "contact.unhandled")
        self.refused(self.deliver(spec=self.species(contact_sound="no_such_event")),
                     "contact.unhandled")

    def test_surface_response_handles_contacts(self):
        self.assertEqual(self.deliver(spec=self.species(contact_sound="surface")), [])

    def test_placeholder_is_announced(self):
        run = subprocess.run(
            [sys.executable, "-I", "-B", gate.__file__, "--repository", str(ROOT)],
            capture_output=True, text=True, encoding="utf-8", check=True)
        self.assertIn("PLACEHOLDER: data/models/creatures/grovestrider", run.stdout)

    def test_linear_rotation_is_slerp(self):
        half = math.sqrt(0.5)
        sampled = gate.slerp([0, 0, 0, 1], [0, 0, half, half], 0.25)
        self.assertAlmostEqual(sampled[2], math.sin(math.radians(11.25)), places=9)

    def test_committed_pose_reference_is_current(self):
        committed = json.loads((ROOT / "test/fixtures/creatures/grovestrider_pose.json")
                               .read_text(encoding="utf-8"))
        fresh = gate.pose_reference(
            ROOT / gate.MODELS / "grovestrider" / "grovestrider.gltf")
        self.assertEqual(committed["joints"], fresh["joints"])
        self.assertEqual(committed["clips"].keys(), fresh["clips"].keys())
        for name, samples in fresh["clips"].items():
            for old, new in zip(committed["clips"][name], samples, strict=True):
                for a, b in zip(old["palette"], new["palette"], strict=True):
                    for x, y in zip(a, b, strict=True):
                        self.assertAlmostEqual(x, y, delta=2e-6)


if __name__ == "__main__":
    unittest.main()
