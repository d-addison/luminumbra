"""World-space pose readback from small, self-contained GLBs."""

import contextlib
import copy
import io
import json
import math
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pose_samples
from fixtures.make_fixtures import GlbBuilder, skinned_morph_document, write_glb
from validate_glb import GlbError


def fixture(times=(0, 1), translations=(0, 0, 0, 2, 0, 0)):
    builder = GlbBuilder()
    # Interleave one unrelated float before each position and reorder the draw.
    rows = [91, 0, 0, 0, 92, 1, 0, 0, 93, 0, 3, -2]
    position = builder.accessor("f", rows, "VEC3", 5126, count=3)
    builder.accessors[position].update(byteOffset=4, min=[0, 0, -2], max=[1, 3, 0])
    builder.views[0]["byteStride"] = 16
    indices = builder.accessor("H", [2, 0, 1], "SCALAR", 5123, count=3)
    timeline = builder.accessor("f", times, "SCALAR", 5126, count=len(times))
    builder.accessors[timeline].update(min=[min(times)], max=[max(times)])
    keys = builder.accessor("f", translations, "VEC3", 5126, count=len(translations) // 3)
    return {
        "asset": {"version": "2.0"},
        "buffers": [{}],
        "bufferViews": builder.views,
        "accessors": builder.accessors,
        "scene": 0,
        "scenes": [{"nodes": [1]}],
        "nodes": [
            {"mesh": 0, "translation": [10, 0, 0]},
            {"translation": [1, 0, 0], "children": [0]},
        ],
        "meshes": [{"primitives": [{"attributes": {"POSITION": position}, "indices": indices}]}],
        "animations": [{
            "name": "move",
            "samplers": [{"input": timeline, "output": keys, "interpolation": "LINEAR"}],
            "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
        }],
    }, bytes(builder.binary)


def extend(document, binary):
    builder = GlbBuilder()
    builder.binary.extend(binary)
    builder.views = document["bufferViews"]
    builder.accessors = document["accessors"]
    return builder


def skinned_fixture():
    """Seven joints follow the root. The last turns around a pivot at y = 1."""
    doc, binary = skinned_morph_document()
    builder = extend(doc, binary)
    doc["nodes"][0]["children"].extend(range(3, 9))
    doc["nodes"].extend({} for _ in range(6))
    doc["nodes"][1]["rotation"] = [0, 0, 1, 0]
    doc["nodes"][2]["translation"] = [100, 0, 0]
    identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    inverse = identity * 8
    inverse[-3] = -1
    doc["skins"][0].update(
        joints=[0, 3, 4, 5, 6, 7, 8, 1],
        inverseBindMatrices=builder.accessor("f", inverse, "MAT4", 5126, count=8),
    )
    attrs = doc["meshes"][0]["primitives"][0]["attributes"]
    for i, weights in enumerate(([25, 10, 10, 10], [10, 10, 10, 170])):
        joints = list(range(4 * i, 4 * i + 4))
        attrs[f"JOINTS_{i}"] = builder.accessor("H", joints * 3, "VEC4", 5123, count=3)
        attrs[f"WEIGHTS_{i}"] = builder.accessor(
            "B", weights * 3, "VEC4", 5121, count=3, normalized=True
        )
    return doc, bytes(builder.binary)


class PoseSamplesTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / "rigid.glb"
        self.doc, self.binary = fixture()

    def sample(self, times=(0.5,), vertices=(0,), clip="move", **options):
        write_glb(self.path, self.doc, self.binary)
        return pose_samples.sample_pose(self.path, clip, times, vertices, **options)

    def test_halfway_in_world_space_and_source_indices(self):
        result = self.sample([1, 0.5, 0, 0.5], [2, 0, 2])
        self.assertEqual(result["schema"], "luminumbra.pose_samples.v1")
        self.assertEqual(result["up_axis"], "Y")
        for key in ("animation", "node", "mesh", "primitive", "position_accessor"):
            self.assertEqual(result[key], 0)
        frames = result["samples"]
        self.assertEqual([frame["time_s"] for frame in frames], [1, 0.5, 0, 0.5])
        self.assertEqual(frames[1]["points"], [
            {"vertex": 2, "world_m": [2, 3, -2]},
            {"vertex": 0, "world_m": [2, 0, 0]},
            {"vertex": 2, "world_m": [2, 3, -2]},
        ])
        self.assertEqual(frames[1], frames[3])
        self.assertEqual(frames[0]["points"][1]["world_m"], [3, 0, 0])
        self.assertEqual(frames[2]["points"][1]["world_m"], [1, 0, 0])

    def test_nonuniform_seconds_and_default_linear_hold_end_values(self):
        self.doc, self.binary = fixture((1, 2, 6), (0, 1, 3, 0, 5, 3, 0, -3, 7))
        del self.doc["animations"][0]["samplers"][0]["interpolation"]
        frames = self.sample([0, 1.5, 2, 3, 8])["samples"]
        self.assertEqual([frame["points"][0]["world_m"] for frame in frames], [
            [1, 1, 3], [1, 3, 3], [1, 5, 3], [1, 3, 4], [1, -3, 7],
        ])

    def test_fixed_parent_rotates_child_motion_and_scaled_vertex(self):
        self.doc["nodes"][1]["rotation"] = [0, 0, 1, 0]
        self.doc["nodes"][0]["scale"] = [2, 1, 1]
        frame = self.sample(vertices=[1])["samples"][0]
        self.assertEqual(frame["points"], [{"vertex": 1, "world_m": [-2, 0, 0]}])

    def test_choose_instance_primitive_and_clip(self):
        self.doc["nodes"].append({"mesh": 0, "translation": [0, 0, 4]})
        self.doc["nodes"][0]["children"] = [2]
        primitives = self.doc["meshes"][0]["primitives"]
        self.doc["accessors"][3].update(min=[0, 0, 0], max=[2, 0, 0])
        primitives.insert(0, {"attributes": {"POSITION": 3}, "mode": 1})
        other = copy.deepcopy(self.doc["animations"][0])
        other["name"] = "other"
        other["samplers"][0]["interpolation"] = "STEP"
        self.doc["animations"].insert(0, other)
        with self.assertRaisesRegex(GlbError, "select one mesh instance"):
            self.sample()
        result = self.sample(node=2, primitive=1, vertices=[1])
        self.assertEqual((result["node"], result["primitive"], result["animation"]), (2, 1, 1))
        self.assertEqual(result["samples"][0]["points"][0]["world_m"], [3, 0, 4])

    def test_shortest_arc_parent_rotation_and_step_scale(self):
        builder = extend(self.doc, self.binary)
        # Negative of the +120 degree endpoint. At a quarter of the interval
        # spherical interpolation turns by exactly +30 degrees.
        rotation = builder.accessor("f", [0, 0, 0, 1, 0, 0, -math.sqrt(3) / 2, -0.5],
                                    "VEC4", 5126, count=2)
        scale = builder.accessor("f", [2, 1, 1, 3, 1, 1], "VEC3", 5126, count=2)
        self.binary = bytes(builder.binary)
        animation = self.doc["animations"][0]
        animation["samplers"].extend([
            {"input": 2, "output": rotation},
            {"input": 2, "output": scale, "interpolation": "STEP"},
        ])
        animation["channels"].extend([
            {"sampler": 1, "target": {"node": 1, "path": "rotation"}},
            {"sampler": 2, "target": {"node": 1, "path": "scale"}},
        ])
        frames = self.sample([0.25, 1], [1])["samples"]
        for frame, expected in zip(frames, ([1 + 1.5 * math.sqrt(3), 1.5, 0],
                                            [-3.5, 4.5 * math.sqrt(3), 0]), strict=True):
            for actual, value in zip(frame["points"][0]["world_m"], expected, strict=True):
                self.assertAlmostEqual(actual, value, places=6)

    def test_cubic_tangents_in_seconds_and_normalized_rotation(self):
        self.doc, self.binary = fixture((0, 2), (
            0, 0, 0,  0, 0, 0,  4, 0, 0,
            2, 0, 0,  2, 0, 0,  0, 0, 0,
        ))
        builder = extend(self.doc, self.binary)
        zero = [0] * 4
        keys = zero + [0, 0, 0, 1] + zero + zero + [0, 0, 1, 0] + zero
        rotation = builder.accessor("f", keys, "VEC4", 5126, count=6)
        scale = builder.accessor("f", [2, 1, 1, 4, 1, 1], "VEC3", 5126, count=2)
        self.binary = bytes(builder.binary)
        animation = self.doc["animations"][0]
        animation["samplers"][0]["interpolation"] = "CUBICSPLINE"
        animation["samplers"].extend([
            {"input": 2, "output": rotation, "interpolation": "CUBICSPLINE"},
            {"input": 2, "output": scale},
        ])
        animation["channels"].extend([
            {"sampler": 1, "target": {"node": 0, "path": "rotation"}},
            {"sampler": 2, "target": {"node": 0, "path": "scale"}},
        ])
        middle, end = self.sample([1, 3], [1])["samples"]
        x, y, z = middle["points"][0]["world_m"]
        self.assertAlmostEqual(x, 2.5)
        self.assertAlmostEqual(y, 3)
        self.assertEqual(z, 0)
        self.assertEqual(end["points"][0]["world_m"], [-1, 0, 0])

    def test_morph_then_eight_influences_with_inverse_bind(self):
        self.doc, self.binary = skinned_fixture()
        for backend in (pose_samples.np, None):
            with self.subTest(backend=backend), patch.object(pose_samples, "np", backend):
                frame = self.sample([0.5], [1, 0, 1], "Bite")["samples"][0]
                a, b, duplicate = frame["points"]
                self.assertEqual(a, duplicate)
                # Local x is 1.125. Two thirds of the weight turn it to -1.125,
                # and move y to 2 before the common half-metre root translation.
                self.assertAlmostEqual(a["world_m"][0], -0.375)
                self.assertAlmostEqual(a["world_m"][1], 0.5 + 4 / 3)
                self.assertAlmostEqual(a["world_m"][2], -0.25)
                self.assertAlmostEqual(b["world_m"][0], -0.125 / 3)

    def test_independent_clips_node_and_mesh_defaults_and_identity_bind(self):
        self.doc, self.binary = skinned_morph_document()
        del self.doc["skins"][0]["inverseBindMatrices"]
        second = copy.deepcopy(self.doc["animations"][0])
        second["name"] = "rest"
        second["channels"].pop()
        self.doc["animations"].append(second)
        write_glb(self.path, self.doc, self.binary)
        sampler = pose_samples.PoseSampler(self.path)
        animated = sampler.sample("Bite", [1])
        self.assertEqual(animated["samples"][0]["points"][0]["world_m"], [0.25, 1, 0])
        rest = sampler.sample(1, [1])
        self.assertEqual(rest["samples"][0]["points"][0]["world_m"], [0.0625, 1, -0.375])
        self.assertEqual(sampler.sample("Bite", [1]), animated)
        del self.doc["nodes"][2]["weights"]
        self.doc["meshes"][0]["weights"] = [0.5, 1]
        frame = self.sample(clip="rest")["samples"][0]
        self.assertEqual(frame["points"][0]["world_m"], [0.125, 0.5, -0.5])

    def test_cubic_morph_vectors_and_sparse_delta(self):
        self.doc, self.binary = skinned_morph_document()
        builder = extend(self.doc, self.binary)
        indices = builder.accessor("B", [1], "SCALAR", 5121, count=1)
        values = builder.accessor("f", [2, 0, 0], "VEC3", 5126, count=1)
        targets = self.doc["meshes"][0]["primitives"][0]["targets"]
        delta = builder.accessors[targets[0]["POSITION"]]
        del delta["bufferView"]
        delta.update(min=[0, 0, 0], max=[2, 0, 0])
        delta["sparse"] = {
            "count": 1,
            "indices": {"bufferView": indices, "componentType": 5121},
            "values": {"bufferView": values},
        }
        keys = [0, 0,  0, 1,  2, 0,   0, 2,  1, 0,  0, 0]
        weights = builder.accessor("f", keys, "SCALAR", 5126, count=12)
        self.doc["animations"][0]["samplers"][1].update(
            output=weights, interpolation="CUBICSPLINE"
        )
        self.binary = bytes(builder.binary)
        points = self.sample([0.5], [1, 0], "Bite")["samples"][0]["points"]
        self.assertEqual(points[0]["world_m"], [2.5, 0.5, -0.125])
        self.assertEqual(points[1]["world_m"], [0, 0.5, -0.125])

    def test_invalid_path_interpolation_and_cubic_count(self):
        animation = self.doc["animations"][0]
        animation["channels"].append({"sampler": 0, "target": {"node": 1, "path": "pointer"}})
        with self.assertRaisesRegex(GlbError, r"channels\[1\].target.*pointer"):
            self.sample()
        animation["channels"].pop()
        animation["samplers"][0]["interpolation"] = "unknown"
        with self.assertRaisesRegex(GlbError, r"samplers\[0\].interpolation.*unknown"):
            self.sample()
        animation["samplers"][0]["interpolation"] = "CUBICSPLINE"
        with self.assertRaisesRegex(GlbError, "output.*expected 6 keys"):
            self.sample()

    def test_reject_missing_or_ambiguous_binding(self):
        with self.assertRaisesRegex(GlbError, "clip.*nonempty"):
            self.sample(clip="")
        with self.assertRaisesRegex(GlbError, "absent.*found 0"):
            self.sample(clip="absent")
        animation = self.doc["animations"][0]
        self.doc["animations"].append(copy.deepcopy(animation))
        with self.assertRaisesRegex(GlbError, "move.*found 2"):
            self.sample()
        self.doc["animations"].pop()
        animation["channels"].append(copy.deepcopy(animation["channels"][0]))
        with self.assertRaisesRegex(GlbError, r"channels\[1\].*duplicate translation"):
            self.sample()

    def test_reject_invalid_channel_references_and_value_types(self):
        animation = self.doc["animations"][0]
        channel = animation["channels"][0]
        sampler = animation["samplers"][0]
        for row, key, value, reason in (
            (channel, "sampler", -1, r"channels\[0\].sampler.*index"),
            (channel["target"], "node", True, r"target.node.*index"),
            (sampler, "input", 99, r"samplers\[0\].input.*index"),
            (sampler, "output", 2, r"samplers\[0\].output.*VEC3"),
            (self.doc["accessors"][2], "componentType", 5123, r"input.*float SCALAR"),
        ):
            original = row[key]
            row[key] = value
            with self.subTest(key=key, value=value), self.assertRaisesRegex(GlbError, reason):
                self.sample()
            row[key] = original

    def test_reject_invalid_keys_and_accessor_data(self):
        for times in ((-1, 0), (1, 1), (2, 1)):
            with self.subTest(times=times):
                self.doc, self.binary = fixture(times)
                with self.assertRaisesRegex(GlbError, r"samplers\[0\].input.*increasing"):
                    self.sample()
        self.doc, self.binary = fixture(translations=(0, 1, 0))
        with self.assertRaisesRegex(GlbError, "output.*expected 2 keys, got 1"):
            self.sample()
        self.doc, self.binary = fixture(translations=(0, 0, 0, 2, math.nan, 0))
        with self.assertRaisesRegex(GlbError, r"output.*accessors\[3\].*finite"):
            self.sample()
        self.doc, self.binary = fixture()
        self.doc["bufferViews"][0]["byteStride"] = 8
        with self.assertRaisesRegex(GlbError, r"POSITION.*accessors\[0\].*stride"):
            self.sample()

    def test_reject_invalid_requests(self):
        for vertices in ([], None, [-1], [3], [False], [1.5]):
            with self.subTest(vertices=vertices), self.assertRaisesRegex(GlbError, "vertex_ids"):
                self.sample(vertices=vertices)
        for times in ([], 1, [-1], [True], [math.nan], [math.inf]):
            with self.subTest(times=times), self.assertRaisesRegex(GlbError, "times_s"):
                self.sample(times=times)
        with self.assertRaisesRegex(GlbError, r"nodes\[1\].*mesh"):
            self.sample(node=1)
        with self.assertRaisesRegex(GlbError, r"meshes\[0\].primitives.*index"):
            self.sample(primitive=-1)

    def test_invalid_skin_morph_and_cyclic_hierarchy(self):
        self.doc["nodes"][0]["skin"] = 0
        with self.assertRaisesRegex(GlbError, r"nodes\[0\].*skin"):
            self.sample()
        del self.doc["nodes"][0]["skin"]
        primitive = self.doc["meshes"][0]["primitives"][0]
        primitive["targets"] = [{"POSITION": 3}]
        with self.assertRaisesRegex(GlbError, r"targets\[0\].POSITION.*expected 3 rows"):
            self.sample()
        del primitive["targets"]
        self.doc["nodes"][0]["children"] = [1]
        with self.assertRaisesRegex(GlbError, "nodes.*hierarchy"):
            self.sample()

    def test_invalid_influences_and_inverse_bind_count(self):
        self.doc, self.binary = skinned_fixture()
        attributes = self.doc["meshes"][0]["primitives"][0]["attributes"]
        skin = self.doc["skins"][0]
        skin["skeleton"] = 1
        with self.assertRaisesRegex(GlbError, "skeleton.*contain all joints"):
            self.sample(clip="Bite")
        skin["skeleton"] = 0
        inverse = self.doc["accessors"][skin["inverseBindMatrices"]]
        inverse["count"] = 7
        with self.assertRaisesRegex(GlbError, "inverseBindMatrices.*8 joints"):
            self.sample(clip="Bite")
        inverse["count"] = 8
        skin["joints"].pop()
        with self.assertRaisesRegex(GlbError, "JOINTS.*vertex 0"):
            self.sample(clip="Bite")
        del attributes["WEIGHTS_1"]
        with self.assertRaisesRegex(GlbError, "JOINTS_1 and WEIGHTS_1"):
            self.sample(clip="Bite")

    def test_reject_zero_rotation_and_weight_sum(self):
        animation = self.doc["animations"][0]
        builder = extend(self.doc, self.binary)
        rotation = builder.accessor("f", [0, 0, 0, 1] + [0] * 4, "VEC4", 5126, count=2)
        animation["channels"][0]["target"]["path"] = "rotation"
        animation["samplers"][0]["output"] = rotation
        self.binary = bytes(builder.binary)
        with self.assertRaisesRegex(GlbError, "output.*zero rotation"):
            self.sample()
        self.doc, self.binary = skinned_morph_document()
        builder = extend(self.doc, self.binary)
        attrs = self.doc["meshes"][0]["primitives"][0]["attributes"]
        attrs["WEIGHTS_0"] = builder.accessor("f", [0] * 12, "VEC4", 5126, count=3)
        self.binary = bytes(builder.binary)
        with self.assertRaisesRegex(GlbError, "WEIGHTS.*positive sum"):
            self.sample(clip="Bite")

    def test_choose_gpu_instance_and_reject_matrix_animation(self):
        child = self.doc["nodes"][0]
        child["extensions"] = {"EXT_mesh_gpu_instancing": {"attributes": {"TRANSLATION": 3}}}
        with self.assertRaisesRegex(GlbError, r"nodes\[0\].*EXT_mesh_gpu_instancing"):
            self.sample()
        selected = self.sample(instance=1)
        self.assertEqual(selected["samples"][0]["points"][0]["world_m"], [4, 0, 0])
        del child["extensions"]
        del child["translation"]
        child["matrix"] = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
        with self.assertRaisesRegex(GlbError, r"channels\[0\].*nodes\[0\].matrix"):
            self.sample()

    def test_cli_emits_json_from_the_same_bytes(self):
        write_glb(self.path, self.doc, self.binary)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            pose_samples.main([str(self.path), "--clip", "move", "--times", "0.5",
                               "--node", "0", "--vertices", "0"])
        self.assertEqual(json.loads(output.getvalue()),
                         pose_samples.sample_pose(self.path.read_bytes(), "move", [0.5], [0]))

    def test_cli_samples_multiple_clips_in_request_order(self):
        other = copy.deepcopy(self.doc["animations"][0])
        other["name"] = "hold"
        other["samplers"][0]["interpolation"] = "STEP"
        self.doc["animations"].append(other)
        write_glb(self.path, self.doc, self.binary)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            pose_samples.main([str(self.path), "--clip", "hold", "move", "--times", "0.5",
                               "--vertices", "0"])
        records = json.loads(output.getvalue())
        self.assertEqual([r["clip"] for r in records], ["hold", "move"])
        self.assertEqual([r["samples"][0]["points"][0]["world_m"] for r in records],
                         [[1, 0, 0], [2, 0, 0]])


if __name__ == "__main__":
    unittest.main()
