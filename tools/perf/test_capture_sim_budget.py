#!/usr/bin/env python3
"""Capture command and evidence refusal tests; no engine or third-party modules needed."""

from __future__ import annotations

import copy
import contextlib
import io
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import capture_sim_budget as capture
from fixture_hash import fixture_hash
from test_fixture_hash import (ROOTED_REFERENCES, ESCAPING_REFERENCES,
                               directory_link, remove_directory_link)


def artifact() -> dict:
    return {
        "schema": "luminumbra.server_tick.v1", "preset": "default", "seed": "1337",
        "ticks_requested": 2, "passed": True,
        "runs": [{"ticks_executed": 2}, {"ticks_executed": 2}],
        "world_hash": "0123456789abcdef", "world_hash_replay": "0123456789abcdef",
        "effective_simulation": dict.fromkeys(
            capture.shipping_simulation_gates() + ("finite_hydrology", "weather_rain"), True),
        "sim_budget": {
            "schema": "luminumbra.sim_budget.v2", "work_replay_match": True,
            "stages": [{"name": name, "samples": 2, "work_total": 3,
                        "work_trace": [{"tick": 1, "work": 1}, {"tick": 2, "work": 2}],
                        "duration_ms": {"p50": 0.5, "p95": 0.95, "p99": 0.99, "maximum": 1.0}}
                        if name != "wind_weather" else
                        {"name": name, "samples": 0, "work_total": 0,
                         "work_trace": [], "duration_ms": None}
                       for name in capture.STAGES],
        },
    }


class SimBudgetCaptureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # This shipping document is read-only in these synthetic artifact cases.
        cls.shipping_gates = capture.shipping_simulation_gates()

    def setUp(self):
        # Keep the loader contracts live, including their deliberately changed
        # document. Other cases test validation against the same shipping gates.
        if self._testMethodName in (
                "test_artifact_reports_every_shipping_gate_and_all_on_passes",
                "test_new_shipping_gate_is_automatically_required"):
            return
        gates = mock.patch.object(capture, "shipping_simulation_gates", return_value=self.shipping_gates)
        gates.start()
        self.addCleanup(gates.stop)

    def test_invalid_selected_preset_refuses_before_launch_or_evidence(self):
        for preset in capture.PRESETS:
            for invalid in (None, b'{', b'{"schema_rev":6,"schema_rev":7}', b'[]',
                            b'{"generation_params":{"biomes":{"table":0}}}'):
                with self.subTest(preset=preset, invalid=invalid), tempfile.TemporaryDirectory() as temp:
                    root = Path(temp)
                    (root / "data/common").mkdir(parents=True)
                    presets = root / "worlds/atlas/presets"
                    presets.mkdir(parents=True)
                    for name in capture.PRESETS:
                        (presets / f"{name}.json").write_text('{}', encoding="utf-8")
                    path = presets / f"{preset}.json"
                    if invalid is None:
                        path.unlink()
                    else:
                        path.write_bytes(invalid)
                    binary = root / "server"
                    binary.write_bytes(b"synthetic server")
                    evidence = root / "evidence"
                    with mock.patch.object(capture, "__file__", str(root / "tools/perf/capture_sim_budget.py")), \
                            mock.patch("sys.argv", ["capture_sim_budget.py", "--binary", str(binary),
                                                   "--evidence-dir", str(evidence)]), \
                            mock.patch.object(capture.subprocess, "run") as launch, \
                            contextlib.redirect_stderr(io.StringIO()):
                        with self.assertRaises(SystemExit) as refused:
                            capture.main()
                        self.assertEqual(refused.exception.code, 1)
                        launch.assert_not_called()
                        self.assertFalse(evidence.exists())

    def test_capture_refuses_external_preset_references_before_launch(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "data/common").mkdir(parents=True)
            presets = root / "worlds/atlas/presets"
            presets.mkdir(parents=True)
            binary = root / "server"
            binary.write_bytes(b"synthetic server")
            evidence = root / "evidence"
            for reference in ROOTED_REFERENCES + ESCAPING_REFERENCES:
                (presets / "default.json").write_text(json.dumps({
                    "generation_params": {"biomes": {"table": reference}}}), encoding="utf-8")
                with self.subTest(reference=reference), \
                        mock.patch.object(capture, "__file__", str(root / "tools/perf/capture_sim_budget.py")), \
                        mock.patch("sys.argv", ["capture_sim_budget.py", "--binary", str(binary),
                                                "--evidence-dir", str(evidence)]), \
                        mock.patch.object(capture.subprocess, "run") as launch, \
                        contextlib.redirect_stderr(io.StringIO()) as error:
                    with self.assertRaises(SystemExit) as refused:
                        capture.main()
                    self.assertEqual(refused.exception.code, 1)
                    self.assertIn("fixture reference", error.getvalue())
                    launch.assert_not_called()
                    self.assertFalse(evidence.exists())

    def validate(self, data: dict) -> None:
        capture.validate_artifact(data, "default", "1337", 2)

    def test_artifact_reports_every_shipping_gate_and_all_on_passes(self):
        systems = json.loads((Path(__file__).resolve().parents[2] /
                              "data/common/systems.json").read_text(encoding="utf-8-sig"))
        expected = {name for name, value in systems["sim"].items()
                    if isinstance(value, dict) and "enabled" in value}
        self.assertEqual(set(capture.shipping_simulation_gates()), expected)
        self.assertEqual(set(artifact()["effective_simulation"]),
                         expected | {"finite_hydrology", "weather_rain"})
        self.validate(artifact())

    def test_gate_outside_original_subset_is_required(self):
        for value in (False, None, 1, "true"):
            data = artifact()
            data["effective_simulation"]["plant_growth"] = value
            with self.assertRaisesRegex(ValueError, "shipping simulation"):
                self.validate(data)
        data = artifact()
        del data["effective_simulation"]["reproduction"]
        with self.assertRaisesRegex(ValueError, "shipping simulation"):
            self.validate(data)

    def test_new_shipping_gate_is_automatically_required(self):
        path = Path(__file__).resolve().parents[2] / "data/common/systems.json"
        systems = json.loads(path.read_text(encoding="utf-8-sig"))
        data = artifact()
        systems["sim"]["future_system"] = {"enabled": True}
        with mock.patch.object(capture, "read_text", return_value=json.dumps(systems)):
            self.assertIn("future_system", capture.shipping_simulation_gates())
            with self.assertRaisesRegex(ValueError, "shipping simulation"):
                self.validate(data)
            data["effective_simulation"]["future_system"] = False
            with self.assertRaisesRegex(ValueError, "shipping simulation"):
                self.validate(data)
            data["effective_simulation"]["future_system"] = True
            self.validate(data)

    def test_shipping_activation_is_required(self):
        for field in artifact()["effective_simulation"]:
            data = artifact()
            data["effective_simulation"][field] = False
            with self.assertRaisesRegex(ValueError, "shipping simulation"):
                self.validate(data)
        data = artifact()
        del data["effective_simulation"]
        with self.assertRaisesRegex(ValueError, "shipping simulation"):
            self.validate(data)

    def test_unknown_object_keys_are_ignored(self) -> None:
        data = artifact()
        data["extension"] = 1
        data["sim_budget"]["extension"] = 1
        data["sim_budget"]["stages"][0]["extension"] = 1
        self.validate(data)
        # The combined path has its own complete trace; neither separate stage runs.
        stages = {stage["name"]: stage for stage in data["sim_budget"]["stages"]}
        for key in ("samples", "work_total", "work_trace", "duration_ms"):
            stages["wind_weather"][key] = copy.deepcopy(stages["wind"][key])
            for name in ("wind", "weather"):
                stages[name][key] = [] if key == "work_trace" else None if key == "duration_ms" else 0
        self.validate(data)
        stages["wind"]["samples"] = 2
        with self.assertRaises(ValueError):
            self.validate(data)

    def test_absent_corrupt_future_and_mismatched_replay_are_refused(self) -> None:
        for value in (None, {}, {"schema": "luminumbra.sim_budget.v1"},
                      {"schema": "luminumbra.sim_budget.v3"},
                      {**artifact()["sim_budget"], "work_replay_match": False}):
            with self.subTest(value=value):
                data = artifact()
                data["sim_budget"] = value
                with self.assertRaises(ValueError):
                    self.validate(data)
        data = artifact()
        data["world_hash_replay"] = "fedcba9876543210"
        with self.assertRaises(ValueError):
            self.validate(data)

    def test_invalid_world_hash_types_and_formats_are_refused(self) -> None:
        for value in (True, False, 1, 1234567890123456, ["0123456789abcdef"], [],
                      {}, None, "", "abc", "0123456789abcde", "0123456789abcdef0",
                      "0123456789abcdeg", "0123456789ABCDEF", "0123456789abcdef\n",
                      " 0123456789abcdef", "0x0123456789abcdef"):
            for fields in (("world_hash",), ("world_hash_replay",),
                           ("world_hash", "world_hash_replay")):
                with self.subTest(value=value, fields=fields):
                    data = artifact()
                    for field in fields:
                        data[field] = value
                    with self.assertRaises(ValueError):
                        self.validate(data)

    def test_missing_reordered_unknown_and_duplicate_stages_are_refused(self) -> None:
        original = artifact()["sim_budget"]["stages"]
        for stages in (original[:-1], list(reversed(original)),
                       original + [original[0]], [{**original[0], "name": "future"}] + original[1:]):
            with self.subTest(stages=stages):
                data = artifact()
                data["sim_budget"]["stages"] = stages
                with self.assertRaises(ValueError):
                    self.validate(data)

    def test_invalid_counts_coverage_and_timers_are_refused(self) -> None:
        bad_stages = []
        for field, values in (("samples", (0, 1, True, 2.0)),
                              ("work_total", (-1, True, 3.0, 4, 2**64))):
            for value in values:
                bad_stages.append({**artifact()["sim_budget"]["stages"][0], field: value})
        for value in (-1, True, 1.0, 2**64):
            stage = copy.deepcopy(artifact()["sim_budget"]["stages"][0])
            stage["work_trace"][0]["work"] = value
            bad_stages.append(stage)
        stage = copy.deepcopy(artifact()["sim_budget"]["stages"][0])
        stage["work_trace"][1]["tick"] = 1
        bad_stages.append(stage)
        for value in (None, -1, float("nan"), float("inf"), True, 2.0):
            stage = copy.deepcopy(artifact()["sim_budget"]["stages"][0])
            stage["duration_ms"]["p50"] = value
            bad_stages.append(stage)
        for stage in bad_stages:
            with self.subTest(stage=stage):
                data = artifact()
                data["sim_budget"]["stages"][0] = stage
                with self.assertRaises(ValueError):
                    self.validate(data)

    def test_empty_population_is_refused(self) -> None:
        data = artifact()
        plants = data["sim_budget"]["stages"][capture.STAGES.index("plants")]
        plants["work_total"] = 0
        for sample in plants["work_trace"]:
            sample["work"] = 0
        with self.assertRaises(ValueError):
            self.validate(data)

    def test_capture_command_pins_presets_population_audio_and_switch(self) -> None:
        self.assertEqual(capture.PRESETS, ("default", "mountains", "archipelago"))
        for preset in capture.PRESETS:
            argv = capture.command(Path("server"), Path("root"), Path("evidence.json"),
                                   preset, "1337", 3600, 1, 1)
            for flag in ("--smoke", "--no-audio", "--sim-budget", "--ecology-roster", "--planted-roster"):
                self.assertIn(flag, argv)
            self.assertEqual(argv[argv.index("--preset") + 1], preset)
            self.assertEqual(argv[argv.index("--ticks") + 1], "3600")
            self.assertEqual(argv[argv.index("--autosave-ticks") + 1], "30")
            self.assertEqual(argv[argv.index("--seed") + 1], "1337")

    def test_capture_uses_shipping_checkout_root_and_headless_fixture_hash(self) -> None:
        root = Path(capture.__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / "server"
            binary.write_bytes(b"synthetic server")
            evidence = Path(temporary) / "evidence"
            commands = []

            def run(argv, **kwargs):
                self.assertEqual(kwargs["cwd"], root)
                self.assertTrue(kwargs["check"])
                self.assertEqual(argv[argv.index("--root") + 1], str(root))
                data = artifact()
                data["preset"] = argv[argv.index("--preset") + 1]
                Path(argv[argv.index("--artifact") + 1]).write_text(json.dumps(data), encoding="utf-8")
                commands.append(argv)

            with mock.patch("sys.argv", ["capture_sim_budget.py", "--binary", str(binary),
                                         "--evidence-dir", str(evidence), "--ticks", "2"]), \
                    mock.patch.object(capture.subprocess, "check_output", side_effect=["a" * 40, ""]), \
                    mock.patch.object(capture.subprocess, "run", side_effect=run), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(capture.main(), 0)
            manifest = json.loads((evidence / "capture.json").read_text(encoding="utf-8"))
            self.assertEqual(manifest["fixture_hash"], capture.capture_fixture_hash(root))
            self.assertEqual(manifest["preset_hash"], fixture_hash(root / "worlds/atlas/presets",
                                                                  reference_root=root / "data"))
            self.assertEqual(manifest["seed"], "1337")
            self.assertEqual(manifest["surface_radius"], 1)
            self.assertEqual(manifest["collision_radius"], 1)
            self.assertEqual([run["command"] for run in manifest["runs"]], commands)
            self.assertEqual([run["preset"] for run in manifest["runs"]], list(capture.PRESETS))

    def test_shipping_capture_accepts_contained_dangling_optional_placement(self):
        systems = (Path(capture.__file__).resolve().parents[2] / "data/common/systems.json").read_bytes()
        hashes = []
        for dangling in (False, True):
            with self.subTest(dangling=dangling), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                common = root / "data/common"
                pool = common / "structures/cairn"
                pool.mkdir(parents=True)
                (common / "systems.json").write_bytes(systems)
                (pool / "cairn.json").write_text('{"weight":1}', encoding="utf-8")
                presets = root / "worlds/atlas/presets"
                presets.mkdir(parents=True)
                for preset in capture.PRESETS:
                    (presets / f"{preset}.json").write_text("{}", encoding="utf-8")
                binary = root / "synthetic-server"
                binary.write_bytes(b"synthetic server; never executed")
                evidence = root / "evidence"
                placement = pool / "placement.json"
                if dangling:
                    directory_link(placement, pool / "missing.json")
                try:
                    sample = artifact()

                    def run(argv, **kwargs):
                        self.assertEqual(kwargs["cwd"], root)
                        current = dict(sample, preset=argv[argv.index("--preset") + 1])
                        Path(argv[argv.index("--artifact") + 1]).write_text(json.dumps(current), encoding="utf-8")

                    # The executable result is synthetic; input traversal and
                    # pre/post-capture identities run on the real filesystem.
                    with mock.patch.object(capture, "__file__", str(root / "tools/perf/capture_sim_budget.py")), \
                            mock.patch("sys.argv", ["capture_sim_budget.py", "--binary", str(binary),
                                                   "--evidence-dir", str(evidence), "--ticks", "2"]), \
                            mock.patch.object(capture.subprocess, "check_output", side_effect=["a" * 40, ""]), \
                            mock.patch.object(capture.subprocess, "run", side_effect=run), \
                            contextlib.redirect_stdout(io.StringIO()):
                        self.assertEqual(capture.main(), 0)
                    manifest = json.loads((evidence / "capture.json").read_text(encoding="utf-8"))
                    self.assertEqual(manifest["fixture_hash"], capture.capture_fixture_hash(root))
                    self.assertEqual(manifest["preset_hash"], fixture_hash(presets, reference_root=root / "data"))
                    self.assertEqual([entry["preset"] for entry in manifest["runs"]], list(capture.PRESETS))
                    hashes.append((manifest["fixture_hash"], manifest["preset_hash"]))
                finally:
                    if dangling:
                        remove_directory_link(placement)
        self.assertEqual(hashes[0], hashes[1])

    def test_optional_placement_prepare_capture_and_hash_identities_agree(self):
        import prepare_server_comparison as comparison
        import test_prepare_server_comparison as comparison_tests

        identities = []
        for dangling in (False, True):
            with self.subTest(dangling=dangling), tempfile.TemporaryDirectory() as temporary:
                parent = Path(temporary).resolve()
                base, head = comparison_tests.ComparisonFixtureTest.comparison_checkouts(parent)
                pool = base / "data/common/structures/cairn"
                pool.mkdir(parents=True)
                (pool / "cairn.json").write_text('{"weight":1}', encoding="utf-8")
                placement = pool / "placement.json"
                if dangling:
                    directory_link(placement, pool / "missing.json")
                try:
                    receipt = parent / "preparation.json"
                    comparison.prepare(base, head, receipt)
                    records = json.loads(receipt.read_text(encoding="utf-8"))["runs"]
                    # Only process execution is synthetic. The preparation,
                    # copied files, hashes, manifest and validators are real.
                    sample = artifact()
                    captures = []
                    for checkout, record in zip((base, head), records):
                        root = checkout / "perf-common"
                        binary = parent / "synthetic-server"
                        binary.write_bytes(b"synthetic server; never executed")
                        evidence = checkout / "capture"
                        commands = []

                        def run(argv, **kwargs):
                            self.assertEqual(kwargs["cwd"], root)
                            self.assertEqual(argv[argv.index("--root") + 1], str(root))
                            current = dict(sample, preset=argv[argv.index("--preset") + 1])
                            Path(argv[argv.index("--artifact") + 1]).write_text(json.dumps(current), encoding="utf-8")
                            commands.append(argv)

                        with mock.patch.object(capture, "__file__", str(root / "tools/perf/capture_sim_budget.py")), \
                                mock.patch("sys.argv", ["capture_sim_budget.py", "--binary", str(binary),
                                                       "--evidence-dir", str(evidence), "--ticks", "2"]), \
                                mock.patch.object(capture.subprocess, "check_output", side_effect=["a" * 40, ""]), \
                                mock.patch.object(capture.subprocess, "run", side_effect=run), \
                                contextlib.redirect_stdout(io.StringIO()):
                            self.assertEqual(capture.main(), 0)
                        manifest = json.loads((evidence / "capture.json").read_text(encoding="utf-8"))
                        self.assertEqual(manifest["fixture_hash"],
                                         comparison.identity(root))
                        self.assertEqual(manifest["preset_hash"],
                                         fixture_hash(root / "worlds/atlas/presets", reference_root=root / "data"))
                        self.assertEqual(record["fixture_hash"], comparison.identity(root))
                        self.assertEqual([entry["command"] for entry in manifest["runs"]], commands)
                        self.assertEqual(len(commands), len(capture.PRESETS))
                        captures.append((manifest["fixture_hash"], manifest["preset_hash"], comparison.identity(root)))
                    self.assertEqual(captures[0], captures[1])
                    identities.append(captures[0])
                finally:
                    if dangling:
                        remove_directory_link(placement)
        self.assertEqual(identities[0], identities[1])

    def test_capture_refuses_fixture_changes_during_runs(self):
        systems = (Path(capture.__file__).resolve().parents[2] / "data/common/systems.json").read_bytes()
        data = artifact()
        for changed in ("data/common/value.json", "worlds/atlas/presets/default.json",
                        ".perf-controlled"):
            with self.subTest(changed=changed), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                (root / "data/common").mkdir(parents=True)
                (root / "data/common/systems.json").write_bytes(systems)
                presets = root / "worlds/atlas/presets"
                presets.mkdir(parents=True)
                for preset in capture.PRESETS:
                    (presets / f"{preset}.json").write_text("{}", encoding="utf-8")
                (root / changed).write_text('{}', encoding="utf-8")
                binary = root / "server"
                binary.write_bytes(b"synthetic server")
                evidence = root / "evidence"
                runs = []

                def run(argv, **kwargs):
                    current = dict(data, preset=argv[argv.index("--preset") + 1])
                    Path(argv[argv.index("--artifact") + 1]).write_text(json.dumps(current), encoding="utf-8")
                    runs.append(current["preset"])
                    if len(runs) == 2:
                        (root / changed).write_text('{"changed":1}', encoding="utf-8")

                with mock.patch.object(capture, "__file__", str(root / "tools/perf/capture_sim_budget.py")), \
                        mock.patch("sys.argv", ["capture_sim_budget.py", "--binary", str(binary),
                                               "--evidence-dir", str(evidence), "--ticks", "2"]), \
                        mock.patch.object(capture.subprocess, "check_output", side_effect=["a" * 40, ""]), \
                        mock.patch.object(capture.subprocess, "run", side_effect=run), \
                        contextlib.redirect_stdout(io.StringIO()), \
                        contextlib.redirect_stderr(io.StringIO()) as error, \
                        self.assertRaises(SystemExit) as refused:
                    capture.main()
                self.assertEqual(refused.exception.code, 1)
                self.assertIn("fixture hashes changed during capture", error.getvalue())
                self.assertEqual(runs, list(capture.PRESETS))
                self.assertFalse((evidence / "capture.json").exists())

    def test_ci_shipping_capture_pins_workload_and_requires_complete_budgets(self) -> None:
        root = Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        step = workflow.split("- name: Capture simulation budget evidence\n", 1)[1].split(
            "      - name:", 1)[0]
        capture_command = shlex.split(step.split("run: |", 1)[1].split(
            "python3 head/tools/perf/propose_sim_budgets.py", 1)[0].replace("\\\n", ""))
        self.assertEqual(capture_command[:2], ["python3", "head/tools/perf/capture_sim_budget.py"])
        for flag, value in (("--ticks", "600"), ("--seed", "1337"), ("--radius", "1"),
                            ("--collision-radius", "1")):
            self.assertEqual(capture_command[capture_command.index(flag) + 1], value)
        check_command = shlex.split(step.split(
            "python3 head/tools/perf/check_sim_budgets.py", 1)[1].split("||", 1)[0].replace("\\\n", ""))
        self.assertIn("head/tools/perf/baselines/sim-budgets.json", check_command)
        self.assertIn("--require-complete", check_command)


class SimBudgetNeutralityTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.shipping_gates = capture.shipping_simulation_gates()

    def setUp(self):
        # Like the artifact suite, this matrix never changes the shipping file.
        gates = mock.patch.object(capture, "shipping_simulation_gates", return_value=self.shipping_gates)
        gates.start()
        self.addCleanup(gates.stop)
        self.launch_envs = []

    def capture_run(self, evidence, *, enabled=True, mutate=None, fixture_changed=False):
        binary = evidence.parent / "server"
        binary.write_bytes(b"synthetic server; never executed")
        commands = []

        def launch(argv, **kwargs):
            self.assertEqual(kwargs["cwd"], Path(capture.__file__).resolve().parents[2])
            self.assertIs(kwargs["check"], True)
            self.assertEqual(kwargs["stderr"], subprocess.STDOUT)
            commands.append(argv)
            self.launch_envs.append(kwargs.get("env"))
            kwargs["stdout"].write(b"synthetic diagnostic\n")
            data = artifact()
            data["preset"] = argv[argv.index("--preset") + 1]
            if "--sim-budget" not in argv:
                del data["sim_budget"]
            if mutate:
                data = mutate(data, argv)
            if data is not None:
                path = Path(argv[argv.index("--artifact") + 1])
                path.write_text(json.dumps(data), encoding="utf-8")

        args = ["capture_sim_budget.py", "--binary", str(binary),
                "--evidence-dir", str(evidence), "--ticks", "2", "--seed", "1337",
                "--radius", "2", "--collision-radius", "3"]
        if enabled:
            args.append("--check-neutrality")
        with mock.patch("sys.argv", args), \
                mock.patch.object(capture, "capture_fixture_hash",
                                  side_effect=["a" * 64, ("c" if fixture_changed else "a") * 64]), \
                mock.patch.object(capture, "fixture_hash", return_value="b" * 64), \
                mock.patch.object(capture.subprocess, "check_output", side_effect=["d" * 40, ""]), \
                mock.patch.object(capture.subprocess, "run", side_effect=launch), \
                contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()) as error:
            try:
                code = capture.main()
            except SystemExit as exc:
                code = exc.code
        return code, commands, error.getvalue()

    def test_server_crash_reports_stay_out_of_checkout_and_evidence(self):
        # Each server start writes a crash-<pid>.txt header even on a clean run. Under the
        # default logs/crash, relative to the checkout working directory, qualification
        # refused the checkout as dirty; inside the capture directory it is an unexpected entry.
        root = Path(capture.__file__).resolve().parents[2]
        for enabled, inherited in ((False, None), (True, str(root / "logs" / "crash"))):
            with self.subTest(enabled=enabled, inherited=inherited), tempfile.TemporaryDirectory() as temp, \
                    mock.patch.dict(os.environ, {"LUMINUMBRA_CRASH_DIR": inherited} if inherited else {}):
                evidence = Path(temp).resolve() / "evidence"
                self.launch_envs = []
                code, commands, error = self.capture_run(evidence, enabled=enabled)
                self.assertEqual(code, 0, error)
                self.assertEqual(len(self.launch_envs), len(commands))
                for env in self.launch_envs:
                    self.assertIsNotNone(env, "server launched with the default crash directory")
                    crash = Path(env["LUMINUMBRA_CRASH_DIR"])
                    self.assertEqual(crash, evidence.parent / "evidence-crash")
                    self.assertFalse(crash.is_relative_to(root))
                    self.assertFalse(crash.is_relative_to(evidence))
                    self.assertEqual(env.get("PATH"), os.environ.get("PATH"))

    def test_binary_change_or_unreadable_binary_refuses_publication(self):
        for failure in ("replace", "missing", "unreadable"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                evidence = Path(temp).resolve() / "evidence"
                binary = evidence.parent / "server"
                original = os.open
                def mutate(data, argv):
                    if data["preset"] == capture.PRESETS[-1]:
                        if failure == "replace":
                            binary.write_bytes(b"replacement build")
                        elif failure == "missing":
                            binary.unlink()
                    return data
                def open_binary(path, *args, **kwargs):
                    if (failure == "unreadable" and Path(path).name == binary.name
                            and (evidence / (capture.PRESETS[-1] + ".json")).exists()):
                        raise PermissionError("binary unreadable")
                    return original(path, *args, **kwargs)
                with mock.patch.object(os, "open", open_binary):
                    code, _, error = self.capture_run(evidence, enabled=False, mutate=mutate)
                self.assertEqual(code, 1, error)
                self.assertFalse((evidence / "capture.json").exists())

    def test_source_state_handles_nul_paths_outputs_and_git_failure(self):
        from capture_identity import source_dirty
        cases = (("", False), ("?? generated-report.json\0", False),
                 ("?? build/report.json\0?? out/result.json\0", False),
                 ("?? src/a space\r\nquoted\".cpp\0", True),
                 ("?? CMakePresets.json\0", True), ("?? tools/new.py\0", True),
                 (" M README.md\0", True), ("R  build/report\0src/old.cpp\0", True))
        for status, expected in cases:
            git = mock.Mock(return_value=status)
            with self.subTest(status=status):
                self.assertEqual(source_dirty(git), expected)
                git.assert_called_once_with("status", "--porcelain", "--untracked-files=all", "-z")
        with self.assertRaises(subprocess.CalledProcessError):
            source_dirty(mock.Mock(side_effect=subprocess.CalledProcessError(1, ["git", "status"])))

    def test_git_executable_prefers_native_git_under_msys2(self):
        import capture_identity
        with tempfile.TemporaryDirectory() as temp:
            git_exe = Path(temp) / "Git" / "cmd" / "git.exe"
            git_exe.parent.mkdir(parents=True)
            git_exe.write_bytes(b"")
            with mock.patch.object(capture_identity.os, "name", "nt"), \
                    mock.patch.dict(capture_identity.os.environ,
                                    {"MSYSTEM": "UCRT64", "ProgramFiles": temp}, clear=True):
                self.assertEqual(capture_identity.git_executable(), str(git_exe))
            with mock.patch.object(capture_identity.os, "name", "nt"), \
                    mock.patch.dict(capture_identity.os.environ, {"ProgramFiles": temp}, clear=True):
                self.assertEqual(capture_identity.git_executable(), "git")

    def test_all_capture_identities_include_untracked_sources_with_two_git_processes(self):
        import active_region_scale as scale
        import capture_regional_cadence as regional
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = root / "server"
            binary.write_bytes(b"server")
            for consumer in ("simulation", "scale", "regional"):
                for state in ("clean", "tracked", "untracked", "generated"):
                    calls = []
                    def git(argv, **kwargs):
                        calls.append(argv)
                        if argv[1] == "rev-parse":
                            return "a" * 40
                        if state == "tracked":
                            return " M src/a.cpp\0"
                        if "--untracked-files=all" not in argv:
                            return ""
                        return {"untracked": "?? src/new.cpp\0",
                                "generated": "?? generated-report.json\0"}.get(state, "")
                    def runner(argv, **kwargs):
                        return subprocess.CompletedProcess(argv, 0, stdout=git(argv, **kwargs))
                    with self.subTest(consumer=consumer, state=state), \
                            mock.patch.object(capture.subprocess, "check_output", side_effect=git), \
                            mock.patch.object(scale, "resolved_fixture_hash", return_value="c" * 64), \
                            mock.patch.object(regional, "resolved_fixture_hash", return_value="c" * 64):
                        if consumer == "simulation":
                            # Exercise the same helper at its simulation caller
                            # through the capture's complete publication path.
                            evidence = root / (consumer + state)
                            with mock.patch("sys.argv", ["capture_sim_budget.py", "--binary", str(binary),
                                                       "--evidence-dir", str(evidence), "--ticks", "2"]), \
                                    mock.patch.object(capture, "capture_fixture_hash", return_value="c" * 64), \
                                    mock.patch.object(capture, "fixture_hash", return_value="c" * 64), \
                                    mock.patch.object(capture, "validate_artifact"), \
                                    mock.patch.object(capture, "read_text", return_value="{}"), \
                                    mock.patch.object(capture.subprocess, "run"), \
                                    contextlib.redirect_stdout(io.StringIO()):
                                self.assertEqual(capture.main(), 0)
                            identity = json.loads((evidence / "capture.json").read_text(encoding="utf-8"))
                        elif consumer == "scale":
                            identity = scale.measurement_identity(root, binary)
                        else:
                            identity = regional.identities(root, root, binary, runner)
                        self.assertEqual(identity["source_dirty"], state in ("tracked", "untracked"))
                        self.assertEqual(len(calls), 2)

    def test_neutrality_changes_only_telemetry_and_output_arguments(self):
        import sim_budget_io

        for enabled in (False, True):
            with self.subTest(enabled=enabled), tempfile.TemporaryDirectory() as temp:
                evidence = Path(temp).resolve() / "evidence"
                code, commands, error = self.capture_run(evidence, enabled=enabled)
                self.assertEqual(code, 0, error)
                self.assertEqual(len(commands), len(capture.PRESETS) * (2 if enabled else 1))
                manifest = json.loads((evidence / "capture.json").read_text(encoding="utf-8"))
                self.assertEqual(manifest["schema"], "luminumbra.sim_budget_capture.v1")
                self.assertEqual(sim_budget_io.load_capture(evidence)["manifest"], manifest)
                self.assertEqual([run["preset"] for run in manifest["runs"]], list(capture.PRESETS))
                for index, run in enumerate(manifest["runs"]):
                    traced = commands[index * (2 if enabled else 1)]
                    self.assertEqual(run["command"], traced)
                    self.assertEqual(run["artifact"], f"{run['preset']}.json")
                    self.assertEqual(traced, capture.command(
                        Path(temp).resolve() / "server", Path(capture.__file__).resolve().parents[2],
                        evidence / run["artifact"], run["preset"], "1337", 2, 2, 3))
                    paths = [evidence / run["artifact"]]
                    if enabled:
                        counterpart = run["telemetry_off"]
                        self.assertEqual(counterpart["artifact"], f"{run['preset']}-telemetry-off.json")
                        disabled = traced.copy()
                        disabled.remove("--sim-budget")
                        disabled[-1] = str(evidence / counterpart["artifact"])
                        self.assertEqual(counterpart["command"], disabled)
                        self.assertEqual(commands[index * 2 + 1], disabled)
                        paths.append(evidence / counterpart["artifact"])
                        self.assertNotIn("sim_budget", json.loads(paths[-1].read_text(encoding="utf-8")))
                    else:
                        self.assertNotIn("telemetry_off", run)
                    for path in paths:
                        self.assertTrue(path.is_file())
                        self.assertEqual(path.with_suffix(".log").read_bytes(), b"synthetic diagnostic\n")

    def test_neutrality_rejects_hash_or_gate_mismatch(self):
        self.assert_neutrality_mismatch(0, 7)

    def test_neutrality_rejects_invalid_smoke_identity(self):
        self.assert_neutrality_mismatch(7, 13)

    def test_neutrality_rejects_invalid_run_matrix(self):
        self.assert_neutrality_mismatch(13, 20)

    def assert_neutrality_mismatch(self, start, end):
        mutations = (
            {"world_hash": "fedcba9876543210"},
            {"world_hash_replay": "fedcba9876543210"},
            {"world_hash": "fedcba9876543210", "world_hash_replay": "fedcba9876543210"},
            {"effective_simulation": {**artifact()["effective_simulation"], "future_gate": True}},
            {"effective_simulation": {**artifact()["effective_simulation"], "plant_growth": False}},
            {"effective_simulation": {**artifact()["effective_simulation"], "plant_growth": 1}},
            {"effective_simulation": None},
            {"schema": "future"}, {"preset": "mountains"}, {"seed": "42"},
            {"passed": False}, {"ticks_requested": 1}, {"ticks_requested": True},
            *({"runs": runs} for runs in (None, [], [{"ticks_executed": 2}],
                [{"ticks_executed": 2}] * 3, [None, {}],
                [{"ticks_executed": 1}, {"ticks_executed": 2}],
                [{"ticks_executed": 2}, {"ticks_executed": True}]))
        )
        self.assertEqual(len(mutations), 20)
        for changes in mutations[start:end]:
            with self.subTest(changes=changes), tempfile.TemporaryDirectory() as temp:
                def mutate(data, argv):
                    if "--sim-budget" not in argv:
                        data.update(changes)
                    return data

                evidence = Path(temp).resolve() / "evidence"
                code, commands, error = self.capture_run(evidence, mutate=mutate)
                self.assertEqual(code, 1, error)
                self.assertEqual(len(commands), 2)
                self.assertFalse((evidence / "capture.json").exists())

    def test_neutrality_rejects_disabled_artifact_with_telemetry(self):
        for budget in (None, {}, artifact()["sim_budget"]):
            with self.subTest(budget=budget), tempfile.TemporaryDirectory() as temp:
                def mutate(data, argv):
                    if "--sim-budget" not in argv:
                        data["sim_budget"] = budget
                    return data

                evidence = Path(temp).resolve() / "evidence"
                code, _, error = self.capture_run(evidence, mutate=mutate)
                self.assertEqual(code, 1)
                self.assertIn("telemetry-disabled artifact contains sim_budget", error)
                self.assertFalse((evidence / "capture.json").exists())

    def test_failed_neutrality_does_not_publish_success_manifest(self):
        self.assert_failed_neutrality(("launch", "missing", "partial", "non-object", "unreadable"))

    def test_invalid_neutrality_does_not_publish_success_manifest(self):
        self.assert_failed_neutrality(("incomplete-trace", "invalid-trace", "invalid-gate-type",
                                       "fixture-change", "inside-checkout"))

    def assert_failed_neutrality(self, failures):
        for failure in failures:
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp:
                evidence = Path(temp).resolve() / "evidence"

                def mutate(data, argv):
                    if failure == "invalid-gate-type":
                        data["effective_simulation"]["future_gate"] = 1
                    # Fail on the final counterpart, after earlier pairs validated.
                    if data["preset"] == capture.PRESETS[-1] and "--sim-budget" not in argv:
                        if failure == "launch":
                            raise subprocess.CalledProcessError(1, argv)
                        if failure == "missing":
                            return None
                        if failure == "partial":
                            Path(argv[-1]).write_text('{', encoding="utf-8")
                            return None
                        if failure == "non-object":
                            return []
                    if "--sim-budget" in argv:
                        if failure == "incomplete-trace":
                            data["runs"][1]["ticks_executed"] = 1
                        if failure == "invalid-trace":
                            data["sim_budget"]["stages"][0]["work_trace"] = []
                    return data

                if failure == "inside-checkout":
                    with mock.patch.object(capture, "__file__", str(Path(temp).resolve() / "tools/perf/capture_sim_budget.py")):
                        code, commands, error = self.capture_run(evidence, mutate=mutate)
                    self.assertEqual(code, 2)
                    self.assertEqual(commands, [])
                    self.assertFalse(evidence.exists())
                    self.assertIn("outside the checkout", error)
                    continue
                original_read = capture.read_text

                def read(root, path, **kwargs):
                    if failure == "unreadable" and path.name == "archipelago-telemetry-off.json":
                        raise PermissionError("synthetic read failure")
                    return original_read(root, path, **kwargs)

                with mock.patch.object(capture, "read_text", side_effect=read):
                    code, commands, error = self.capture_run(
                        evidence, mutate=mutate, fixture_changed=failure == "fixture-change")
                self.assertEqual(code, 1, error)
                self.assertFalse((evidence / "capture.json").exists())
                self.assertTrue((evidence / "default.json").is_file())
                self.assertTrue((evidence / "default.log").is_file())
                self.assertTrue(commands)


if __name__ == "__main__":
    unittest.main()
