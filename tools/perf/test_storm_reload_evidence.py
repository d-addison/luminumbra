#!/usr/bin/env python3
"""Synthetic continuity contracts; no client process or native capture."""
from __future__ import annotations

import copy
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import struct
import sys
import tempfile
import unittest
from unittest import mock

MODULE_PATH = Path(__file__).with_name("storm_reload_evidence.py")
SPEC = importlib.util.spec_from_file_location("storm_reload_evidence", MODULE_PATH)
evidence = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(evidence)
ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "test/fixtures/storm-reload"


def fixture(name):
    return json.loads((FIXTURES / (name + ".json")).read_text(encoding="utf-8"))


def checks(failures):
    return [failure.split(": discontinuity", 1)[0] for failure in failures]


class StormReloadEvidenceContract(unittest.TestCase):
    def setUp(self):
        self.saved = fixture("correct-save")
        self.loaded = fixture("correct-load")

    def cli(self, *arguments):
        return subprocess.run([sys.executable, "-I", "-B", str(MODULE_PATH), *map(str, arguments)],
                              capture_output=True, text=True, encoding="utf-8", check=False)

    def test_continuation_accepts_distinct_float_bits_within_each_bound(self):
        for key in evidence.FLOAT_FIELDS:
            with self.subTest(key=key):
                loaded = copy.deepcopy(self.loaded)
                pair = loaded['captures']['after_resume']['storms'][0][key]
                pair['bits'] += 1
                pair['value'] = struct.unpack('<f', struct.pack('<I', pair['bits']))[0]
                self.assertEqual(evidence.validate(self.saved, loaded), [])
                pair['value'] += 1
                self.assertEqual(checks(evidence.validate(self.saved, loaded)), ['resume_diverged'])
                # A self-consistent binary32 pair outside the bound also fails.
                encoded = struct.pack('<f', pair['value'])
                pair['bits'] = struct.unpack('<I', encoded)[0]
                pair['value'] = struct.unpack('<f', encoded)[0]
                self.assertEqual(checks(evidence.validate(self.saved, loaded)), ['resume_diverged'])
                loaded = copy.deepcopy(self.loaded)
                pair = loaded['captures']['at_load']['storms'][0][key]
                pair['bits'] += 1
                pair['value'] = struct.unpack('<f', struct.pack('<I', pair['bits']))[0]
                self.assertIn('storm_state_changed', checks(evidence.validate(self.saved, loaded)))
                loaded = copy.deepcopy(self.loaded)
                pair = loaded['captures']['after_resume']['storms'][0][key]
                pair['bits'] += 1
                pair['value'] = struct.unpack('<f', struct.pack('<I', pair['bits']))[0]
                self.assertEqual(checks(evidence.validate(self.saved, loaded,
                    {name: 0 for name in ('position', 'velocity', 'intensity')})),
                    ['resume_diverged'])

    def test_continuation_probe_positions_use_position_tolerance(self):
        for delta, accepted in ((0.025, True), (0.05, True), (0.051, False)):
            for axis in range(3):
                with self.subTest(delta=delta, axis=axis):
                    saved = copy.deepcopy(self.saved)
                    loaded = copy.deepcopy(self.loaded)
                    # Start at zero so the exact boundary is not rounded up by
                    # addition to a much larger coordinate.
                    saved['captures']['after_continuation']['probes'][0]['position'][axis] = 0
                    loaded['captures']['after_resume']['probes'][0]['position'][axis] = 0
                    loaded['captures']['after_resume']['probes'][0]['position'][axis] += delta
                    self.assertEqual(checks(evidence.validate(saved, loaded)),
                                     [] if accepted else ['resume_diverged'])
                    loaded['captures']['at_load']['probes'][0]['position'][axis] += delta
                    self.assertIn('probe_changed', checks(evidence.validate(self.saved, loaded)))

    def test_continuation_strike_float_tolerances_keep_identity_exact(self):
        strike = dict(owner=[0, 0], strike_tick=123, storm_salt=1, active_age=1,
                      **{key: dict(bits=0x3f000000, value=0.5)
                         for key in ('world_x', 'world_z', 'magnitude')})
        for artifact, name in ((self.saved, 'after_continuation'), (self.loaded, 'after_resume')):
            artifact['captures'][name]['strikes'] = [copy.deepcopy(strike)]
        for key in ('world_x', 'world_z', 'magnitude'):
            with self.subTest(key=key):
                loaded = copy.deepcopy(self.loaded)
                pair = loaded['captures']['after_resume']['strikes'][0][key]
                pair['bits'] += 1
                pair['value'] = struct.unpack('<f', struct.pack('<I', pair['bits']))[0]
                self.assertEqual(evidence.validate(self.saved, loaded), [])
                self.assertEqual(checks(evidence.validate(self.saved, loaded,
                    {'position': 0, 'intensity': 0})), ['resume_diverged'])
                pair['value'] += 1
                self.assertEqual(checks(evidence.validate(self.saved, loaded)), ['resume_diverged'])
                encoded = struct.pack('<f', pair['value'])
                pair['bits'] = struct.unpack('<I', encoded)[0]
                pair['value'] = struct.unpack('<f', encoded)[0]
                self.assertEqual(checks(evidence.validate(self.saved, loaded)), ['resume_diverged'])
                # Persisted strikes retain the exact load contract.
                saved = copy.deepcopy(self.saved)
                loaded = copy.deepcopy(self.loaded)
                saved['captures']['at_save']['strikes'] = [copy.deepcopy(strike)]
                loaded['captures']['at_load']['strikes'] = [copy.deepcopy(strike)]
                pair = loaded['captures']['at_load']['strikes'][0][key]
                pair['bits'] += 1
                pair['value'] = struct.unpack('<f', struct.pack('<I', pair['bits']))[0]
                self.assertIn('strike_changed', checks(evidence.validate(saved, loaded)))
        for key in ('owner', 'strike_tick', 'storm_salt', 'active_age'):
            loaded = copy.deepcopy(self.loaded)
            loaded['captures']['after_resume']['strikes'][0][key] = [1, 0] if key == 'owner' else 2
            self.assertEqual(checks(evidence.validate(self.saved, loaded)), ['resume_diverged'])
        self.loaded['captures']['after_resume']['strikes'] = []
        self.assertEqual(checks(evidence.validate(self.saved, self.loaded)), ['resume_diverged'])


    def test_correct_pair_and_required_keys(self):
        self.assertNotEqual(self.saved["captures"]["at_save"]["world_id"],
                            self.loaded["captures"]["at_load"]["world_id"])
        self.assertEqual(evidence.validate(self.saved, self.loaded), [])
        for filename in FIXTURES.glob("*.json"):
            for capture in json.loads(filename.read_text(encoding="utf-8"))["captures"].values():
                self.assertEqual(set(capture), evidence.REQUIRED_KEYS)
        result = self.cli(FIXTURES / "correct-save.json", FIXTURES / "correct-load.json")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "STORM_RELOAD OK\n")

    def test_committed_broken_pairs_are_red(self):
        for name, expected in (("reset-load", "storm_reset"), ("reseed-load", "storm_reseeded"),
                               ("missing-load", "storm_missing_after_reload")):
            with self.subTest(name=name):
                self.assertIn(expected, checks(evidence.validate(self.saved, fixture(name))))
                result = self.cli(FIXTURES / "correct-save.json", FIXTURES / (name + ".json"))
                self.assertEqual(result.returncode, 1)
                self.assertIn("STORM_RELOAD FAIL " + expected + ":", result.stdout)
                self.assertNotIn("STORM_RELOAD OK", result.stdout)

    def test_single_field_check_names(self):
        cases = [
            (("world_seed",), "other", "world_identity_changed"),
            (("world_seed",), "", "world_identity_changed"),
            (("world_type",), "default", "world_identity_changed"),
            (("world_identity", "preset_content_hash"), "changed", "world_identity_changed"),
            (("world_identity", "system_config_identity"), "changed", "world_identity_changed"),
            (("world_identity", "resolved_seed"), 1338, "world_identity_changed"),
            (("world_identity", "seed_conversion_version"), 0, "world_identity_changed"),
            (("simulation_tick",), 124, "simulation_tick_changed"),
            (("ambient_anchor", "position", 0), 257, "anchor_changed"),
            (("ambient_anchor", "owner", 0), 1, "anchor_changed"),
            (("storms", 0, "active_age"), 119, "storm_reset"),
            (("storms", 0, "active_age"), 121, "storm_state_changed"),
            (("storms", 0, "spawn_tick"), 4, "storm_reseeded"),
            (("storms", 0, "seed_salt"), 1, "storm_reseeded"),
            (("storms", 0, "lifetime_ticks"), 432001, "storm_state_changed"),
            (("storms", 0, "owner", 0), 1, "storm_state_changed"),
            (("page_count",), 3, "page_digest_changed"),
            (("fields_digest",), "different", "page_digest_changed"),
            (("owner_digests", 1, "digest"), "different", "page_digest_changed"),
            (("probes", 0, "aether"), 0.5, "probe_changed"),
            (("probes", 0, "weather", "category"), 3, "probe_changed"),
        ]
        cases += [(("subhashes", key), "changed", "subhash_changed:" + key)
                  for key in sorted(evidence.SUBHASH_KEYS)]
        cases += [(("storms", 0, key, "bits"), 1, "storm_state_changed")
                  for key in evidence.FLOAT_FIELDS]
        for path, value, expected in cases:
            with self.subTest(path=path):
                loaded = copy.deepcopy(self.loaded)
                target = loaded["captures"]["at_load"]
                for part in path[:-1]:
                    target = target[part]
                target[path[-1]] = value
                # Compare the isolated same-tick check to avoid also reporting
                # that the mutated load state cannot produce the saved control.
                evidence._snapshot(loaded["captures"]["at_load"])
                self.assertEqual(evidence.compare_snapshots(
                    self.saved["captures"]["at_save"], loaded["captures"]["at_load"],
                    evidence.TOLERANCES), [expected])
                self.assertEqual(checks(evidence.validate(self.saved, loaded)), [expected])

    def test_strikes_and_extra_storms(self):
        snapshot = self.loaded["captures"]["at_load"]
        snapshot["strikes"] = [dict(owner=[0, 0], strike_tick=122, world_x=dict(bits=0, value=0),
                                    world_z=dict(bits=0, value=0), magnitude=dict(bits=0, value=0),
                                    storm_salt=1, active_age=1)]
        self.assertIn("strike_changed", checks(evidence.validate(self.saved, self.loaded)))
        self.setUp()
        snapshot = self.loaded["captures"]["at_load"]
        extra = copy.deepcopy(snapshot["storms"][0])
        extra["seed_salt"] += 1
        snapshot["storms"].append(extra)
        snapshot["probes"].append(copy.deepcopy(snapshot["probes"][0]))
        self.assertIn("storm_reseeded", checks(evidence.validate(self.saved, self.loaded)))

    def test_resumed_control_and_physics_checks(self):
        for key in ("active_age", "spawn_tick", "seed_salt", "lifetime_ticks"):
            with self.subTest(key=key):
                loaded = copy.deepcopy(self.loaded)
                loaded["captures"]["after_resume"]["storms"][0][key] += 1
                self.assertEqual(checks(evidence.validate(self.saved, loaded)), ["resume_diverged"])
        # Matching broken controls must also fail: comparison alone proves nothing.
        for key, value in (("intensity", 0.5), ("center_x", 1000)):
            saved, loaded = copy.deepcopy(self.saved), copy.deepcopy(self.loaded)
            for artifact, capture in ((saved, "after_continuation"), (loaded, "after_resume")):
                artifact["captures"][capture]["storms"][0][key]["value"] = value
            self.assertEqual(checks(evidence.validate(saved, loaded)), ["resume_diverged"])
        self.loaded["captures"]["after_resume"]["simulation_tick"] += 1
        self.assertEqual(checks(evidence.validate(self.saved, self.loaded)), ["resume_diverged"])

    def test_saturated_envelope_and_physical_tolerance_overrides(self):
        for artifact in (self.saved, self.loaded):
            for capture in artifact["captures"].values():
                storm = capture["storms"][0]
                storm["active_age"] += 90000
                capture["simulation_tick"] += 90000
                storm["intensity"] = dict(bits=0x3f800000, value=1.0)
        self.assertEqual(evidence.validate(self.saved, self.loaded), [])
        self.setUp()
        for field, key, delta, bound in (("intensity", "intensity", 0.000001, 0.00001),
                                          ("position", "center_x", 0.1, 0.2)):
            saved, loaded = copy.deepcopy(self.saved), copy.deepcopy(self.loaded)
            for artifact, capture_name in ((saved, "after_continuation"), (loaded, "after_resume")):
                capture = artifact["captures"][capture_name]
                pair = capture["storms"][0][key]
                encoded = struct.pack("<f", pair["value"] + delta)
                pair.update(bits=struct.unpack("<I", encoded)[0], value=struct.unpack("<f", encoded)[0])
                if field == "position":
                    capture["probes"][0]["position"][0] = pair["value"]
            self.assertEqual(checks(evidence.validate(saved, loaded)), ["resume_diverged"])
            self.assertEqual(evidence.validate(saved, loaded, {field: bound}), [])

    def test_inactive_save_and_failed_phase(self):
        self.saved["captures"]["at_save"]["storms"][0]["active_age"] = 0
        self.assertIn("storm_inactive_at_save", checks(evidence.validate(self.saved, self.loaded)))
        self.setUp()
        self.loaded.update(passed=False, failure_reason="resume_tick_failed")
        self.assertEqual(checks(evidence.validate(self.saved, self.loaded)), ["phase_failed"])

    def test_malformed_envelopes_and_captures(self):
        mutations = [("schema", "unknown"), ("phase", "save"), ("passed", 1),
                     ("resume_ticks", True), ("resume_ticks", 0), ("resume_ticks", 1e38),
                     ("resume_ticks", 121), ("session_dir_name", "../escape"),
                     ("captures", {}), ("unexpected", None), ("tolerances", {}), ("tolerances", {"unknown": 0})]
        for key, value in mutations:
            with self.subTest(key=key, value=value):
                loaded = copy.deepcopy(self.loaded)
                loaded[key] = value
                with self.assertRaises(ValueError):
                    evidence.validate(self.saved, loaded)
        for key in evidence.REQUIRED_KEYS:
            loaded = copy.deepcopy(self.loaded)
            del loaded["captures"]["at_load"][key]
            with self.subTest(missing=key), self.assertRaises(ValueError):
                evidence.validate(self.saved, loaded)
        for value in (None, [], {}, "bad"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                evidence.validate(value, self.loaded)
        for path, value in [(("storms", 0, "active_age"), -1),
                            (("storms", 0, "lifetime_ticks"), 120),
                            (("storms", 0, "center_x", "bits"), 0x7f800000),
                            (("probes", 0, "wind"), [float("nan"), 0]),
                            (("owner_digests",), [dict(owner=[0, 0], digest="x")] * 2),
                            (("strikes",), [dict(owner=[0, 0])]),
                            (("probes",), []),
                            (("world_identity",), {"unknown": 0}),
                            (("world_id",), None)]:
            loaded = copy.deepcopy(self.loaded)
            target = loaded["captures"]["at_load"]
            for part in path[:-1]:
                target = target[part]
            target[path[-1]] = value
            with self.subTest(path=path), self.assertRaises(ValueError):
                evidence.validate(self.saved, loaded)

    def test_tolerances_overrides_and_zero(self):
        for field, path in (("wind", ("wind", 0)), ("weather", ("weather", "precip_intensity")),
                            ("aether", ("aether",))):
            with self.subTest(field=field):
                loaded = copy.deepcopy(self.loaded)
                probe = loaded["captures"]["at_load"]["probes"][0]
                target = probe
                for part in path[:-1]:
                    target = target[part]
                target[path[-1]] += evidence.TOLERANCES[field] * 2
                self.assertIn("probe_changed", checks(evidence.validate(self.saved, loaded)))
                self.assertEqual(evidence.validate(self.saved, loaded, {field: 0.01}), [])
                loaded["tolerances"][field] = 10
                self.assertIn("probe_changed", checks(evidence.validate(self.saved, loaded)))
        self.assertEqual(evidence.validate(self.saved, self.loaded, {"wind": 0}), [])
        for overrides in ({"bad": 0}, {"wind": -1}, {"wind": float("nan")}, {"wind": float("inf")}):
            with self.subTest(overrides=overrides), self.assertRaises(ValueError):
                evidence.validate(self.saved, self.loaded, overrides)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "changed.json"
            loaded = copy.deepcopy(self.loaded)
            loaded["captures"]["at_load"]["probes"][0]["aether"] += 0.001
            path.write_text(json.dumps(loaded), encoding="utf-8")
            for option, status in (("aether=0.01", 0), ("aether=0", 1), ("aether=-1", 1),
                                   ("aether=nan", 1), ("unknown=0", 1), ("0", 1)):
                result = self.cli(FIXTURES / "correct-save.json", path, "--tolerance", option)
                self.assertEqual(result.returncode, status, result.stderr)

    def test_duplicate_tolerance_is_refused(self):
        result = self.cli(FIXTURES / "correct-save.json", FIXTURES / "correct-load.json",
                          "--tolerance", "aether=0", "--tolerance", "aether=0")
        self.assertEqual(result.returncode, 1)
        self.assertIn("STORM_RELOAD FAIL artifact_invalid: duplicate tolerance", result.stdout)

    def test_unreadable_partial_nonregular_and_bounded_input(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "partial.json"
            path.write_text('{"schema":', encoding="utf-8")
            for input_path in (path, path.with_name("absent.json"), Path(directory)):
                result = self.cli(input_path, FIXTURES / "correct-load.json")
                self.assertEqual(result.returncode, 1)
                self.assertIn("STORM_RELOAD FAIL artifact_invalid:", result.stdout)
            with mock.patch.object(evidence, "MAX_ARTIFACT_BYTES", 4), self.assertRaises(ValueError):
                evidence._read(path)
            if hasattr(os, "mkfifo"):
                fifo = Path(directory) / "pipe"
                os.mkfifo(fifo)
                with self.assertRaises(ValueError):
                    evidence._read(fifo)


if __name__ == "__main__":
    unittest.main()
