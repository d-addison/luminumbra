"""Offline contracts for release determinism evidence and its two consumers."""

from __future__ import annotations

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import cross_platform_determinism as gate
import validate_release_gates as gates
import v1_milestone_gate as milestone

COMMIT = "a" * 40
LANES = ("linux-gcc", "linux-clang", "windows-msvc", "windows-ucrt64")
GATE = "cross-platform-determinism"
GOLDEN = "a8b294d5135ce3f4"


def make_bundles(commit=COMMIT):
    def scenario(revision, end, world):
        return {
            "authority_rules_revision": revision,
            "start_world_hash": "123456789abcdef0",
            "end_world_hash": end,
            "replay_sha256": end * 4,
            "smoke_authority_sha256": world * 4,
            "checkpoints_verified": 3,
            "world_hash": world,
            "world_hash_replay": world,
        }

    return [{
        "schema": "luminumbra.cross_platform_determinism.v1",
        "toolchain": lane,
        "commit": commit,
        "binary_sha256": str(index) * 64,
        "hash_revision": 1,
        "historical": scenario(22, GOLDEN, GOLDEN),
        "shipping": dict(scenario(27, "b" * 16, "c" * 16), schedule_sha256="d" * 64),
    } for index, lane in enumerate(LANES, 1)]


def record(version):
    return {
        "schema_version": 1,
        "version": version,
        "qualified_commit": COMMIT,
        "gates": [{"id": name, "status": "passed",
                   "evidence": f"{COMMIT} https://github.com/owner/repo/actions/runs/123"}
                  for name in gates.GATE_IDS],
    }


