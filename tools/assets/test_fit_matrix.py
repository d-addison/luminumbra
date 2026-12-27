"""Sampled clearance, contact, load support and bad input, with a small animated GLB."""

from copy import deepcopy
import json
import math
from pathlib import Path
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
        for sample in data["samples"].values():
            sample["points_m"]["center"] = [0, 0, .1]
        row = only_candidate(data)
        self.assertEqual(row["status"], "feasible")
        self.assertAlmostEqual(row["gravity"][0]["reaction_n"], 9.80665)
        points = data["samples"]["down"]["points_m"]
        points["center"][2] = -.1
        self.assertEqual(only_candidate(data)["worst"]["reason"], "no_inward_pull")
        points["center"] = [.1, 0, .1]
        self.assertEqual(only_candidate(data)["worst"]["reason"], "excess_torque")
        points["tip"][2] = points["edge"][2] = .005
        self.assertEqual(only_candidate(data)["gravity"][1]["reason"], "no_contact")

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
