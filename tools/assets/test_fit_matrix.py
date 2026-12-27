"""Sampled clearance, contact, load support and bad input, with a small animated GLB."""

from copy import deepcopy
from fractions import Fraction
import json
import math
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import fit_matrix as fit
import pose_samples
from fixtures.make_fixtures import GlbBuilder, write_glb


def fixture():
    points = {
        "surface": [0, 0, 0], "tip": [0, 0, .004], "edge": [0, 0, .002],
        "pivot": [0, .2, 0], "center": [0, 0, 0], "fastener": [0, .03, 0],
        "seat": [0, 0, 0],
    }
    return {
        "schema": fit.SCHEMA,
        "offsets_m": {"original": [0, 0, 0]},
        "poses": {
            "up": {"clip": "lower", "time_s": 0},
            "down": {"clip": "lower", "time_s": 1},
        },
        "regions": {
            "surface": {"kind": "plane", "origin": "surface", "normal": [0, 0, 1]},
            "seat": {"kind": "box", "center": "seat", "half_m": [.1, .025, .1]},
        },
        "pairs": {
            "padding": {"probes": {"tip": 300, "edge": 100}, "region": "surface",
                        "min_mm": 0, "max_mm": 5, "min_area_mm2": 250, "contact_mm": 4},
            "fastener": {"probes": {"fastener": 0}, "region": "seat", "min_mm": .01,
                         "poses": ["down"]},
        },
        "loads": {
            "payload": {"pair": "padding", "mode": "hang", "mass_kg": 2, "max_torque_nm": .1,
                        "anchor": "pivot", "balance": "center"},
        },
        "samples": {key: {"points_m": deepcopy(points)} for key in ("up", "down")},
    }


def animated_point():
    builder = GlbBuilder()
    pos = builder.accessor("f", [0, .03, 0, 1, 1, 1], "VEC3", 5126, count=2)
    times = builder.accessor("f", [0, 1], "SCALAR", 5126, count=2)
    keys = builder.accessor("f", [0, 0, 0, 0, -.01, 0], "VEC3", 5126, count=2)
    doc = {
        "asset": {"version": "2.0"}, "buffers": [{}],
        "bufferViews": builder.views, "accessors": builder.accessors,
        "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": pos}}]}],
        "animations": [{
            "name": "lower", "samplers": [{"input": times, "output": keys}],
            "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
        }],
    }
    with tempfile.TemporaryDirectory(dir=HERE) as temp:
        path = Path(temp) / "motion.glb"
        write_glb(path, doc, bytes(builder.binary))
        return pose_samples.sample_pose(path, "lower", [1, 0], [1, 0])


def tracked():
    data = fixture()
    for row in data["samples"].values():
        del row["points_m"]["fastener"]
    data["tracks"] = [{"record": animated_point(), "vertices": {"fastener": 0}}]
    return data


def only_candidate(data):
    result = fit.fit_matrix(data)
    candidate, = result["candidates"]
    return candidate