class ReleaseDeterminismTests(unittest.TestCase):
    def test_existing_receipts_alone_cannot_qualify_rc_or_final(self):
        for version in ("1.0.0-rc.1", "1.0.0"):
            with self.subTest(version=version):
                value = record(version)
                with self.assertRaises(gates.GateError):
                    gates.validate_record(value, version)
                candidate = {"target_version": version, "commit": COMMIT, "blockers": [],
                             "previous_tags": [] if "-" in version else ["1.0.0-rc.1"],
                             "gate_receipts": value["gates"]}
                with self.assertRaises(milestone.GateError):
                    milestone.validate_rc_cadence(candidate)
        self.assertEqual(gates.validate_record(record("0.9.0"), "0.9.0"), COMMIT)

    def test_record_and_milestone_recheck_the_same_commit_bound_evidence(self):
        version = "1.0.0-rc.1"
        value = record(version)
        receipt = {"id": GATE, "status": "passed", "evidence": make_bundles()}
        value["gates"].append(receipt)
        candidate = {"target_version": version, "commit": COMMIT, "blockers": [],
                     "previous_tags": [], "gate_receipts": value["gates"]}
        self.assertEqual(gates.validate_record(value, version), COMMIT)
        self.assertIn(GATE, milestone.validate_rc_cadence(candidate)["verified_gates"])
        del candidate["commit"]
        with self.assertRaisesRegex(milestone.GateError, "candidate commit"):
            milestone.validate_rc_cadence(candidate)
        candidate["commit"] = COMMIT
        invalid = make_bundles()
        invalid[1]["shipping"]["replay_sha256"] = "f" * 64
        for evidence in (invalid, make_bundles("b" * 40), "passed", {"passed": True}, []):
            receipt["evidence"] = evidence
            with self.subTest(evidence=type(evidence)), self.assertRaises(gates.GateError):
                gates.validate_record(value, version)
            with self.assertRaises(milestone.GateError):
                milestone.validate_rc_cadence(candidate)

    def test_pending_template_needs_seventh_gate_and_cannot_qualify(self):
        version = "1.0.0"
        value = record(version)
        value["qualified_commit"] = None
        for entry in value["gates"]:
            entry.update(status="pending", evidence="")
        with self.assertRaises(gates.GateError):
            gates.validate_record_template(value, version)
        value["gates"].append({"id": GATE, "status": "pending", "evidence": ""})
        gates.validate_record_template(value, version)
        with self.assertRaises(gates.GateError):
            gates.validate_record(value, version)

    def test_contract_tracks_compiled_authority_hash_and_replay_constants(self):
        pins = gate.load_contract()
        common = ROOT / "src/luminumbra_common"
        authority = (common / "core/SystemConfig.h").read_text(encoding="utf-8")
        for name, key in (("shipping", "kAuthorityRulesRevision"),
                          ("historical", "kNonRegionalAuthorityRulesRevision")):
            self.assertIn(f"{key} = {pins[name]['authority_rules_revision']};", authority)
            for path in ("preset", "systems"):
                self.assertTrue((ROOT / pins[name][path]).is_file())
        replay = (common / "replay/ReplayStream.h").read_text(encoding="utf-8")
        self.assertIn(f"kLrec1BootVersion = {pins['lrec1_boot_version']};", replay)
        hashes = (common / "persistence/WorldPersistenceRoundtrip.cpp").read_text(encoding="utf-8")
        self.assertIn(f'kWorldHashSchema = "{pins["world_hash_schema"]}";', hashes)
        self.assertIn(f'kWorldHashAlgorithm = "{pins["world_hash_algorithm"]}";', hashes)
        self.assertEqual(gate.checkout_hash_revision(pins), pins["hash_revision"])
        with self.assertRaises(gates.GateError):
            gate.checkout_hash_revision(dict(pins, world_hash_schema="obsolete"))
        matrix = (ROOT / "tools/gates/validate-determinism-matrix.ps1").read_text(encoding="utf-8")
        self.assertIn(f"$ReleaseBaselineHash = '{pins['historical']['release_world_hash']}'", matrix)

    def test_missing_or_weakened_contract_does_not_authorize_matching_bundles(self):
        for section, key in (("", "hash_revision"), ("", "world_hash_algorithm"),
                             ("historical", "authority_rules_revision"),
                             ("shipping", "authority_rules_revision")):
            pins = gate.load_contract()
            del (pins[section] if section else pins)[key]
            with self.subTest(section=section, key=key), mock.patch.object(
                    gates, "read_json", return_value=pins), self.assertRaises(gates.GateError):
                gate.validate_bundles(make_bundles(), COMMIT)

    def test_missing_duplicate_unknown_toolchain_or_relabelled_binary(self):
        for index, lane in enumerate(LANES):
            bundles = make_bundles()
            bundles.pop(index)
            with self.subTest(lane=lane), self.assertRaisesRegex(gates.GateError, lane):
                gate.validate_bundles(bundles, COMMIT)
        for field, bad in (("toolchain", "linux-gcc"), ("toolchain", "windows-clang"),
                           ("binary_sha256", "1" * 64), ("commit", "b" * 40),
                           ("schema", "unknown"), ("hash_revision", True)):
            bundles = make_bundles()
            bundles[-1][field] = bad
            with self.subTest(field=field, bad=bad), self.assertRaises(gates.GateError):
                gate.validate_bundles(bundles, COMMIT)

    def test_every_lane_and_hash_is_compared(self):
        for index in range(4):
            bundles = make_bundles()
            bundles[index]["shipping"]["schedule_sha256"] = "e" * 64
            with self.assertRaisesRegex(gates.GateError, "schedule_sha256"):
                gate.validate_bundles(bundles, COMMIT)
            for scenario in ("historical", "shipping"):
                for field in ("replay_sha256", "smoke_authority_sha256",
                              "start_world_hash", "end_world_hash",
                              "world_hash", "world_hash_replay"):
                    bundles = make_bundles()
                    result = bundles[index][scenario]
                    result[field] = "e" * len(result[field])
                    if field == "world_hash":
                        result["world_hash_replay"] = result[field]
                    with self.subTest(lane=index, scenario=scenario, field=field):
                        with self.assertRaisesRegex(gates.GateError, field):
                            gate.validate_bundles(bundles, COMMIT)

    def test_unanimous_drift_and_incomplete_or_malformed_hashes_fail(self):
        for field, bad in (("hash_revision", 2), ("hash_revision", 1.0),
                           ("authority_rules_revision", 24), ("authority_rules_revision", None),
                           ("checkpoints_verified", 2), ("start_world_hash", "z" * 16),
                           ("replay_sha256", "ab"), ("end_world_hash", "d" * 16),
                           ("world_hash", "e" * 16), ("world_hash", None)):
            bundles = make_bundles()
            for item in bundles:
                target = item if field == "hash_revision" else item["historical"]
                if bad is None:
                    del target[field]
                else:
                    target[field] = bad
                    if field == "world_hash":
                        target["world_hash_replay"] = bad
            with self.subTest(field=field, bad=bad), self.assertRaises(gates.GateError):
                gate.validate_bundles(bundles, COMMIT)

    def test_compare_cli_sorts_evidence_and_refuses_duplicate_json_keys(self):
        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for bundle in make_bundles():
                path = Path(directory) / (bundle["toolchain"] + ".json")
                path.write_text(json.dumps(bundle), encoding="utf-8")
                paths.append(path)

            def compare(files):
                return subprocess.run(
                    [sys.executable, "-I", "-B", str(HERE / "cross_platform_determinism.py"),
                     "compare", "--commit", COMMIT, *map(str, files)],
                    capture_output=True, check=False, timeout=60)

            first, second = compare(paths), compare(reversed(paths))
            self.assertEqual((first.returncode, second.returncode), (0, 0), first.stderr)
            self.assertEqual(first.stdout, second.stdout)
            self.assertEqual(json.loads(first.stdout),
                             {"id": GATE, "status": "passed", "evidence": make_bundles()})
            data = paths[0].read_bytes()
            paths[0].write_bytes(b'{"hash_revision": 2,' + data[1:])
            refused = compare(paths)
            self.assertEqual(refused.returncode, 1)
            self.assertEqual(refused.stdout, b"")
            self.assertIn(b"duplicate JSON key", refused.stderr)


