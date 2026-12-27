#!/usr/bin/env python3
"""Analytic contacts, data errors, sampled closure and reproducible reports."""

from copy import deepcopy
import json
import math
from pathlib import Path
import subprocess
import sys
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from grip_profile import SCHEMA, HandleProfile, measure_hold, solve_bends, wrist_target


XYZ = [[1, 0, 0], [0, 1, 0], [0, 0, 1]]
TURN = [[0, 1, 0], [-1, 0, 0], [0, 0, 1]]


def frame(origin=(0, 0, 0), axes=XYZ):
    return {"origin_m": origin, "axes": axes}


def band(kind="round", **shape):
    return {"kind": kind, "sections": [dict(shape, x_m=x) for x in (-.05, .05)]}


def sample(time, y=.021):
    return {"time_s": time, "socket_world": frame(),
            "points": [{"vertex": 7, "world_m": [0, y, 0]}]}


def example():
    return {
        "hold": {"closed_s": [0, 0], "fps": 2, "limits_mm": {"a": [-.5, 1]},
                 "profile": band(radius_m=.02)},
        "hand": {"socket_in_wrist": frame((0, .08, 0)), "pads": {"a": [7]}},
        "samples": [sample(0)],
    }


class SectionTests(unittest.TestCase):
    def test_finite_round_band_under_rigid_motion(self):
        data = example()
        data["samples"][0]["points"][0]["world_m"][0] = .05
        self.assertEqual(measure_hold(**data)["pads"]["a"]["worst"]["gap_mm"], 1)
        s = data["samples"][0]
        s["socket_world"] = frame([2, -3, 4], TURN)
        s["points"][0]["world_m"] = [1.979, -2.95, 4]
        result = measure_hold(**data)
        self.assertEqual(result["status"], "pass")
        self.assertEqual(result["pads"]["a"]["worst"]["gap_mm"], 1)
        self.assertEqual(result["samples"][0]["wrist_target"]["origin_m"], (2.08, -3, 4))
        s["points"][0]["world_m"][1] += .00001
        with self.assertRaisesRegex(ValueError, "vertex 7.*outside"):
            measure_hold(**data)

    def test_taper_and_exact_endpoints(self):
        shape = band(radius_m=.02)
        shape["sections"].insert(1, {"x_m": 0, "radius_m": .016})
        profile = HandleProfile(shape)
        for x, gap in [(-.05, -2), (-.025, 0), (0, 2), (.05, -2)]:
            self.assertEqual(profile.gap_mm((x, .018, 0)), gap)
        with self.assertRaisesRegex(ValueError, "band"):
            profile.gap_mm((-.051, .02, 0))

    def test_oval_normal_and_axes(self):
        profile = HandleProfile(band("oval", radii_m=[.02, .01]))
        self.assertEqual(profile.gap_mm([0, 0, 0]), -10)
        self.assertEqual(profile.gap_mm([0, .021, 0]), 1)
        self.assertEqual(profile.gap_mm([0, 0, -.011]), 1)
        # Offset along the normal to a known ellipse point, away from its axes.
        length = math.hypot(30, 80)
        for mm in [-1, 0, 2]:
            y = .012 + .001 * mm * 30 / length
            z = .008 + .001 * mm * 80 / length
            self.assertAlmostEqual(profile.gap_mm([0, -y, z]), mm)
        vertical = HandleProfile(band("oval", radii_m=[.01, .02]))
        self.assertAlmostEqual(vertical.gap_mm([0, 0, .0075]), -math.sqrt(81.25))
        self.assertAlmostEqual(vertical.gap_mm([0, 1e-24, .0075]), -math.sqrt(81.25))
        circle = HandleProfile(band("oval", radii_m=[.01, .01]))
        self.assertEqual(circle.gap_mm([0, .006, .008]), 0)

    def test_oval_changes_along_the_axis(self):
        shape = band("oval", radii_m=[.02, .01])
        shape["sections"][1]["radii_m"] = [.01, .03]
        profile = HandleProfile(shape)
        self.assertEqual(profile.gap_mm([0, .016, 0]), 1)
        self.assertEqual(profile.gap_mm([0, 0, .019]), -1)

    def test_concave_outline_corners_and_winding(self):
        outline = [[0, 0], [.03, 0], [.03, .01], [.01, .01], [.01, .03], [0, .03]]
        for loop in (outline, outline[::-1]):
            profile = HandleProfile(band("free", outline_m=loop))
            self.assertEqual(profile.gap_mm([0, .005, .015]), -5)
            self.assertEqual(profile.gap_mm([0, .015, .015]), 5)
            self.assertEqual(profile.gap_mm([0, -.003, -.004]), 5)
            self.assertEqual(profile.gap_mm([0, .01, .01]), 0)

    def test_interpolation_and_collapsed_correspondence(self):
        square = [[-1, -1], [1, -1], [1, 1], [-1, 1]]
        shape = band("free", outline_m=square)
        shape["sections"][1]["outline_m"] = [[x * 2, y] for x, y in square]
        self.assertEqual(HandleProfile(shape).gap_mm([0, 1.501, 0]), 1)
        shape["sections"][1]["outline_m"] = square[2:] + square[:2]
        with self.assertRaisesRegex(ValueError, "outline_m"):
            HandleProfile(shape).gap_mm([0, 0, 0])

    def test_invalid_sections(self):
        for shape, field in [
            (band("other"), "kind"), (band(radius_m=0), "radius_m"),
            (band("oval", radii_m=[.01, math.nan]), "radii_m"),
            (band("free", outline_m=[[0, 0], [1, 1], [0, 1], [1, 0]]), "intersect"),
            (band("free", outline_m=[[0, 0], [1, 1], [2, 2]]), "reversing"),
            (band("free", outline_m=[[0, 0], [1, 0], [1, 1], [0, 0]]), "collapsed"),
            ({"kind": "round", "sections": [{"x_m": 0, "radius_m": 1}]}, "sections"),
            ({"kind": "round", "sections": [{"x_m": 0, "radius_m": 1}] * 2}, "x_m"),
        ]:
            with self.subTest(shape=shape), self.assertRaisesRegex(ValueError, field):
                HandleProfile(shape)


