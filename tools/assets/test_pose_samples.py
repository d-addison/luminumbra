"""World-space pose readback from small, self-contained GLBs."""

import contextlib
import copy
import io
import json
import math
from pathlib import Path
import sys
import tempfile
import threading
import time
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
    doc["nodes"][1]["rotation"] = [0, 0, math.sqrt(0.5), math.sqrt(0.5)]
    doc["nodes"][2]["translation"] = [100, 0, 0]
    identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    inverse = identity * 8
    inverse[-3] = -1
    doc["skins"][0].update(
        joints=[0, 3, 4, 5, 6, 7, 8, 1],
        inverseBindMatrices=builder.accessor("f", inverse, "MAT4", 5126, count=8),
    )
    attrs = doc["meshes"][0]["primitives"][0]["attributes"]
    # The rotating joint has weight 1/3, 2/3 and 0, in different lanes.
    for i, (joints, weights) in enumerate((
        ([0, 1, 2, 3] * 3, [25, 10, 10, 10] * 3),
        ([7, 4, 5, 6, 4, 5, 6, 7, 6, 7, 4, 5],
         [85, 45, 40, 30, 10, 10, 10, 170, 100, 0, 50, 50]),
    )):
        attrs[f"JOINTS_{i}"] = builder.accessor("H", joints, "VEC4", 5123, count=3)
        attrs[f"WEIGHTS_{i}"] = builder.accessor(
            "B", weights, "VEC4", 5121, count=3, normalized=True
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

    def test_cubic_rotation_interpolates_raw_keys_before_normalizing(self):
        builder = extend(self.doc, self.binary)
        key = [0, 0, 0, 1 + 1 / 4096]
        zero = [0] * 4
        keys = zero + key + [0, 0, 1 / 512, -8] + zero + key + zero
        output = builder.accessor("f", keys, "VEC4", 5126, count=6)
        self.binary = bytes(builder.binary)
        animation = self.doc["animations"][0]
        animation["channels"][0]["target"]["path"] = "rotation"
        animation["samplers"][0].update(output=output, interpolation="CUBICSPLINE")
        # Halfway the raw Hermite result has z = w = 1/4096. Normalizing
        # the keys first would cancel w and turn through 180 degrees.
        point, = self.sample(vertices=[1])["samples"][0]["points"]
        for actual, expected in zip(point["world_m"], [11, 1, 0], strict=True):
            self.assertAlmostEqual(actual, expected)

    def test_many_channels_share_prepared_rotation_keys_and_times(self):
        builder = extend(self.doc, self.binary)
        count = 400
        times = builder.accessor("f", range(count), "SCALAR", 5126, count=count)
        output = builder.accessor("b", [0, 0, 90, 90] * count, "VEC4", 5120,
                                  count=count, normalized=True)
        self.doc["nodes"].extend({} for _ in range(254))
        animation = self.doc["animations"][0]
        animation["samplers"] = [{"input": times, "output": output}] * 2
        animation["channels"] = [
            {"sampler": i % 2, "target": {"node": i, "path": "rotation"}}
            for i in range(256)
        ]
        write_glb(self.path, self.doc, bytes(builder.binary))
        sampler = pose_samples.PoseSampler(self.path, [1])
        tracks = pose_samples._tracks(sampler.reader, 0)
        self.assertEqual(len(tracks), 256)
        self.assertEqual(len({id(keys) for _, keys, _ in tracks.values()}), 1)
        self.assertEqual(len({id(times) for times, _, _ in tracks.values()}), 1)

    def test_zero_weight_sets_do_not_expand_influence_storage(self):
        self.doc, self.binary = skinned_morph_document()
        attrs = self.doc["meshes"][0]["primitives"][0]["attributes"]
        builder = extend(self.doc, self.binary)
        zero = builder.accessor("f", [0] * 12, "VEC4", 5126, count=3)
        for i in range(1, 101):
            attrs[f"JOINTS_{i}"] = attrs["JOINTS_0"]
            attrs[f"WEIGHTS_{i}"] = zero
        write_glb(self.path, self.doc, bytes(builder.binary))
        for backend in (pose_samples.np, None):
            with self.subTest(backend=backend), patch.object(pose_samples, "np", backend):
                sampler = pose_samples.PoseSampler(self.path, [2])
                self.assertEqual(len(sampler.skin.weights), 1)
                self.assertLessEqual(len(sampler.skin.weights[0]), 4)
                self.assertEqual(sampler.sample(0, [.5])["samples"][0]["points"][0]["world_m"],
                                 [.125, 1.5, -.25])
        # Even a zero-weight joint on an unselected vertex must be in range.
        attrs["JOINTS_1"] = builder.accessor("B", [2] + [0] * 11, "VEC4", 5121, count=3)
        self.binary = bytes(builder.binary)
        with self.assertRaisesRegex(GlbError, "JOINTS.*vertex 0"):
            self.sample(clip=0, vertices=[2])

    def test_retained_influences_share_the_decoded_limit(self):
        self.doc, self.binary = skinned_fixture()
        # The source fits, but 64 requested rows of eight joint/weight pairs
        # need 1024 extra values even before the selected positions.
        with patch.object(pose_samples, "MAX_DECODED_LANES", 800):
            self.sample(clip=0, vertices=[1])
            with self.assertRaisesRegex(GlbError, "influences.*limit"):
                self.sample(clip=0, vertices=[1] * 64)

    def test_morph_then_eight_influences_with_inverse_bind(self):
        self.doc, self.binary = skinned_fixture()
        for backend in (pose_samples.np, None):
            with self.subTest(backend=backend), patch.object(pose_samples, "np", backend):
                frame = self.sample([0.5], [1, 0, 2, 1], "Bite")["samples"][0]
                points = frame["points"]
                self.assertEqual(points[0], points[3])
                # After morphing, the last joint maps (x,y) to (1-y,1+x).
                # Blend per vertex, then add the common half-metre root motion.
                expected = [(25 / 24, 23 / 12, -0.25), (5 / 12, 7 / 8, -0.25),
                            (0.125, 1.5, -0.25)]
                for point, want in zip(points[:3], expected, strict=True):
                    for actual, value in zip(point["world_m"], want, strict=True):
                        self.assertAlmostEqual(actual, value)

    @unittest.skipIf(pose_samples.np is None, "requires NumPy")
    def test_palette_gathers_are_bounded_even_with_multiple_influence_sets(self):
        self.doc, self.binary = skinned_fixture()
        vertices = [2, 1, 0, 1, 2]
        with patch.object(pose_samples, "np", None):
            expected = self.sample(vertices=vertices, clip=0)["samples"][0]["points"]
        np = pose_samples.np
        for limit in (16, 4):
            with (
                self.subTest(limit=limit),
                patch.object(pose_samples, "MAX_BLEND_LANES", limit, create=True),
                patch.object(np, "einsum", wraps=np.einsum) as blend,
            ):
                actual = self.sample(vertices=vertices, clip=0)["samples"][0]["points"]
                gathers = [call.args[1] for call in blend.call_args_list
                           if call.args[1].shape[-1] == 16]
                self.assertTrue(gathers)
                self.assertLessEqual(max(rows.size for rows in gathers), limit * 16)
                np.testing.assert_allclose(
                    [p["world_m"] for p in actual], [p["world_m"] for p in expected]
                )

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

    def test_compressed_position_without_fallback_is_not_an_implicit_zero(self):
        encoding = "KHR_draco_mesh_compression"
        self.doc["extensionsUsed"] = self.doc["extensionsRequired"] = [encoding]
        primitive = self.doc["meshes"][0]["primitives"][0]
        primitive["extensions"] = {encoding: {"bufferView": 0, "attributes": {"POSITION": 0}}}
        position = self.doc["accessors"][0]
        del position["bufferView"], position["byteOffset"]
        with self.assertRaisesRegex(GlbError, encoding):
            self.sample(vertices=[1, 2])
        # Even if the exporter left the extension off the required list, the
        # compressed attribute still has no usable fallback.
        del self.doc["extensionsRequired"]
        with self.assertRaisesRegex(GlbError, encoding):
            self.sample(vertices=[1, 2])
        position.update(bufferView=0, byteOffset=4)
        point, = self.sample(vertices=[1])["samples"][0]["points"]
        self.assertEqual(point["world_m"], [3, 0, 0])

    def test_required_meshopt_encoding_refused_but_optional_fallback_readable(self):
        self.doc["extensionsUsed"] = ["EXT_meshopt_compression"]
        point, = self.sample(vertices=[1])["samples"][0]["points"]
        self.assertEqual(point["world_m"], [3, 0, 0])
        self.doc["extensionsRequired"] = self.doc["extensionsUsed"]
        with self.assertRaisesRegex(GlbError, "EXT_meshopt_compression"):
            self.sample()

    def test_animation_count_checked_before_expanding_output(self):
        output = self.doc["accessors"][3]
        del output["bufferView"]
        output["count"] = 2**32
        with (
            patch.object(pose_samples, "_expanded", side_effect=AssertionError("decoded output")),
            self.assertRaisesRegex(GlbError, "output.*expected 2 keys"),
        ):
            self.sample()

    def test_implicit_zero_expansion_is_bounded(self):
        position = self.doc["accessors"][0]
        del position["bufferView"], position["byteOffset"]
        with patch.object(pose_samples, "MAX_EXPANDED_ROWS", 3, create=True):
            position["count"] = 4
            with self.assertRaisesRegex(GlbError, "POSITION.*expansion limit"):
                self.sample()
            position["count"] = 3
            self.assertEqual(self.sample(vertices=[1])["samples"][0]["points"][0]["world_m"],
                             [2, 0, 0])

    def test_repeated_implicit_morph_targets_reuse_one_expansion(self):
        self.doc["accessors"].append({"componentType": 5126, "count": 3, "type": "VEC3"})
        implicit = len(self.doc["accessors"]) - 1
        primitive = self.doc["meshes"][0]["primitives"][0]
        primitive["targets"] = [{"POSITION": implicit} for _ in range(128)]
        write_glb(self.path, self.doc, self.binary)
        with (
            patch.object(pose_samples, "MAX_EXPANDED_ROWS", 3, create=True),
            patch.object(pose_samples, "_expanded", wraps=pose_samples._expanded) as expand,
        ):
            sampler = pose_samples.PoseSampler(self.path, vertex_ids=[0])
            self.assertEqual(expand.call_count, 1)
            self.assertEqual(len({id(rows) for rows in sampler.deltas.values()}), 1)
            point, = sampler.sample("move", [0.5])["samples"][0]["points"]
            self.assertEqual(point["world_m"], [2, 0, 0])

    def test_aggregate_accessor_budget_bounds_distinct_implicit_and_dense_accessors(self):
        # Two distinct implicit morph accessors individually fit in 4 rows,
        # but together require 6 > 4 rows.
        first = len(self.doc["accessors"])
        self.doc["accessors"].extend([
            {"componentType": 5126, "count": 3, "type": "VEC3"},
            {"componentType": 5126, "count": 3, "type": "VEC3"},
        ])
        primitive = self.doc["meshes"][0]["primitives"][0]
        primitive["targets"] = [{"POSITION": first}, {"POSITION": first + 1}]
        with patch.object(pose_samples, "MAX_EXPANDED_ROWS", 4, create=True):
            with self.assertRaisesRegex(GlbError, r"targets\[1\].POSITION.*expansion limit"):
                self.sample(vertices=[0])
        # Distinct dense accessors aliasing the same bufferView also share one total file budget.
        self.doc, self.binary = fixture()
        pos_copy = copy.deepcopy(self.doc["accessors"][0])
        first = len(self.doc["accessors"])
        self.doc["accessors"].extend(copy.deepcopy(pos_copy) for _ in range(4))
        self.doc["meshes"][0]["primitives"][0]["targets"] = [
            {"POSITION": first + i} for i in range(4)
        ]
        # 2 selected vertices (6 lanes) + 2 retained targets (12) + 3rd target (9 + 6) = 33 > 30.
        with patch.object(pose_samples, "MAX_DECODED_LANES", 30, create=True):
            with self.assertRaisesRegex(GlbError, r"targets\[2\].POSITION.*limit"):
                self.sample(vertices=[0, 1])

    def test_sparse_metadata_checked_before_base_decode(self):
        self.doc["accessors"][0]["sparse"] = {"count": 4}
        with (
            patch.object(pose_samples.Validator, "read_accessor",
                         side_effect=AssertionError("decoded base")),
            self.assertRaisesRegex(GlbError, r"POSITION.*sparse\.count"),
        ):
            self.sample()

    def test_all_vertices_of_sparse_positions_bounded_before_selection(self):
        builder = extend(self.doc, self.binary)
        indices = builder.accessor("B", [0], "SCALAR", 5121, count=1)
        values = builder.accessor("f", [1, 0, 0], "VEC3", 5126, count=1)
        builder.accessors[0] = {
            "componentType": 5126, "type": "VEC3", "count": 100,
            "sparse": {
                "count": 1, "indices": {"bufferView": indices, "componentType": 5121},
                "values": {"bufferView": values},
            },
        }
        write_glb(self.path, self.doc, bytes(builder.binary))
        with patch.object(pose_samples, "MAX_DECODED_LANES", 30):
            sampler = pose_samples.PoseSampler(self.path, [0, 99])
            points = sampler.sample(0, [.5])["samples"][0]["points"]
            self.assertEqual([p["world_m"] for p in points], [[3, 0, 0], [2, 0, 0]])
            with (
                patch.object(pose_samples, "_skin", side_effect=AssertionError("late check")),
                self.assertRaisesRegex(GlbError, "POSITION.*limit"),
            ):
                pose_samples.PoseSampler(self.path)

    def test_out_of_range_morph_weight_names_node_field(self):
        self.doc, self.binary = skinned_morph_document()
        self.doc["nodes"][2]["weights"] = [10**400, 0]
        with self.assertRaisesRegex(ValueError, r"nodes\[2\].weights"):
            self.sample(clip=0)

    def test_finite_morph_overflow_is_a_world_point_error(self):
        primitive = self.doc["meshes"][0]["primitives"][0]
        primitive["targets"] = [{"POSITION": 0}]
        self.doc["nodes"][0]["weights"] = [10**308]
        for backend in (pose_samples.np, None):
            with self.subTest(backend=backend), patch.object(pose_samples, "np", backend):
                with self.assertRaisesRegex(ValueError, r"nodes\[0\].*world point"):
                    self.sample(vertices=[2])

    def test_many_sparse_morphs_cost_only_their_changes(self):
        count = 70_000
        builder = extend(self.doc, self.binary)
        primitive = self.doc["meshes"][0]["primitives"][0]
        primitive["attributes"]["POSITION"] = builder.accessor(
            "f", [0] * (3 * count), "VEC3", 5126, count=count
        )
        indices = builder.accessor("I", [count - 1], "SCALAR", 5125, count=1)
        values = builder.accessor("f", [1, 0, 0], "VEC3", 5126, count=1)
        primitive["targets"] = []
        self.doc["nodes"][0]["weights"] = [1] * 60
        for _ in range(60):
            primitive["targets"].append({"POSITION": len(builder.accessors)})
            builder.accessors.append({
                "componentType": 5126, "type": "VEC3", "count": count,
                "sparse": {
                    "count": 1, "indices": {"bufferView": indices, "componentType": 5125},
                    "values": {"bufferView": values},
                },
            })
        self.binary = bytes(builder.binary)
        for backend in (pose_samples.np, None):
            with self.subTest(backend=backend), patch.object(pose_samples, "np", backend):
                points = self.sample(vertices=[count - 1, 0, count - 1])["samples"][0]["points"]
                self.assertEqual([p["world_m"] for p in points],
                                 [[62, 0, 0], [2, 0, 0], [62, 0, 0]])
        # Selecting the entire mesh still needs just the changed rows for
        # morphs. Leave room for base positions, their copy and the changes.
        with patch.object(pose_samples, "MAX_DECODED_LANES", 6 * count + 500):
            sampler = pose_samples.PoseSampler(self.path)
            (_, points), = sampler.frames(0, [.5])
            self.assertEqual(list(points[0]), [2, 0, 0])
            self.assertEqual(list(points[-1]), [62, 0, 0])

    def test_dense_morphs_release_source_rows_and_share_repeated_selections(self):
        # 100,000 vertices x 60 distinct dense morph targets = 18.3M source + 18.3M selected;
        # releasing each source accessor after selection keeps live lanes <= 18.6M < 32M.
        count = 100_000
        builder = extend(self.doc, self.binary)
        primitive = self.doc["meshes"][0]["primitives"][0]
        primitive["attributes"]["POSITION"] = builder.accessor(
            "f", [0] * (3 * count), "VEC3", 5126, count=count
        )
        delta = builder.accessor("f", [1, 0, 0] + [0] * (3 * count - 3), "VEC3", 5126, count=count)
        primitive["targets"] = []
        self.doc["nodes"][0]["weights"] = [1] * 60
        for _ in range(60):
            idx = len(builder.accessors)
            builder.accessors.append(dict(builder.accessors[delta]))
            primitive["targets"].append({"POSITION": idx})
        write_glb(self.path, self.doc, bytes(builder.binary))
        sampler = pose_samples.PoseSampler(self.path)
        self.assertEqual(sampler.reader.lanes, 61 * 3 * count)
        self.assertEqual(sampler.reader.cache, {})
        (_, points), = sampler.frames(0, [.5])
        self.assertEqual(list(points[0]), [62, 0, 0])
        self.assertEqual(list(points[-1]), [2, 0, 0])

        # Repeated dense morph accessors retain one shared selection and work with scalar path.
        primitive["targets"] = [{"POSITION": delta} for _ in range(4)]
        self.doc["nodes"][0]["weights"] = [1] * 4
        write_glb(self.path, self.doc, bytes(builder.binary))
        for backend in (pose_samples.np, None):
            with self.subTest(backend=backend), patch.object(pose_samples, "np", backend):
                shared = pose_samples.PoseSampler(self.path)
                self.assertEqual(len({id(rows) for rows in shared.deltas.values()}), 1)
                self.assertEqual(shared.reader.lanes, 2 * 3 * count)
                (_, pts), = shared.frames(0, [.5])
                self.assertEqual(list(pts[0]), [6, 0, 0])
                self.assertEqual(list(pts[-1]), [2, 0, 0])

    def test_successive_clips_release_decoded_rotation_data(self):
        builder = extend(self.doc, self.binary)
        times = builder.accessor("f", range(9), "SCALAR", 5126, count=9)
        rotation = builder.accessor("f", [0, 0, 0, 1] * 9, "VEC4", 5126, count=9)
        self.doc["animations"] = []
        for _ in range(100):
            output = len(builder.accessors)
            builder.accessors.append(dict(builder.accessors[rotation]))
            self.doc["animations"].append({
                "samplers": [{"input": times, "output": output}],
                "channels": [{"sampler": 0, "target": {"node": 0, "path": "rotation"}}],
            })
        write_glb(self.path, self.doc, bytes(builder.binary))
        # One clip fits easily, but the distinct output accessors cannot
        # accumulate over the lifetime of the sampler.
        with patch.object(pose_samples, "MAX_DECODED_LANES", 128):
            sampler = pose_samples.PoseSampler(self.path, [1])
            for i in range(100):
                point, = sampler.sample(i, [.5])["samples"][0]["points"]
                self.assertEqual(point["world_m"], [12, 0, 0])

    def test_live_iterators_share_and_release_only_their_own_accessors(self):
        builder = extend(self.doc, self.binary)
        times = builder.accessor("f", range(10), "SCALAR", 5126, count=10)
        self.doc["animations"] = []
        for x in (1, 2):
            output = builder.accessor("f", [x, 0, 0] * 10, "VEC3", 5126, count=10)
            self.doc["animations"].append({
                "samplers": [{"input": times, "output": output}],
                "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
            })
        write_glb(self.path, self.doc, bytes(builder.binary))
        with patch.object(pose_samples, "MAX_DECODED_LANES", 65):
            sampler = pose_samples.PoseSampler(self.path, [0])
            first, second = (sampler.frames(0, [0, 1]) for _ in range(2))
            next(first)
            next(second)
            first.close()
            with self.assertRaisesRegex(GlbError, "output.*limit"):
                sampler.sample(1, [0])
            self.assertEqual(next(second)[1][0][0], 2)
            second.close()
            point, = sampler.sample(1, [0])["samples"][0]["points"]
            self.assertEqual(point["world_m"], [3, 0, 0])

    def test_concurrent_iterators_serialize_cache_ownership(self):
        builder = extend(self.doc, self.binary)
        times = builder.accessor("f", range(10), "SCALAR", 5126, count=10)
        output = builder.accessor("f", [1, 0, 0] * 10, "VEC3", 5126, count=10)
        self.doc["animations"] = [{
            "samplers": [{"input": times, "output": output}],
            "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
        }]
        write_glb(self.path, self.doc, bytes(builder.binary))
        sampler = pose_samples.PoseSampler(self.path, [0])
        orig_decode = sampler.reader._decode
        decode_calls = []

        def slow_decode(accessor, where):
            decode_calls.append(where)
            time.sleep(0.02)
            return orig_decode(accessor, where)

        sampler.reader._decode = slow_decode
        barrier = threading.Barrier(2)
        overlap = threading.Barrier(2)
        results = [None, None]
        errors = []

        def worker(slot):
            try:
                barrier.wait(timeout=60)
                it = sampler.frames(0, [0, 1])
                try:
                    first = list(next(it)[1][0])
                    overlap.wait(timeout=60)
                    second = list(next(it)[1][0])
                    results[slot] = [first, second]
                finally:
                    it.close()
            except BaseException as exc:  # pragma: no cover - surfaced by assertion
                errors.append(exc)

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(2)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=10)
        self.assertEqual(errors, [])
        self.assertEqual(results, [[[2, 0, 0], [2, 0, 0]], [[2, 0, 0], [2, 0, 0]]])
        # Input and output accessors were each decoded once across both threads.
        self.assertEqual(len(decode_calls), 2)
        self.assertEqual(sampler.reader.cache, {})
        self.assertEqual(sampler.reader.lanes, 3)

        # Interleaved close across two threads leaves remaining iterator intact and leaks nothing.
        it0 = sampler.frames(0, [0, 1])
        it1 = sampler.frames(0, [0, 1])
        next(it0)
        next(it1)
        t_close = threading.Thread(target=it0.close)
        t_close.start()
        t_close.join(timeout=15)
        self.assertEqual(list(it1[0] for it1 in [next(it1)]), [1])
        it1.close()
        self.assertEqual(sampler.reader.cache, {})
        self.assertEqual(sampler.reader.lanes, 3)

    def test_reject_missing_or_ambiguous_binding(self):
        with self.assertRaisesRegex(GlbError, "clip.*nonempty"):
            self.sample(clip="")
        with self.assertRaisesRegex(GlbError, "absent.*found 0"):
            self.sample(clip="absent")
        animation = self.doc["animations"][0]
        self.doc["animations"].append(copy.deepcopy(animation))
        with self.assertRaisesRegex(GlbError, "move.*found 2"):
            self.sample()
        first = self.sample(clip=0)
        second = self.sample(clip=1)
        self.assertEqual((first["animation"], first["clip"]), (0, 0))
        self.assertEqual((second["animation"], second["clip"]), (1, 1))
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

    def test_nonunit_rotation_key_refused_even_outside_sample_time(self):
        for mode in ("STEP", "LINEAR", "CUBICSPLINE"):
            self.doc, self.binary = fixture()
            builder = extend(self.doc, self.binary)
            keys = [[0, 0, 0, 1], [0, 0, 0, 2]]
            if mode == "CUBICSPLINE":
                keys = [row for q in keys for row in ([0] * 4, q, [0] * 4)]
            flat = [value for key in keys for value in key]
            rotation = builder.accessor("f", flat, "VEC4", 5126, count=len(keys))
            self.binary = bytes(builder.binary)
            animation = self.doc["animations"][0]
            animation["channels"][0]["target"]["path"] = "rotation"
            animation["samplers"][0].update(output=rotation, interpolation=mode)
            with (self.subTest(mode=mode),
                  self.assertRaisesRegex(GlbError, "output.*unit rotation")):
                self.sample(times=[0])

    def test_inverse_bind_must_be_nonsingular_relative_to_column_lengths(self):
        for x, y, valid in ((0, 0, False), (1, 1e-14, False), (0, -1e-14, True)):
            with self.subTest(x=x, y=y):
                self.doc, self.binary = skinned_morph_document()
                builder = extend(self.doc, self.binary)
                bind = list(pose_samples.kit_geometry.IDENTITY) * 2
                bind[4:6] = [x, y]
                self.doc["skins"][0]["inverseBindMatrices"] = builder.accessor(
                    "f", bind, "MAT4", 5126, count=2
                )
                self.binary = bytes(builder.binary)
                if valid:
                    self.assertEqual(self.sample(clip=0)["samples"][0]["points"][0]["world_m"],
                                     [0.125, 0.5, -0.25])
                else:
                    with self.assertRaisesRegex(GlbError, "inverseBindMatrices.*singular"):
                        self.sample(clip=0)

    def test_joint_roots_must_agree_without_explicit_skeleton(self):
        self.doc, self.binary = skinned_morph_document()
        del self.doc["skins"][0]["skeleton"]
        self.assertEqual(self.sample(clip=0)["node"], 2)
        del self.doc["nodes"][0]["children"]
        self.doc["scenes"][0]["nodes"].append(1)
        with self.assertRaisesRegex(GlbError, "joints.*root"):
            self.sample(clip=0)

    def test_repeated_positive_joint_in_one_or_multiple_sets(self):
        for slot in (0, 1):
            self.doc, self.binary = skinned_fixture()
            builder = extend(self.doc, self.binary)
            attrs = self.doc["meshes"][0]["primitives"][0]["attributes"]
            # Only vertex zero repeats joint zero with two positive weights.
            joints = [0, 0, 2, 3] if slot == 0 else [0, 4, 5, 6]
            rest = [0, 1, 2, 3] if slot == 0 else [4, 5, 6, 7]
            attrs[f"JOINTS_{slot}"] = builder.accessor(
                "B", joints + rest * 2, "VEC4", 5121, count=3
            )
            self.binary = bytes(builder.binary)
            with self.subTest(slot=slot), self.assertRaisesRegex(GlbError, "vertex 0.*duplicate"):
                self.sample(clip=0)

    def test_skinned_gpu_instances_refused_even_with_placement_selected(self):
        self.doc, self.binary = skinned_morph_document()
        translations = self.doc["animations"][0]["samplers"][0]["output"]
        self.doc["nodes"][2]["extensions"] = {
            "EXT_mesh_gpu_instancing": {"attributes": {"TRANSLATION": translations}}
        }
        with self.assertRaisesRegex(GlbError, "EXT_mesh_gpu_instancing.*skin"):
            self.sample(clip=0, instance=1)

    def test_nonunit_instance_rotation_is_refused(self):
        builder = extend(self.doc, self.binary)
        rotation = builder.accessor("f", [0, 0, 0, 2], "VEC4", 5126, count=1)
        self.binary = bytes(builder.binary)
        self.doc["nodes"][0]["extensions"] = {
            "EXT_mesh_gpu_instancing": {"attributes": {"ROTATION": rotation}}
        }
        with self.assertRaisesRegex(GlbError, "EXT_mesh_gpu_instancing.*unit rotation"):
            self.sample()

    def test_byte_quantized_rotations_accepted_and_normalized(self):
        # Signed normalized byte quarter-turn (0, 0, 90, 90) has squared norm ~1.004402.
        # 1. Animation rotation keys
        builder = extend(self.doc, self.binary)
        anim_rot = builder.accessor(
            "b", [0, 0, 0, 127, 0, 0, 90, 90], "VEC4", 5120, count=2, normalized=True
        )
        self.binary = bytes(builder.binary)
        animation = self.doc["animations"][0]
        animation["channels"][0]["target"]["path"] = "rotation"
        animation["samplers"][0]["output"] = anim_rot
        point, = self.sample(times=[1], vertices=[1])["samples"][0]["points"]
        # Node 0 has translation [10, 0, 0], parent node 1 has [1, 0, 0];
        # vertex 1 is (1, 0, 0), rotated +90 deg around Z -> (0, 1, 0) + (11, 0, 0).
        for actual, want in zip(point["world_m"], (11.0, 1.0, 0.0), strict=True):
            self.assertAlmostEqual(actual, want, places=6)

        # 2. Rigid GPU instance rotation
        self.doc, self.binary = fixture()
        builder = extend(self.doc, self.binary)
        inst_rot = builder.accessor("b", [0, 0, 90, 90], "VEC4", 5120, count=1, normalized=True)
        bad_rot = builder.accessor("b", [0, 0, 91, 91], "VEC4", 5120, count=1, normalized=True)
        self.binary = bytes(builder.binary)
        self.doc["nodes"][0]["extensions"] = {
            "EXT_mesh_gpu_instancing": {"attributes": {"ROTATION": inst_rot}}
        }
        point, = self.sample(times=[0], vertices=[1])["samples"][0]["points"]
        # At t=0 animated translation is (0, 0, 0), parent is (1, 0, 0), rotated (1, 0, 0) -> (1, 1, 0).
        for actual, want in zip(point["world_m"], (1.0, 1.0, 0.0), strict=True):
            self.assertAlmostEqual(actual, want, places=6)

        # Out-of-quantization-band byte rotation is still rejected.
        self.doc["nodes"][0]["extensions"]["EXT_mesh_gpu_instancing"]["attributes"]["ROTATION"] = bad_rot
        with self.assertRaisesRegex(GlbError, "EXT_mesh_gpu_instancing.*unit rotation"):
            self.sample(times=[0], vertices=[1])
        # The same squared norm stored as unquantized float is still rejected.
        float_bad = builder.accessor("f", [0, 0, 90 / 127, 90 / 127], "VEC4", 5126, count=1)
        self.binary = bytes(builder.binary)
        self.doc["nodes"][0]["extensions"]["EXT_mesh_gpu_instancing"]["attributes"]["ROTATION"] = float_bad
        with self.assertRaisesRegex(GlbError, "EXT_mesh_gpu_instancing.*unit rotation"):
            self.sample(times=[0], vertices=[1])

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