class CaptureTests(unittest.TestCase):
    def test_actions_capture_binds_the_triggering_commit(self):
        with tempfile.TemporaryDirectory() as directory, mock.patch.dict(
                os.environ, GITHUB_SHA=COMMIT), mock.patch.object(gate, "capture") as capture:
            capture.return_value = make_bundles()[2]
            path = Path(directory) / "bundle.json"
            status = gate.main(["capture", "--server", __file__, "--toolchain", LANES[2],
                                "--output", str(path)])
            self.assertEqual(status, 0)
            capture.assert_called_once_with(Path(__file__), LANES[2], COMMIT)
            self.assertEqual(json.loads(path.read_bytes()), capture.return_value)

    def test_capture_checks_binary_boot_and_native_success_before_emitting_hashes(self):
        sys.path.insert(0, str(ROOT / "tools/qualify"))
        from native_regions import build_lrec

        version = "1.0.0-rc.1+aaaaaaaaaaaa"
        identity = {"version": version, "git_sha": COMMIT[:12], "authority_rules_revision": 27}
        start = "1" * 16
        calls = []

        def run(command, **kwargs):
            self.assertTrue(kwargs["check"])
            self.assertEqual(kwargs["env"]["LUMINUMBRA_JOB_WORKERS"], "1")
            historical = command[command.index("--systems-config") + 1].endswith(
                "historical-defaults-off.json")
            seed = "424242" if historical else "1337"
            end = GOLDEN if historical else "b" * 16
            world = GOLDEN if historical else "c" * 16
            if "--record" in command:
                calls.append("record")
                revision = 22 if historical else 27
                raw = bytearray(build_lrec(
                    revision=revision if failure != "boot" else 19, preset="default", seed=seed,
                    engine_version=version, start_hash=start, identity="d" * 16,
                    packages=() if historical else (("containers", 1),)))
                struct.pack_into("<Q", raw, 10, 89 if failure == "ticks" else 90)
                if historical:
                    struct.pack_into("<II", raw, 34, 4, 2)
                recording = command[command.index("--record") + 1]
                Path(recording).write_bytes(raw)
                if not historical:
                    rows = [{"tick": tick, "digest": "a" * 16} for tick in range(1, 91)]
                    trace = {"schema": "luminumbra.region_schedule_trace.v1", "ticks": rows}
                    encoded = json.dumps(trace, sort_keys=True, separators=(",", ":")).encode()
                    checksum = 14695981039346656037
                    for byte in encoded:
                        checksum = ((checksum ^ byte) * 1099511628211) & (2**64 - 1)
                    trace["checksum"] = f"{checksum:016x}"
                    if failure == "schedule":
                        rows[-1]["digest"] = "b" * 16
                    Path(recording + ".regions.json").write_text(json.dumps(trace), encoding="utf-8")
                return
            if "--replay" in command:
                calls.append("replay")
                artifact = {
                    "schema": "luminumbra.replay_roundtrip.v1", "passed": True, "diverged": False,
                    "engine_version": version, "replayed_engine_version": version,
                    "preset": "default", "seed": seed, "tick_count": 90, "ticks_replayed": 90,
                    "input_records": 90, "checkpoints_verified": 3, "start_world_hash": start,
                    "end_world_hash": end, "start_world_hash_match": True, "end_hash_match": True,
                }
                if failure == "divergence":
                    artifact["diverged"] = True
            else:
                mode = "--smoke" if historical else "--smoke-moving"
                self.assertIn(mode, command)
                calls.append(mode)
                fields = "terrain water entities wind weather aether aether_state scents ecology plants"
                fields += " components containers destruction trace_fields"
                if not historical:
                    fields += " regions creatures items pages"
                hashes = dict.fromkeys(fields.split(), "c" * 16)
                runs = [{"ok": True, "ticks_executed": 90, "world_hash": world,
                         "sub_hashes": dict(hashes, mesh=mesh)} for mesh in ("one", "two")]
                if failure == "sub-hash":
                    runs[1]["sub_hashes"]["water"] = "a" * 16
                if failure == "containers" and not historical:
                    runs[1]["sub_hashes"]["containers"] = "a" * 16
                if failure == "missing-containers" and not historical:
                    for row in runs:
                        del row["sub_hashes"]["containers"]
                artifact = {
                    "schema": "luminumbra.server_tick.v1", "passed": failure != "smoke",
                    "deterministic": True, "sub_hashes_match": True, "preset": "default",
                    "seed": seed, "ticks_requested": 90, "surface_radius": 4 if historical else 1,
                    "collision_radius": 2 if historical else 1, "world_hash": world,
                    "world_hash_replay": world, "runs": runs,
                    "effective_simulation": {"active_regions": not historical},
                }
            Path(command[-1]).write_text(json.dumps(artifact), encoding="utf-8")

        for failure in ("", "checkout", "stale", "boot", "ticks", "divergence",
                        "smoke", "sub-hash", "containers", "missing-containers", "schedule"):
            calls.clear()
            head = COMMIT[:12] + "b" * 28 if failure == "checkout" else COMMIT
            if failure == "stale":
                binary = dict(identity, git_sha="f" * 12)
            else:
                binary = identity
            outputs = [head.encode(), json.dumps(binary).encode()]
            with self.subTest(failure=failure), mock.patch.object(
                    subprocess, "check_output", side_effect=outputs), \
                    mock.patch.object(subprocess, "run", side_effect=run):
                if failure == "schedule":
                    with self.assertRaisesRegex(ValueError, "schedule checksum"):
                        gate.capture(Path(__file__), LANES[0], COMMIT)
                elif failure == "containers":
                    with self.assertRaisesRegex(gates.GateError, "shipping: smoke sub-hash"):
                        gate.capture(Path(__file__), LANES[0], COMMIT)
                elif failure == "missing-containers":
                    with self.assertRaisesRegex(gates.GateError, "shipping: missing simulation"):
                        gate.capture(Path(__file__), LANES[0], COMMIT)
                elif failure:
                    with self.assertRaises(gates.GateError):
                        gate.capture(Path(__file__), LANES[0], COMMIT)
                else:
                    captured = gate.capture(Path(__file__), LANES[0], COMMIT)
                    self.assertEqual(captured["historical"]["end_world_hash"], GOLDEN)
                    self.assertEqual(captured["shipping"]["authority_rules_revision"], 27)
                    self.assertEqual(calls, ["record", "replay", "--smoke",
                                             "record", "replay", "--smoke-moving"])


if __name__ == "__main__":
    unittest.main()
