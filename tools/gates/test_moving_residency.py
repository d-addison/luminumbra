"""Exercise the server route and try to qualify damaged copies of its real evidence."""
import copy
import importlib.util
from pathlib import Path
import sys
import unittest


class MovingResidency(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = Path(__file__).with_name("qualify_moving_residency.py")
        spec = importlib.util.spec_from_file_location("route", path)
        cls.route = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.route)
        cls.good = cls.route.qualify(SERVER, "slice")

    def setUp(self):
        self.evidence = copy.deepcopy(self.good)

    def reject(self, reason):
        with self.assertRaisesRegex(ValueError, reason):
            self.route.validate(self.evidence, "slice")

    def test_real_edit_fails_the_same_pair_comparison(self):
        first, second, control = self.good["runs"]
        self.assertTrue(self.route.same_final_world(first, second))
        self.assertFalse(self.route.same_final_world(first, control))
        self.assertEqual(first["pre_swap"], control["pre_swap"])
        self.assertNotEqual(first["final"]["chunk_hash"], control["final"]["chunk_hash"])

    def test_ineffective_control_fails(self):
        first, _, control = self.evidence["runs"]
        control["final"]["world_hash"] = first["final"]["world_hash"]
        self.reject("control failed to change final world hash")

    def test_control_cannot_diverge_before_edit(self):
        self.evidence["runs"][2]["pre_swap"]["world_hash"] = "f" * 16
        self.reject("pre-swap")

    def test_empty_paired_hashes_fail(self):
        for run in self.evidence["runs"][:2]:
            run["final"]["world_hash"] = ""
        self.reject("missing world_hash")

    def test_world_hash_alone_must_match(self):
        _, second, control = self.evidence["runs"]
        second["final"]["world_hash"] = control["final"]["world_hash"]
        self.reject("final world hash")

    def test_missing_eviction_fails(self):
        for run in self.evidence["runs"]:
            for region in run["regions"]:
                region["evictions"] = 0
        self.reject("evictions")

    def test_missing_regions_fails(self):
        del self.evidence["runs"][1]["regions"]
        self.reject("regional")

    def test_world_swap_is_not_an_eviction_or_reentry(self):
        points = [{"seed": seed, "resident_regions": [[-1, -1]]} for seed in ("1337", "7331")]
        self.assertEqual(self.route.region_counts(points), [
            {"seed": seed, "x": -1, "z": -1, "evictions": 0, "reentries": 0}
            for seed in ("1337", "7331")])

    def test_lost_edit_fails(self):
        self.evidence["runs"][1]["waypoints"][-1]["edit"] = "parked"
        self.reject("missing live edit")

    def test_missing_reentry_fails_even_on_control(self):
        for region in self.evidence["runs"][2]["regions"]:
            region["reentries"] = 0
        self.reject("reentries")

    def test_no_departure_is_not_a_reentry(self):
        run = self.evidence["runs"][0]
        for station in run["waypoints"]:
            if station["seed"] == "7331":
                station["resident_regions"] = [[-1, -1], [0, 0]]
        self.reject("eviction")

    def test_incomplete_route_with_matching_hashes_fails(self):
        for run in self.evidence["runs"]:
            run["waypoints"].pop()
        self.reject("incomplete route")

    def test_short_distance_fails(self):
        self.evidence["runs"][1]["distance_m"] -= 500
        self.reject("distance")

    def test_wrong_waypoint_fails(self):
        self.evidence["runs"][0]["waypoints"][0]["x"] += 1
        self.reject("waypoint")

    def test_slice_cannot_qualify_full_even_if_relabelled(self):
        self.evidence["profile"] = "full"
        with self.assertRaisesRegex(ValueError, "incomplete route"):
            self.route.validate(self.evidence)

    def test_transient_availability_is_observational(self):
        first, second, _ = self.evidence["runs"]
        trace = second["waypoints"][0]["availability"]
        trace[0] = "0" * 16 if first["waypoints"][0]["availability"][0] != "0" * 16 else "1" * 16
        comparison = self.route.validate(self.evidence, "slice")
        self.assertFalse(comparison["availability_trace_match"])


if __name__ == "__main__":
    SERVER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