class HoldTests(unittest.TestCase):
    def test_rotated_mount_inverse_and_different_hand(self):
        target = wrist_target(frame([2, 3, 4]), frame([.1, .2, .3], TURN))
        self.assertEqual(target["origin_m"], (1.8, 3.1, 3.7))
        self.assertEqual(target["axes"], ((0, -1, 0), (1, 0, 0), (0, 0, 1)))
        data = example()
        hold = deepcopy(data["hold"])
        data["hand"] = {"socket_in_wrist": frame((0, .04, 0), TURN), "pads": {"a": [15, 12]}}
        data["samples"][0]["points"] = [{"world_m": [0, .024, 0], "vertex": 15},
                                         {"world_m": [0, .0205, 0], "vertex": 12}]
        report = measure_hold(**data)
        self.assertEqual(report["pads"]["a"]["min"]["vertex"], 12)
        self.assertEqual(report["samples"][0]["wrist_target"]["origin_m"], (-.04, 0, 0))
        self.assertEqual(hold, data["hold"])

    def test_extrema_and_different_limits(self):
        data = example()
        data["hold"]["closed_s"] = [.5, 1.5]
        data["hand"]["pads"]["b"] = [3]
        data["hold"]["limits_mm"]["b"] = [-1, .5]
        data["samples"] = [sample(i / 2, y) for i, y in enumerate([.1, .019, .022, .02, 0])]
        for row in data["samples"]:
            row["points"].append({"vertex": 3, "world_m": [0, -.019, 0]})
        result = measure_hold(**data)
        self.assertEqual(result["status"], "fail")
        self.assertEqual(result["pads"]["b"]["status"], "pass")
        a = result["pads"]["a"]
        self.assertEqual(a["min"], {"gap_mm": -1, "time_s": .5, "vertex": 7})
        self.assertEqual(a["max"], {"gap_mm": 2, "time_s": 1, "vertex": 7})
        self.assertEqual(a["worst"], a["max"])
        data["hold"]["limits_mm"]["a"] = [0, 4]
        a = measure_hold(**data)["pads"]["a"]
        self.assertEqual(a["status"], "fail")
        self.assertEqual(a["worst"], a["min"])

    def test_missing_time_is_never_clear(self):
        for times in ([], [0], [.5], [0, 1], [0, .5, .5, 1], [1, .5, 0]):
            data = example()
            data["hold"]["closed_s"] = [0, 1]
            data["samples"] = [sample(t) for t in times]
            with self.subTest(times=times), self.assertRaisesRegex(ValueError, "samples"):
                measure_hold(**data)

    def test_one_bad_vertex_or_frame_invalidates_the_whole_measurement(self):
        data = example()
        data["hold"]["closed_s"] = [0, .5]
        data["hand"]["pads"]["a"].append(9)
        data["samples"][0]["points"].append({"vertex": 9, "world_m": [0, .022, 0]})
        data["samples"].append(sample(.5))
        with self.assertRaisesRegex(ValueError, r"samples\[1\].*vertex 9"):
            measure_hold(**data)
        data["samples"][1]["points"].append({"vertex": 9, "world_m": [.051, .03, 0]})
        with self.assertRaisesRegex(ValueError, r"samples\[1\].*vertex 9.*outside"):
            measure_hold(**data)

    def test_moving_socket_and_lost_contact(self):
        data = example()
        data["hold"]["closed_s"] = [0, .5]
        later = sample(.5)
        later["socket_world"] = frame((0, -.003, 0))
        data["samples"].append(later)
        result = measure_hold(**data)
        self.assertEqual(result["pads"]["a"]["worst"]["gap_mm"], 4)
        self.assertAlmostEqual(result["samples"][1]["wrist_target"]["origin_m"][1], -.083)
        self.assertEqual(result["status"], "fail")

    def test_bad_fields(self):
        for path, value, error in [
            (("hand", "pads"), {}, "pads"),
            (("hand", "pads", "a"), [True], "pads.a"),
            (("hand", "pads", "a"), [5], "missing vertex 5"),
            (("hold", "closed_s"), [1, 0], "closed_s"),
            (("hold", "fps"), False, "fps"),
            (("hold", "limits_mm", "a"), [0, math.inf], "limits_mm.a"),
            (("hold", "limits_mm"), None, "limits_mm"),
            (("samples", 0, "points", 0, "world_m"), [math.nan, 1, 2], "world_m"),
            (("samples", 0, "socket_world", "axes"), [XYZ[0], XYZ[2], XYZ[1]], "axes"),
            (("samples", 0, "socket_world", "axes"), [XYZ[0]] * 3, "axes"),
            (("hand", "socket_in_wrist", "origin_m"), [0, 0], "origin_m"),
            (("hand", "socket_in_wrist", "axes"), [[2, 0, 0], *XYZ[1:]], "axes"),
        ]:
            data = example()
            obj = data
            for key in path[:-1]:
                obj = obj[key]
            obj[path[-1]] = value
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, error):
                measure_hold(**data)

    def test_cli_bytes_and_exit_codes(self):
        def run(text):
            return subprocess.run([sys.executable, "-B", str(HERE / "grip_profile.py"), "-"],
                                  input=text, capture_output=True, text=True, check=False)

        data = dict(example(), schema=SCHEMA)
        one = run(json.dumps(data))
        self.assertEqual(one.returncode, 0, one.stderr)
        self.assertEqual(one.stdout, run(json.dumps(data, sort_keys=True)).stdout)
        data["samples"] = [sample(0, .018)]
        self.assertEqual(run(json.dumps(data)).returncode, 1)
        del data["hold"]["fps"]
        bad = run(json.dumps(data))
        self.assertEqual(bad.returncode, 2)
        self.assertIn("hold.fps", bad.stderr)
        self.assertIn("duplicate", run('{"schema":1,"schema":2}').stderr)
        deep = run("[" * 12000 + "]" * 12000)
        self.assertEqual(deep.returncode, 2)
        self.assertNotIn("Traceback", deep.stderr)
        self.assertIn("grip_profile:", deep.stderr)