class FitTests(unittest.TestCase):
    def test_seated_crossing_from_exported_points(self):
        data = tracked()
        data["pairs"]["fastener"].pop("poses")
        result = fit.fit_matrix(data)
        self.assertEqual(result["status"], "blocked")
        self.assertIsNone(result["best_offset_mm"])
        self.assertEqual(result["worst"]["pose"], "down")
        self.assertEqual(result["worst"]["pair"], "fastener")
        self.assertAlmostEqual(result["worst"]["min_mm"], -5, places=5)
        rows = result["candidates"][0]["measurements"]
        self.assertAlmostEqual(next(x["min_mm"] for x in rows if x["pair"] == "fastener"
                                    and x["pose"] == "up"), 5, places=5)
        step = result["largest_step"]
        self.assertEqual((step["point"], step["from"], step["to"]), ("fastener", "up", "down"))
        self.assertAlmostEqual(step["mm"], 10, places=5)
        self.assertIn("not continuous clearance", result["coverage"])

    def test_missing_seat_or_required_pose_is_unknown(self):
        data = fixture()
        del data["samples"]["down"]["points_m"]["seat"]
        result = fit.fit_matrix(data)
        self.assertEqual(result["status"], "unknown")
        self.assertEqual(result["worst"]["pair"], "fastener")
        self.assertIn("seat", result["worst"]["field"])
        self.assertIsNone(result["best"])
        del data["samples"]["down"]
        self.assertEqual(only_candidate(data)["status"], "unknown")
        self.assertIsNone(fit.fit_matrix(data)["largest_step"])

    def test_missing_track_time_never_holds_previous(self):
        data = tracked()
        data["tracks"][0]["record"]["samples"].pop(0)
        self.assertEqual(only_candidate(data)["status"], "unknown")

    def test_duplicate_positive_area_binding_to_same_tracked_vertex_rejected(self):
        data = fixture()
        record = animated_point()
        for sample in data["samples"].values():
            del sample["points_m"]["tip"]
            del sample["points_m"]["edge"]
            sample["points_m"]["surface"] = [0, .03, 0]
        data["regions"]["surface"]["normal"] = [0, 1, 0]
        data["pairs"]["padding"].update(
            probes={"tip": 60, "edge": 60}, min_mm=-15, max_mm=15,
            contact_mm=15, min_area_mm2=100,
        )
        data["tracks"] = [{"record": record, "vertices": {"tip": 0, "edge": 0}}]
        with self.assertRaisesRegex(ValueError, "duplicate.*vertex 0"):
            fit.fit_matrix(data)
        # Splitting the same tracked vertex across two tracks is also rejected.
        data["tracks"] = [
            {"record": deepcopy(record), "vertices": {"tip": 0}},
            {"record": deepcopy(record), "vertices": {"edge": 0}},
        ]
        with self.assertRaisesRegex(ValueError, "duplicate.*vertex 0"):
            fit.fit_matrix(data)
        # A one-ulp discrepancy between records is conflicting evidence,
        # even for an alias which contributes no area.
        for sample in data["tracks"][1]["record"]["samples"]:
            point = next(p for p in sample["points"] if p["vertex"] == 0)
            point["world_m"][1] = math.nextafter(point["world_m"][1], math.inf)
        for area in (60, 0):
            with self.subTest(area=area):
                data["pairs"]["padding"]["probes"]["edge"] = area
                with self.assertRaisesRegex(ValueError, "world_m.*inconsistent.*vertex 0"):
                    fit.fit_matrix(data)
        data["tracks"][1]["record"] = deepcopy(record)
        # A zero-area probe sharing the vertex does not double-count area.
        data["pairs"]["padding"].update(probes={"tip": 60, "edge": 0}, min_area_mm2=50)
        self.assertEqual(only_candidate(data)["status"], "feasible")

    def test_must_share_one_offset_across_poses(self):
        data = fixture()
        data["offsets_m"]["in"] = [0, 0, -.003]
        data["samples"]["down"]["points_m"].update(tip=[0, 0, .006], edge=[0, 0, .004])
        result = fit.fit_matrix(data)
        self.assertEqual(result["status"], "blocked")
        self.assertEqual({x["worst"]["pose"] for x in result["candidates"]}, {"up", "down"})

    def test_tightest_feasible_offset_and_tie(self):
        data = fixture()
        data["offsets_m"].update(z=[0, 0, -.002], a=[0, 0, -.002], too_far=[0, 0, -.003])
        before = deepcopy(data)
        result = fit.fit_matrix(data)
        self.assertEqual(data, before)
        self.assertEqual(result["status"], "feasible")
        self.assertEqual(result["best"], "a")
        self.assertEqual(result["best_offset_mm"], [0, 0, -2])
        by_name = {row["name"]: row for row in result["candidates"]}
        self.assertEqual(by_name["too_far"]["status"], "blocked")

    def test_offset_rotates_with_mount_and_moves_balance(self):
        data = fixture()
        data["offsets_m"] = {"local": [0, 0, -.002]}
        data["mount"] = {"origin": "surface", "x": "side", "xy": "pivot"}
        data["samples"]["up"]["points_m"]["side"] = [1, 0, 0]
        points = data["samples"]["down"]["points_m"]
        points["side"] = [-1, 0, 0]
        row = only_candidate(data)
        self.assertEqual(row["status"], "blocked")
        self.assertEqual(row["worst"]["max_mm"], 6)
        self.assertAlmostEqual(row["gravity"][1]["torque_nm"], 2 * 9.80665 * .002)
        points["side"] = [0, 1, 0]
        with self.assertRaisesRegex(ValueError, "mount.xy"):
            fit.fit_matrix(data)
        # Collinear non-axis-aligned markers must be rejected even when cross
        # product rounding is nonzero.
        for shift in ([0, 0, 0], [100, 100, 100]):
            with self.subTest(collinear_shift=shift):
                points["surface"] = list(shift)
                points["side"] = [s + d for s, d in zip(shift, (.1, .2, .3))]
                points["pivot"] = [s + d for s, d in zip(shift, (.2, .4, .6))]
                with self.assertRaisesRegex(ValueError, "mount.xy"):
                    fit.fit_matrix(data)
        points["surface"] = [0, 0, 0]
        points["pivot"] = [0, .2, 0]
        del points["side"]
        self.assertEqual(only_candidate(data)["status"], "unknown")

    def test_mount_motion_contributes_to_step(self):
        data = fixture()
        data["mount"] = {"origin": "surface", "x": "side", "xy": "pivot"}
        data["offsets_m"] = {"local": [.004, 0, 0]}
        data["samples"]["up"]["points_m"]["side"] = [.001, 0, 0]
        data["samples"]["down"]["points_m"]["side"] = [-.001, 0, 0]
        self.assertEqual(fit.fit_matrix(data)["largest_step"]["mm"], 8)

    def test_floating_and_insufficient_contact_are_distinct(self):
        data = fixture()
        p = data["samples"]["down"]["points_m"]
        p["tip"][2] = .0045
        row = only_candidate(data)["worst"]
        self.assertEqual(row["rule"], "min_area_mm2")
        self.assertEqual(row["area_mm2"], 100)
        p["tip"][2] = .009
        row = only_candidate(data)["worst"]
        self.assertEqual(row["rule"], "max_mm")
        self.assertEqual(row["max_at"], "tip")
        self.assertEqual(row["max_mm"], 9)

    def test_diagonal_box_gap_and_exact_touch(self):
        data = fixture()
        point = data["samples"]["down"]["points_m"]["fastener"]
        point[:] = [.103, .029, 0]
        row = next(x for x in only_candidate(data)["measurements"] if x["pair"] == "fastener")
        self.assertAlmostEqual(row["min_mm"], 5)
        point[:] = [.1, .025, 0]
        self.assertEqual(only_candidate(data)["status"], "blocked")

    def test_hang_depends_on_pose_mass_and_offset(self):
        data = fixture()
        center = data["samples"]["down"]["points_m"]["center"]
        center[:] = [.006, 0, 0]
        row = only_candidate(data)["worst"]
        self.assertEqual((row["pose"], row["reason"]), ("down", "excess_torque"))
        self.assertAlmostEqual(row["torque_nm"], 2 * 9.80665 * .006)
        data["offsets_m"]["shift"] = [-.003, 0, 0]
        self.assertEqual(fit.fit_matrix(data)["best"], "shift")
        del data["offsets_m"]["shift"]
        data["loads"]["payload"]["mass_kg"] = 1
        self.assertEqual(only_candidate(data)["status"], "feasible")
        center[:] = [0, .3, 0]
        self.assertEqual(only_candidate(data)["worst"]["reason"], "not_below_anchor")

    def test_all_loads_checked_and_unknown_balance_cannot_pass(self):
        data = fixture()
        data["loads"]["second"] = dict(data["loads"]["payload"], balance="extra")
        data["samples"]["up"]["points_m"]["extra"] = [0, 0, 0]
        result = fit.fit_matrix(data)
        self.assertEqual(result["status"], "unknown")
        self.assertEqual(result["worst"]["load"], "second")
        data["samples"]["down"]["points_m"]["extra"] = [.1, 0, 0]
        candidate = only_candidate(data)
        self.assertEqual(len(candidate["gravity"]), 4)
        self.assertEqual(candidate["status"], "blocked")
        self.assertEqual(candidate["worst"]["load"], "second")

    def test_pressure_must_oppose_gravity_at_actual_contact(self):
        data = fixture()
        data["loads"]["payload"].update(mode="press", max_torque_nm=.001)
        # Unequal areas (300 and 100 mm^2) at distinct tangential positions have
        # weighted centroid (0, -0.10) instead of plane origin (0, 0), giving
        # moment arm 0.30 m about pivot (0, 0.20, 0) instead of 0.20 m.
        for sample in data["samples"].values():
            sample["points_m"]["tip"] = [.04, -.16, .004]
            sample["points_m"]["edge"] = [-.12, .08, .002]
            sample["points_m"]["center"] = [0, 0, .1]
        row = only_candidate(data)
        self.assertEqual(row["status"], "feasible")
        self.assertAlmostEqual(row["gravity"][0]["reaction_n"], 2 * 9.80665 / 3)
        points = data["samples"]["down"]["points_m"]
        # Losing contact at "edge" shifts the centroid tangentially to "tip"
        # (x = +0.04 m), creating an uncanceled Y torque even though area (300) suffices.
        points["edge"][2] = .005
        self.assertEqual(only_candidate(data)["worst"]["reason"], "excess_torque")
        points["edge"][2] = .002
        points["center"][2] = -.1
        self.assertEqual(only_candidate(data)["worst"]["reason"], "no_inward_pull")
        points["center"] = [.1, 0, .1]
        self.assertEqual(only_candidate(data)["worst"]["reason"], "excess_torque")
        points["tip"][2] = points["edge"][2] = .005
        self.assertEqual(only_candidate(data)["gravity"][1]["reason"], "no_contact")

    def test_zero_moment_arm_is_not_manufactured_by_rounding(self):
        data = fixture()
        data["pairs"]["padding"]["probes"] = {"tip": 100, "edge": 400}
        data["loads"]["payload"].update(mode="press", max_torque_nm=.001)
        base = {
            "surface": [0, 0, 0], "tip": [-.08, 0, 0], "edge": [.02, 0, 0],
            "pivot": [0, 0, 0], "center": [0, 0, -.175], "fastener": [0, .03, 0],
            "seat": [0, 0, 0],
        }
        for shift in ([0, 0, 0], [0, .1, 0], [100, .1, 0]):
            shifted = {k: [a + b for a, b in zip(v, shift)] for k, v in base.items()}
            for sample in data["samples"].values():
                sample["points_m"] = deepcopy(shifted)
            with self.subTest(shift=shift):
                row = only_candidate(data)
                self.assertEqual(row["status"], "blocked")
                self.assertEqual(row["gravity"][0]["reaction_n"], 0)
                self.assertEqual(row["gravity"][0]["reason"], "no_inward_pull")
        # Same check with an upward normal so X rounding creates a tiny arm along Z.
        data["regions"]["surface"]["normal"] = [0, 1, 0]
        for center_x in (-.175, .175):
            base["center"] = [center_x, 0, 0]
            for shift in ([0, 0, 0], [100, .1, 0]):
                shifted = {k: [a + b for a, b in zip(v, shift)] for k, v in base.items()}
                for sample in data["samples"].values():
                    sample["points_m"] = deepcopy(shifted)
                with self.subTest(upward_shift=shift, center_x=center_x):
                    row = only_candidate(data)
                    self.assertEqual(row["status"], "blocked")
                    self.assertEqual(row["gravity"][0]["reaction_n"], 0)
                    self.assertEqual(row["gravity"][0]["reason"], "no_inward_pull")

    def test_translated_outward_marker_does_not_manufacture_pressure_support(self):
        data = fixture()
        del data["regions"]["surface"]["normal"]
        data["regions"]["surface"]["outward"] = "axis"
        data["pairs"]["padding"].update(
            probes={"tip": 300}, min_mm=0, max_mm=5, contact_mm=4, min_area_mm2=250
        )
        data["pairs"].pop("fastener")
        data["loads"]["payload"].update(mode="press", max_torque_nm=.001)
        points = {
            "surface": [1, 0, 0], "axis": [1.001, .001, 0],
            "tip": [1, 0, 0], "pivot": [.9, -.1, 0], "center": [1, 0, 0],
        }
        for sample in data["samples"].values():
            sample["points_m"] = deepcopy(points)
        row = only_candidate(data)
        self.assertEqual(row["status"], "blocked")
        self.assertEqual(row["gravity"][0]["reaction_n"], 0)
        self.assertEqual(row["gravity"][0]["reason"], "no_inward_pull")

    def test_mount_rotation_preserves_rounding_allowance(self):
        data = fixture()
        data["pairs"].pop("fastener")
        data["mount"] = {"origin": "m_orig", "x": "m_x", "xy": "m_xy"}
        data["offsets_m"] = {"local": [.1, .1, 0]}
        data["loads"]["payload"].update(mode="hang", max_torque_nm=0)
        points = {
            "surface": [0, 0, 0], "tip": [0, 0, .004], "edge": [0, 0, .002],
            "m_orig": [1, 0, 0], "m_x": [1.001, .001, 0], "m_xy": [1, .2, 0],
            "pivot": [0, .2, 0], "center": [0, 0, 0],
        }
        for sample in data["samples"].values():
            sample["points_m"] = deepcopy(points)
        row = only_candidate(data)
        self.assertEqual(row["status"], "feasible")
        self.assertIsNone(row["gravity"][0]["reason"])
        # A genuine 0.01 mm lateral offset still fails the zero torque limit.
        data["samples"]["down"]["points_m"]["center"][0] = 1e-5
        blocked = only_candidate(data)
        self.assertEqual(blocked["status"], "blocked")
        self.assertEqual(blocked["worst"]["reason"], "excess_torque")

    def test_load_can_hang_then_press(self):
        data = fixture()
        data["loads"]["payload"]["mode"] = "either"
        center = data["samples"]["down"]["points_m"]["center"]
        center[2] = .1
        row = only_candidate(data)
        self.assertEqual(row["status"], "feasible")
        self.assertEqual([g["mode"] for g in row["gravity"]], ["hang", "press"])
        center[2] = -.1
        self.assertEqual(only_candidate(data)["status"], "blocked")

    def test_posed_normal_changes_sign(self):
        data = fixture()
        plane = data["regions"]["surface"]
        del plane["normal"]
        plane["outward"] = "axis"
        data["samples"]["up"]["points_m"]["axis"] = [0, 0, 2]
        data["samples"]["down"]["points_m"]["axis"] = [0, 0, -2]
        self.assertEqual(only_candidate(data)["worst"]["min_mm"], -4)

    def test_no_jump_between_clips(self):
        data = fixture()
        data["poses"]["down"]["clip"] = "other"
        data["samples"]["down"]["points_m"]["fastener"][0] = 5
        self.assertIsNone(fit.fit_matrix(data)["largest_step"])

    def test_same_named_animations_cannot_combine_into_a_feasible_pose(self):
        builder = GlbBuilder()
        pos = builder.accessor("f", [0, 0, 0, 0, 0, .004], "VEC3", 5126, count=2)
        times = builder.accessor("f", [0], "SCALAR", 5126, count=1)
        still = builder.accessor("f", [0, 0, 0], "VEC3", 5126, count=1)
        shifted = builder.accessor("f", [0, 0, -.004], "VEC3", 5126, count=1)
        doc = {
            "asset": {"version": "2.0"}, "buffers": [{}],
            "bufferViews": builder.views, "accessors": builder.accessors,
            "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
            "meshes": [{"primitives": [{"attributes": {"POSITION": pos}}]}],
            "animations": [
                {"name": "shift", "samplers": [{"input": times, "output": still}],
                 "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]},
                {"name": "shift", "samplers": [{"input": times, "output": shifted}],
                 "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]},
            ],
        }
        with tempfile.TemporaryDirectory(dir=HERE) as temp:
            path = Path(temp) / "dup_clips.glb"
            write_glb(path, doc, bytes(builder.binary))
            rec0 = pose_samples.sample_pose(path, 0, [0], [0, 1])
            rec1 = pose_samples.sample_pose(path, 1, [0], [0, 1])
        self.assertEqual((rec0["animation"], rec0["clip"]), (0, 0))
        self.assertEqual((rec1["animation"], rec1["clip"]), (1, 1))

        base = {
            "schema": fit.SCHEMA,
            "offsets_m": {"original": [0, 0, 0]},
            "poses": {"p": {"clip": "shift", "time_s": 0}},
            "regions": {"surface": {"kind": "plane", "origin": "surface", "normal": [0, 0, 1]}},
            "pairs": {"padding": {"probes": {"tip": 300}, "region": "surface",
                                  "min_mm": 0, "max_mm": 1, "contact_mm": 1, "min_area_mm2": 100}},
            "loads": {"payload": {"pair": "padding", "mode": "hang", "mass_kg": 1,
                                  "max_torque_nm": .1, "anchor": "pivot", "balance": "center"}},
            "samples": {"p": {"points_m": {"pivot": [0, .2, 0], "center": [0, 0, 0]}}},
        }
        # Even if records carry the same ambiguous clip name with different animation
        # indices, fit_matrix must reject joining them onto one pose.
        forged0 = dict(rec0, clip="shift")
        forged1 = dict(rec1, clip="shift")
        bad = deepcopy(base)
        bad["tracks"] = [
            {"record": forged0, "vertices": {"surface": 0}},
            {"record": forged1, "vertices": {"tip": 1}},
        ]
        with self.assertRaisesRegex(ValueError, "animation"):
            fit.fit_matrix(bad)

        # Explicitly naming both animation index and clip name keeps them separate.
        separate = deepcopy(base)
        separate["poses"] = {
            "p0": {"clip": "shift", "animation": 0, "time_s": 0},
            "p1": {"clip": "shift", "animation": 1, "time_s": 0},
        }
        separate["samples"] = {
            "p0": {"points_m": {"pivot": [0, .2, 0], "center": [0, 0, 0]}},
            "p1": {"points_m": {"pivot": [0, .2, 0], "center": [0, 0, 0]}},
        }
        separate["tracks"] = [
            {"record": forged0, "vertices": {"surface": 0, "tip": 1}},
            {"record": forged1, "vertices": {"surface": 0, "tip": 1}},
        ]
        result = fit.fit_matrix(separate)
        self.assertEqual(result["status"], "blocked")
        self.assertIsNone(result["largest_step"])
        self.assertTrue(all(abs(row["min_mm"] - 4) < 1e-6
                            for row in result["candidates"][0]["measurements"]))

        # Numeric clip indices from pose_samples also stay distinct when joined.
        numeric = deepcopy(separate)
        numeric["poses"] = {
            "p0": {"clip": 0, "time_s": 0},
            "p1": {"clip": 1, "time_s": 0},
        }
        numeric["tracks"] = [
            {"record": rec0, "vertices": {"surface": 0, "tip": 1}},
            {"record": rec1, "vertices": {"surface": 0, "tip": 1}},
        ]
        self.assertEqual(fit.fit_matrix(numeric)["status"], "blocked")
        # A numeric clip index that disagrees with its animation index is rejected.
        mismatched = deepcopy(numeric)
        mismatched["tracks"][0]["record"] = dict(rec0, animation=1)
        with self.assertRaisesRegex(ValueError, "animation"):
            fit.fit_matrix(mismatched)

    def test_recorded_regions_are_not_extrapolated(self):
        data = fixture()
        data["regions"]["surface"] = {"kind": "recorded"}
        del data["pairs"]["padding"]["probes"]
        for sample in data["samples"].values():
            sample["measurements"] = {"padding": {"min_mm": 0, "max_mm": 4, "area_mm2": 400}}
        data["offsets_m"]["shift"] = [0, 0, -.001]
        result = fit.fit_matrix(data)
        self.assertEqual(result["best"], "original")
        self.assertEqual(result["candidates"][1]["status"], "unknown")
        data["samples"]["up"]["measurements"]["padding"].update(min_mm=-8, min_at="corner")
        result = fit.fit_matrix(data)
        self.assertEqual(result["status"], "unknown")
        self.assertEqual(result["candidates"][0]["worst"]["min_at"], "corner")
        data["samples"]["up"]["measurements"]["padding"]["area_mm2"] = math.inf
        with self.assertRaisesRegex(ValueError, "area_mm2"):
            fit.fit_matrix(data)

    def test_recorded_bearing_rejects_positive_area_outside_contact_band(self):
        data = fixture()
        data["regions"]["surface"] = {"kind": "recorded", "origin": "surface", "normal": [0, 0, 1]}
        del data["pairs"]["padding"]["probes"]
        data["pairs"]["padding"].update(contact_mm=1, max_mm=5, min_area_mm2=100)
        data["loads"]["payload"].update(mode="press", max_torque_nm=.001)
        for sample in data["samples"].values():
            sample["points_m"]["center"] = [0, 0, .1]
            sample["measurements"] = {"padding": {"min_mm": 4, "max_mm": 4, "area_mm2": 200}}
        with self.assertRaisesRegex(ValueError, "area_mm2.*contact"):
            fit.fit_matrix(data)
        for sample in data["samples"].values():
            sample["measurements"]["padding"] = {"min_mm": -4, "max_mm": -2, "area_mm2": 200}
        with self.assertRaisesRegex(ValueError, "area_mm2.*contact"):
            fit.fit_matrix(data)
        # Zero area outside the contact band is valid input and blocks both bearing and press.
        for sample in data["samples"].values():
            sample["measurements"]["padding"] = {"min_mm": 4, "max_mm": 4, "area_mm2": 0}
        row = only_candidate(data)
        self.assertEqual(row["status"], "blocked")
        self.assertEqual(row["gravity"][0]["reason"], "no_contact")

    def test_inclusive_contact_and_torque_limits_tolerate_world_position_roundoff(self):
        data = fixture()
        data["pairs"]["padding"].update(
            probes={"tip": 300}, min_mm=0, max_mm=1, contact_mm=1, min_area_mm2=250
        )
        base = {
            "surface": [0, 0, 0], "tip": [0, 0, .001], "pivot": [0, .2, 0],
            "center": [0, 0, .1], "fastener": [0, .03, 0], "seat": [0, 0, 0],
        }
        data["loads"]["payload"].update(mode="press", max_torque_nm=0)
        for shift in ([0, 0, 0], [0, 0, .1], [100, -50, .1], [2e6, 0, 0], [0, 0, 2e6]):
            shifted = {k: [a + b for a, b in zip(v, shift)] for k, v in base.items()}
            for sample in data["samples"].values():
                sample["points_m"] = deepcopy(shifted)
            with self.subTest(shift=shift):
                row = only_candidate(data)
                self.assertEqual(row["status"], "feasible")
                padding = next(m for m in row["measurements"] if m["pair"] == "padding")
                self.assertEqual(padding["area_mm2"], 300)
                self.assertEqual(padding["violations"], [])
                self.assertIsNone(row["gravity"][0]["reason"])
                # A genuine 0.001 mm violation past 1 mm still blocks.
                for sample in data["samples"].values():
                    sample["points_m"]["tip"][2] = shift[2] + .001001
                row = only_candidate(data)
                self.assertEqual(row["status"], "blocked")
                padding = next(m for m in row["measurements"] if m["pair"] == "padding")
                self.assertEqual(padding["area_mm2"], 0)
                self.assertIn("max_mm", padding["violations"])

    def test_translation_does_not_hide_box_or_hang_violation(self):
        data = fixture()
        data["pairs"]["fastener"]["min_mm"] = 5.001
        limit = data["loads"]["payload"]["max_torque_nm"]
        for sample in data["samples"].values():
            for point in sample["points_m"].values():
                point[0] += 2e6
            sample["points_m"]["center"][2] = limit / (2 * 9.80665) + .000001
        row = only_candidate(data)
        fastener = next(m for m in row["measurements"] if m["pair"] == "fastener")
        self.assertIn("min_mm", fastener["violations"])
        self.assertEqual(row["gravity"][0]["reason"], "excess_torque")

    def test_one_probe_tolerance_never_conceals_another_probe_violation(self):
        far_x = float(2**34)
        data = fixture()
        data["regions"]["box"] = {"kind": "box", "center": "box_c", "half_m": [.1, .1, .1]}
        data["pairs"] = {
            "bearing": {
                "region": "box", "probes": {"x_probe": 200, "y_probe": 0},
                "min_mm": 0, "max_mm": 1, "contact_mm": 1, "min_area_mm2": 100,
            }
        }
        data["loads"]["payload"].update(pair="bearing", mode="hang", max_torque_nm=.1)
        points = {
            "box_c": [far_x, 0, 0],
            "x_probe": [far_x + .101, 0, 0],
            "y_probe": [far_x, .101001, 0],
            "pivot": [0, .2, 0], "center": [0, 0, 0],
        }
        for sample in data["samples"].values():
            sample["points_m"] = deepcopy(points)
        row = only_candidate(data)
        self.assertEqual(row["status"], "blocked")
        self.assertEqual(row["worst"]["rule"], "max_mm")
        self.assertIn("max_mm", row["measurements"][0]["violations"])
        # Without the Y violation, the far-origin X probe within tolerance passes.
        for sample in data["samples"].values():
            sample["points_m"]["y_probe"][1] = .101
        self.assertEqual(only_candidate(data)["status"], "feasible")
        # Symmetrically, an inner-limit violation on Y cannot be masked by X's tolerance.
        data["pairs"]["bearing"]["min_mm"] = 1
        for sample in data["samples"].values():
            sample["points_m"]["y_probe"][1] = .100999
        row = only_candidate(data)
        self.assertEqual(row["status"], "blocked")
        self.assertIn("min_mm", row["measurements"][0]["violations"])

    def test_sparse_track_coverage_and_missing_aliases(self):
        builder = GlbBuilder()
        pos = builder.accessor("f", [0, .03, 0, 1, 1, 1], "VEC3", 5126, count=2)
        times = builder.accessor("f", [float(i) for i in range(50)], "SCALAR", 5126, count=50)
        keys = builder.accessor("f", [0, 0, 0] * 50, "VEC3", 5126, count=50)
        doc = {
            "asset": {"version": "2.0"}, "buffers": [{}],
            "bufferViews": builder.views, "accessors": builder.accessors,
            "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
            "meshes": [{"primitives": [{"attributes": {"POSITION": pos}}]}],
            "animations": [{
                "name": "spin", "samplers": [{"input": times, "output": keys}],
                "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
            }],
        }
        with tempfile.TemporaryDirectory(dir=HERE) as temp:
            path = Path(temp) / "sparse_track.glb"
            write_glb(path, doc, bytes(builder.binary))
            record = pose_samples.sample_pose(path, "spin", list(range(50)), [1])
        # Vertex 1 is observed in each sample; vertex 0 (with positive-area aliases) is absent.
        vertices = {f"v{i}": i for i in range(2000)}
        vertices.update({"tip": 0, "edge": 0, "fastener": 1})
        data = {
            "schema": fit.SCHEMA,
            "offsets_m": {"original": [0, 0, 0]},
            "poses": {f"p{i}": {"clip": "spin", "time_s": i} for i in range(50)},
            "regions": {
                "surface": {"kind": "plane", "origin": "surface", "normal": [0, 0, 1]},
                "seat": {"kind": "box", "center": "seat", "half_m": [.1, .025, .1]},
            },
            "pairs": {
                "padding": {"probes": {"tip": 60, "edge": 60}, "region": "surface",
                            "min_mm": 0, "max_mm": 5, "contact_mm": 4, "min_area_mm2": 50},
                "fastener": {"probes": {"fastener": 0}, "region": "seat", "min_mm": 0},
            },
            "loads": {
                "hold": {"pair": "fastener", "mode": "hang", "mass_kg": 1,
                         "max_torque_nm": 1, "anchor": "anchor", "balance": "balance"},
            },
            "samples": {f"p{i}": {"points_m": {"surface": [0, 0, 0], "seat": [0, 0, 0],
                                               "anchor": [0, 1, 0], "balance": [0, 0, 0]}}
                        for i in range(50)},
            "tracks": [{"record": record, "vertices": vertices}],
        }
        result = fit.fit_matrix(data)
        self.assertEqual(result["status"], "unknown")
        # Verify bindings are only registered for observed vertices, not all 2000 x 50 pairs.
        pose_bindings = {key: {} for key in data["poses"]}
        timeline = {((0, "spin"), float(i)): f"p{i}" for i in range(50)}
        points = {key: {} for key in data["poses"]}
        fit._track(data["tracks"][0], "tracks[0]", timeline, points, {}, pose_bindings, {})
        self.assertEqual(sum(len(b) for b in pose_bindings.values()), 50)

    def test_randomised_bounds_against_exact_fractions(self):
        def fvec(v):
            return [float(x) for x in v]

        def q_basis(qw, qx, qy, qz):
            n2 = Fraction(qw * qw + qx * qx + qy * qy + qz * qz)
            s = Fraction(2) / n2
            xx, yy, zz = qx * qx * s, qy * qy * s, qz * qz * s
            xy, xz, yz = qx * qy * s, qx * qz * s, qy * qz * s
            wx, wy, wz = qw * qx * s, qw * qy * s, qw * qz * s
            bx = (1 - (yy + zz), xy + wz, xz - wy)
            by = (xy - wz, 1 - (xx + zz), yz + wx)
            bz = (xz + wy, yz - wx, 1 - (xx + yy))
            return bx, by, bz

        def frac_sub(a, b):
            return tuple(x - y for x, y in zip(a, b))

        def frac_add(a, b):
            return tuple(x + y for x, y in zip(a, b))

        def frac_dot(a, b):
            return sum(x * y for x, y in zip(a, b))

        def frac_cross(a, b):
            return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])

        def check_bound_vec(bvec, exact_vec, label):
            for b, exact in zip(bvec, exact_vec):
                self.assertLessEqual(Fraction(b.lo), exact, label)
                self.assertGreaterEqual(Fraction(b.hi), exact, label)

        rng = random.Random(3046)
        origins = [
            (Fraction(0), Fraction(0), Fraction(0)),
            (Fraction(100), Fraction(-50), Fraction(25)),
            (Fraction(2**20), Fraction(-2**19), Fraction(2**18)),
            (Fraction(2**34), Fraction(0), Fraction(0)),
            (Fraction(2**34), Fraction(-2**34), Fraction(2**30)),
        ]
        scales = [Fraction(1, 10000), Fraction(1, 1000), Fraction(1, 10), Fraction(1)]
        for trial in range(60):
            origin = origins[trial % len(origins)]
            # Mix precision across coordinates on every third trial.
            if trial % 3 == 2:
                origin = (origin[0], Fraction(rng.randint(-5, 5), 10), Fraction(0))
            while True:
                q = tuple(rng.randint(-5, 5) for _ in range(4))
                if any(q):
                    break
            bx, by, bz = q_basis(*q)
            alpha = scales[trial % len(scales)]
            beta = scales[(trial // 4) % len(scales)]
            gamma = Fraction(rng.randint(-3, 3), 10) * beta
            m_orig = origin
            m_x = frac_add(origin, tuple(alpha * c for c in bx))
            m_xy = frac_add(origin, frac_add(tuple(gamma * c for c in bx),
                                             tuple(beta * c for c in by)))
            offset = tuple(Fraction(rng.randint(-200, 200), 1000) for _ in range(3))
            shift_exact = tuple(
                bx[i] * offset[0] + by[i] * offset[1] + bz[i] * offset[2]
                for i in range(3)
            )
            # Outward plane marker along an independent rational unit vector.
            while True:
                qn = tuple(rng.randint(-4, 4) for _ in range(4))
                if any(qn):
                    break
            n_exact, _, _ = q_basis(*qn)
            p_orig = frac_add(origin, tuple(Fraction(rng.randint(-5, 5), 10) for _ in range(3)))
            p_out = frac_add(p_orig, tuple(alpha * c for c in n_exact))
            probe_local = tuple(Fraction(rng.randint(-50, 50), 100) for _ in range(3))
            probe = frac_add(p_orig, probe_local)
            anchor = frac_add(origin, (Fraction(rng.randint(-5, 5), 10),
                                       Fraction(1, 2),
                                       Fraction(rng.randint(-5, 5), 10)))
            # Zero-torque balance directly below anchor after exact shift.
            balance = frac_sub(anchor, (shift_exact[0], shift_exact[1] + Fraction(1, 5), shift_exact[2]))

            data = {
                "schema": fit.SCHEMA,
                "mount": {"origin": "m_orig", "x": "m_x", "xy": "m_xy"},
                "offsets_m": {"cand": fvec(offset)},
                "poses": {"p0": {"clip": "c", "time_s": 0}},
                "regions": {
                    "plane": {"kind": "plane", "origin": "p_orig", "outward": "p_out"},
                    "box": {"kind": "box", "center": "p_orig", "half_m": [.1, .1, .1]},
                },
                "pairs": {
                    "pad": {"region": "plane", "probes": {"probe": 300},
                            "min_mm": -1000, "max_mm": 1000, "contact_mm": 1000, "min_area_mm2": 100},
                    "clearance": {"region": "box", "probes": {"probe": 0}, "min_mm": -1000},
                },
                "loads": {
                    "hang": {"pair": "pad", "mode": "hang", "mass_kg": 2,
                             "max_torque_nm": 0, "anchor": "anchor", "balance": "balance"},
                },
                "samples": {"p0": {"points_m": {
                    "m_orig": fvec(m_orig), "m_x": fvec(m_x), "m_xy": fvec(m_xy),
                    "p_orig": fvec(p_orig), "p_out": fvec(p_out),
                    "probe": fvec(probe), "anchor": fvec(anchor), "balance": fvec(balance),
                }}},
            }
            frame = {k: tuple(v) for k, v in data["samples"]["p0"]["points_m"].items()}
            shift_b = fit._shift(data, frame, tuple(data["offsets_m"]["cand"]), "samples.p0")
            check_bound_vec(shift_b, shift_exact, f"trial {trial} shift")
            normal_b = fit._normal(data["regions"]["plane"], frame, "plane.normal")
            check_bound_vec(normal_b, n_exact, f"trial {trial} normal")
            rel_exact = frac_add(probe_local, shift_exact)
            gap_exact_mm = frac_dot(rel_exact, n_exact) * 1000
            gap_b = fit._b_mul(fit._dot_b(
                fit._local_offset(fit._b_vec(frame["probe"]), fit._b_vec(frame["p_orig"]),
                                  shift_b, "probe"),
                normal_b, "probe"), fit._MM_PER_M_B, "probe")
            self.assertLessEqual(Fraction(gap_b.lo), gap_exact_mm, f"trial {trial} gap")
            self.assertGreaterEqual(Fraction(gap_b.hi), gap_exact_mm, f"trial {trial} gap")
            # Inclusive zero torque hang must stay feasible despite far origin / near-degenerate mount.
            res = fit.fit_matrix(data)
            self.assertEqual(res["status"], "feasible", f"trial {trial}: {res['worst']}")

            # Exact parallel contact offset and outward normal must never manufacture support.
            press_probe = frac_add(anchor, frac_sub(tuple(Fraction(1, 5) * c for c in n_exact), shift_exact))
            press_data = deepcopy(data)
            press_data["samples"]["p0"]["points_m"]["probe"] = fvec(press_probe)
            press_data["samples"]["p0"]["points_m"]["balance"] = fvec(
                frac_add(anchor, (Fraction(1, 10), Fraction(0), Fraction(0)))
            )
            press_data["pairs"]["pad"].update(min_mm=-10000, max_mm=10000, contact_mm=10000)
            press_data["loads"]["hang"].update(mode="press", max_torque_nm=.001)
            press_res = fit.fit_matrix(press_data)
            self.assertEqual(press_res["status"], "blocked", f"trial {trial} press")
            self.assertEqual(press_res["candidates"][0]["gravity"][0]["reaction_n"], 0, f"trial {trial}")
            self.assertEqual(press_res["candidates"][0]["gravity"][0]["reason"], "no_inward_pull")

            # Check box signed distance bound against exact rational distance.
            box_center = fit._b_vec(frame["p_orig"])
            box_half = fit._b_vec(data["regions"]["box"]["half_m"])
            box_rel = fit._local_offset(fit._b_vec(frame["probe"]), box_center, shift_b, "box")
            sides_b = [fit._b_sub(fit._b_abs(x), h, "box") for x, h in zip(box_rel, box_half)]
            box_dist_b = fit._b_mul(
                fit._Bound(
                    fit._box_signed(*(s.val for s in sides_b)),
                    max(0.0, fit._box_signed(*(s.val for s in sides_b)) - fit._down(fit._box_signed(*(s.lo for s in sides_b)))),
                    max(0.0, fit._up(fit._box_signed(*(s.hi for s in sides_b))) - fit._box_signed(*(s.val for s in sides_b))),
                ),
                fit._MM_PER_M_B, "box",
            )
            half_exact = (Fraction(1, 10), Fraction(1, 10), Fraction(1, 10))
            sides_exact = [abs(r) - h for r, h in zip(rel_exact, half_exact)]
            if max(sides_exact) <= 0:
                box_exact_mm = max(sides_exact) * 1000
                self.assertLessEqual(Fraction(box_dist_b.lo), box_exact_mm, f"trial {trial} box in")
                self.assertGreaterEqual(Fraction(box_dist_b.hi), box_exact_mm, f"trial {trial} box in")
            else:
                box_sq_exact = sum(max(Fraction(0), s) ** 2 for s in sides_exact) * (1000 ** 2)
                self.assertLessEqual(Fraction(max(0.0, box_dist_b.lo)) ** 2, box_sq_exact, f"trial {trial} box out")
                self.assertGreaterEqual(Fraction(box_dist_b.hi) ** 2, box_sq_exact, f"trial {trial} box out")

            # Mixed precision box: one far-origin X probe within tolerance + local Y violation must block.
            box_data = {
                "schema": fit.SCHEMA,
                "offsets_m": {"orig": [0, 0, 0]},
                "poses": {"p0": {"clip": "c", "time_s": 0}},
                "regions": {"box": {"kind": "box", "center": "c", "half_m": [.1, .1, .1]}},
                "pairs": {"b": {
                    "region": "box", "probes": {"x": 200, "y": 0},
                    "min_mm": 0, "max_mm": 1, "contact_mm": 1, "min_area_mm2": 100,
                }},
                "loads": {
                    "h": {"pair": "b", "mode": "hang", "mass_kg": 1, "max_torque_nm": 1,
                          "anchor": "a", "balance": "bal"},
                },
                "samples": {"p0": {"points_m": {
                    "c": [float(2**34), 0, 0],
                    "x": [float(Fraction(2**34) + Fraction(101, 1000)), 0, 0],
                    "y": [float(2**34), float(Fraction(101001, 1000000)), 0],
                    "a": [0, 1, 0], "bal": [0, 0, 0],
                }}},
            }
            self.assertEqual(fit.fit_matrix(box_data)["status"], "blocked")

    def test_finite_area_sum_overflow_names_field_and_exits_cleanly(self):
        data = fixture()
        data["pairs"]["padding"]["probes"] = {"tip": 1e308, "edge": 1e308}
        with self.subTest(api=True), self.assertRaisesRegex(ValueError, "padding.area_mm2"):
            fit.fit_matrix(data)
        result = subprocess.run(
            [sys.executable, "-B", str(HERE / "fit_matrix.py"), "-"],
            input=json.dumps(data), capture_output=True, text=True, check=False,
        )
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("padding.area_mm2", result.stderr)
        self.assertNotIn("Traceback", result.stderr)
        self.assertEqual(result.stdout, "")

    def test_coordinate_and_weighted_sum_overflow_name_the_field(self):
        data = fixture()
        points = data["samples"]["up"]["points_m"]
        points["tip"][2], points["surface"][2] = 1e308, -1e308
        points["edge"][2] = -1e308
        with self.subTest(probe=True), self.assertRaisesRegex(ValueError, "probes.tip"):
            fit.fit_matrix(data)
        points["tip"][2] = points["surface"][2] = points["edge"][2] = 0
        points["tip"][0] = points["edge"][0] = 2
        data["pairs"]["padding"]["probes"] = {"tip": 5e307, "edge": 5e307}
        data["loads"]["payload"]["mode"] = "press"
        with self.assertRaisesRegex(ValueError, "payload.*moment_arm"):
            fit.fit_matrix(data)

    def test_invalid_fields_are_named(self):
        cases = [
            ("schema", "other"), ("offsets_m", {}), ("offsets_m.original", [0, math.nan, 0]),
            ("regions.surface.normal", [0, 0, 0]), ("regions.seat.half_m", [1, 1, -1]),
            ("pairs.padding.probes.tip", -1), ("pairs.padding.contact_mm", 6),
            ("pairs.padding.min_area_mm2", math.inf), ("pairs.fastener.region", "absent"),
            ("pairs.fastener.poses", ["down", "down"]), ("loads.payload.mass_kg", 0),
            ("loads.payload.mass_kg", True), ("loads.payload.max_torque_nm", -math.inf),
            ("loads.payload.pair", "fastener"), ("loads.payload.mode", "fall"),
            ("poses.up.time_s", 1), ("poses.down.time_s", -1),
            ("samples.down.points_m.center", [1, 2]),
            ("samples.up.points_m.pivot", [0, 0, 10**400]),
        ]
        for path, value in cases:
            with self.subTest(path=path):
                obj = data = fixture()
                *parents, leaf = path.split(".")
                for key in parents:
                    obj = obj[key]
                obj[leaf] = value
                with self.assertRaisesRegex(ValueError, leaf):
                    fit.fit_matrix(data)
        data = fixture()
        del data["loads"]["payload"]["balance"]
        with self.assertRaisesRegex(ValueError, "balance"):
            fit.fit_matrix(data)

    def test_invalid_track_points_and_axis(self):
        data = tracked()
        record = data["tracks"][0]["record"]
        record["up_axis"] = "Z"
        with self.assertRaisesRegex(ValueError, "up_axis"):
            fit.fit_matrix(data)
        record["up_axis"] = "Y"
        record["samples"][0]["points"][0]["world_m"][2] = math.nan
        with self.assertRaisesRegex(ValueError, "world_m"):
            fit.fit_matrix(data)

    def test_cli_status_and_reproducible_json(self):
        def invoke(text):
            return subprocess.run([sys.executable, "-B", str(HERE / "fit_matrix.py"), "-"],
                                  input=text, text=True, capture_output=True, check=False)

        data = fixture()
        a = invoke(json.dumps(data))
        self.assertEqual(a.returncode, 0, a.stderr)
        self.assertEqual(a.stdout, invoke(json.dumps(data)).stdout)
        self.assertEqual(json.loads(a.stdout)["status"], "feasible")
        del data["samples"]["down"]
        self.assertEqual(invoke(json.dumps(data)).returncode, 1)
        error = invoke('{"poses": {}, "poses": {}}')
        self.assertEqual(error.returncode, 2)
        self.assertIn("duplicate JSON field 'poses'", error.stderr)


if __name__ == "__main__":
    unittest.main()