def closure():
    data = example()
    del data["samples"]
    data["hand"]["socket_in_wrist"] = frame()
    data["solver"] = {
        "points": [{"vertex": 7, "wrist_m": [0, .03, .03]}],
        "fingers": {"a": [{"pivot_m": [0, .03, 0], "axis": [1, 0, 0],
                           "bend_deg": 180, "guards": []}]},
        "steps": 24, "spacing_mm": 2,
    }
    return data


class BendTests(unittest.TestCase):
    def test_stops_on_near_side_even_when_compression_allowed(self):
        data = closure()
        result = solve_bends(**data)
        self.assertEqual(result["status"], "pass")
        a = result["pads"]["a"]
        self.assertAlmostEqual(a["bends_deg"][0], math.degrees(math.asin(7 / 9)), places=5)
        self.assertGreaterEqual(a["gap_mm"], 0)
        self.assertLess(a["gap_mm"], .000001)
        self.assertEqual(result, solve_bends(**data))

    def test_two_moving_links_and_pad_clearance(self):
        data = closure()
        # Distinct pivots and noncommuting axes: proximal +Y around origin (60 deg),
        # distal +X around (0, 0.03, 0) (90 deg). Applying distal then proximal maps
        # (0, 0.03, 0.03) to (0.03 cos(b) sin(a), 0.03 (1 - sin(b)), 0.03 cos(b) cos(a)).
        def expected_point(fraction):
            a = math.radians(60 * fraction)
            b = math.radians(90 * fraction)
            return (0.03 * math.cos(b) * math.sin(a),
                    0.03 * (1 - math.sin(b)),
                    0.03 * math.cos(b) * math.cos(a))

        lo, hi = 0.0, 1.0
        for _ in range(64):
            mid = (lo + hi) / 2
            _, y, z = expected_point(mid)
            if math.hypot(y, z) - 0.02 > 0.0002:
                lo = mid
            else:
                hi = mid
        expected_fraction = lo
        expected_pos = expected_point(expected_fraction)

        data["solver"]["fingers"]["a"] = [
            {"pivot_m": [0, 0, 0], "axis": [0, 1, 0], "bend_deg": 60, "guards": []},
            {"pivot_m": [0, .03, 0], "axis": [1, 0, 0], "bend_deg": 90, "guards": []},
        ]
        # A stationary probe 3 mm off the independently calculated stopping point
        # certifies all three 3D coordinates, not just the radial gap.
        marker = [expected_pos[0] + 0.003, expected_pos[1], expected_pos[2]]
        data["solver"]["points"].append({"vertex": 8, "wrist_m": marker})
        data["solver"]["fingers"]["b"] = [
            {"pivot_m": [0, 0, 0], "axis": [1, 0, 0], "bend_deg": 0, "guards": []}
        ]
        data["hand"]["pads"]["b"] = [8]
        data["hold"]["limits_mm"]["a"] = [.2, .3]
        data["hold"]["limits_mm"]["b"] = [.1, .3]
        result = solve_bends(**data)
        self.assertEqual(result["status"], "pass")
        a = result["pads"]["a"]
        self.assertAlmostEqual(a["gap_mm"], .2, places=5)
        self.assertAlmostEqual(a["fraction"], expected_fraction, places=6)
        self.assertAlmostEqual(a["bends_deg"][0], 60 * expected_fraction, places=4)
        self.assertAlmostEqual(a["bends_deg"][1], 90 * expected_fraction, places=4)
        self.assertAlmostEqual(result["min_spacing_mm"], 3.0, places=4)

    def test_unreachable_blocked_and_initial_crossing(self):
        data = closure()
        solver = data["solver"]
        joint = solver["fingers"]["a"][0]
        joint["bend_deg"] = 12
        self.assertEqual(solve_bends(**data)["status"], "fail")
        joint.update(bend_deg=90, guards=[8])
        solver["points"].append({"vertex": 8, "wrist_m": [0, .03, .02]})
        self.assertEqual(solve_bends(**data)["status"], "fail")
        solver["points"][1]["wrist_m"] = [0, .01, 0]
        self.assertEqual(solve_bends(**data)["pads"]["a"]["fraction"], 0)

    def test_distinct_fingers_need_clearance(self):
        data = closure()
        solver = data["solver"]
        solver["fingers"]["b"] = deepcopy(solver["fingers"]["a"])
        solver["points"].append({"vertex": 8, "wrist_m": [.001, .03, .03]})
        data["hand"]["pads"]["b"] = [8]
        data["hold"]["limits_mm"]["b"] = [0, 1]
        result = solve_bends(**data)
        self.assertEqual(result["status"], "fail")
        self.assertEqual(result["pair"], ["a", "b"])
        solver["points"][1]["wrist_m"][0] = .003
        self.assertEqual(solve_bends(**data)["status"], "pass")

    def test_finger_collision_only_midway_through_closure(self):
        data = closure()
        solver = data["solver"]
        fixed = [0, .015, .015 * math.sqrt(3)]
        solver["points"].append({"vertex": 8, "wrist_m": fixed})
        solver["fingers"]["b"] = [dict(solver["fingers"]["a"][0], bend_deg=0)]
        data["hand"]["pads"]["b"] = [8]
        data["hold"]["limits_mm"]["b"] = [0, 11]
        result = solve_bends(**data)
        self.assertEqual(result["status"], "fail")
        self.assertEqual(result["step"], 4)
        self.assertLess(result["distance_mm"], 1e-8)

    def test_finger_spacing_checks_refinement_positions(self):
        data = closure()
        solver = data["solver"]
        solver["steps"] = 6
        # At 45 degrees (the first refinement midpoint between 30 and 60 deg),
        # pad "a" passes directly through this stationary pad "b".
        solver["points"].append({"vertex": 8, "wrist_m": [0, 0.00878679656, 0.02121320344]})
        solver["fingers"]["b"] = [dict(solver["fingers"]["a"][0], bend_deg=0)]
        data["hand"]["pads"]["b"] = [8]
        data["hold"]["limits_mm"]["b"] = [0, 5]
        result = solve_bends(**data)
        self.assertEqual(result["status"], "fail")
        self.assertEqual(result["reason"], "solver.spacing_mm violated")
        self.assertEqual(result["pair"], ["a", "b"])
        self.assertLess(result["distance_mm"], 1e-6)
        # Move pad "b" 2.5 mm away along X: now passes, and min_spacing_mm must
        # reflect the 45-degree refinement position (~2.5 mm), not 30 or 51 deg (>3.9 mm).
        solver["points"][1]["wrist_m"][0] = 0.0025
        passed = solve_bends(**data)
        self.assertEqual(passed["status"], "pass")
        self.assertAlmostEqual(passed["min_spacing_mm"], 2.5, places=5)

    def test_other_fingers_guard_and_pad_clear_handle_during_refinement(self):
        data = closure()
        solver = data["solver"]
        solver["steps"] = 6
        solver["fingers"]["b"] = [
            dict(solver["fingers"]["a"][0], pivot_m=[.01, .03, 0], guards=[9])
        ]
        # At 30 and 60 degrees the guard clears the handle. At the first
        # midpoint for a, it points straight toward the handle's axis.
        d = .01025 / math.sqrt(2)
        solver["points"].extend([
            {"vertex": 8, "wrist_m": [.01, .06, 0]},
            {"vertex": 9, "wrist_m": [.01, .03 - d, d]},
        ])
        data["hold"]["limits_mm"]["b"] = [0, 1]
        for guards in ([9], []):
            with self.subTest(guards=guards):
                solver["fingers"]["b"][0]["guards"] = guards
                data["hand"]["pads"]["b"] = [8] if guards else [8, 9]
                result = solve_bends(**data)
                self.assertEqual(result["status"], "fail")
                self.assertEqual(result["fraction"], .25)
                self.assertEqual(result["finger"], "b")
                self.assertAlmostEqual(result["gap_mm"], -.25)
        data["hand"]["pads"]["b"] = [8]
        self.assertEqual(solve_bends(**data)["status"], "pass")

    def test_bad_solver_input(self):
        for key, value in (("axis", [0, 0, 0]), ("pivot_m", [0, math.inf, 0]),
                           ("bend_deg", math.nan), ("guards", [7])):
            data = closure()
            data["solver"]["fingers"]["a"][0][key] = value
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, key):
                solve_bends(**data)


if __name__ == "__main__":
    unittest.main()
