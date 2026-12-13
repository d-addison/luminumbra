#!/usr/bin/env python3
"""Offline native-smoke regressions; every launched client is a Python fixture."""

import ast
import contextlib
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_smoke as smoke
import validate_release_gates as gates


COMMIT = "0123456789abcdef0123456789abcdef01234567"
VERSION = "9.8.7"
WINDOWS_PLATFORM = {"system": "Windows", "release": "11", "machine": "AMD64"}


class FrameWriterContractTests(unittest.TestCase):
    def writer_paths(self):
        source = (smoke.ROOT / "src/luminumbra_client/rendering/CaptureVerdict.cpp").read_text(encoding="utf-8")
        evaluate = source.split("CaptureVerdictResult CaptureVerdict::evaluate() const {", 1)[1].split("\n}", 1)[0]
        entries = re.findall(r"records\.push_back\((\{.*?\})\);", evaluate, re.DOTALL)
        self.assertTrue(entries, "native writer frame initializer not found")
        entries_paths = []
        # The writer also assigns nullable bands through its record alias.
        assignments = re.findall(r'(?:record|records\.back\(\))\["([^"\n]+)"\]', evaluate)
        nested = re.findall(r'record\["([^"\n]+)"\]\s*=\s*(\{\s*\{.*?\}\s*\});', evaluate, re.DOTALL)
        for entry in entries:
            entry = "{" + entry + "," + ",".join('{"' + key + '",' + value + '}'
                                                 for key, value in nested) + "}"

            paths = set()
            stack = []
            for token in re.finditer(r'\{\s*"([^"]+)"\s*,|\{|\}', entry):
                if token.group() == "}":
                    stack.pop()
                else:
                    key = token.group(1)
                    if key is not None:
                        paths.add(tuple(item for item in stack if item is not None) + (key,))
                    stack.append(key)
            self.assertEqual(stack, [])
            paths.update((key,) for key in assignments)
            entries_paths.append(paths)
        paths = set.intersection(*entries_paths)
        self.assertIn(("frame_health_flags", "anomalous"), paths)
        return paths

    def test_parser_paths_exist_in_native_writer(self):
        self.assertLessEqual(set(gates.SMOKE_FRAME_PATHS), self.writer_paths())

    def test_raw_fixture_paths_exist_in_native_writer(self):
        # Inspect all literal frame keys, including mutations inside the subprocess
        # fixture string. Normalized report records intentionally keep flat flags.
        paths = self.writer_paths()
        fixtures = ("test_native_smoke.py", "test_validate_release_gates.py")

        def inspect_dict(node, prefix=()):
            for key, value in zip(node.keys, node.values):
                if isinstance(key, ast.Constant) and isinstance(key.value, str):
                    self.assertIn(prefix + (key.value,), paths)
                    if isinstance(value, ast.Dict):
                        inspect_dict(value, prefix + (key.value,))

        def inspect_tree(tree):
            for node in ast.walk(tree):
                if (isinstance(node, ast.Assign) and any(isinstance(target, ast.Name) and target.id == "FAKE"
                                                        for target in node.targets)):
                    inspect_tree(ast.parse(ast.literal_eval(node.value)))
                if isinstance(node, ast.FunctionDef) and node.name in ("sweep_verdict", "verdict"):
                    for literal in ast.walk(node):
                        if isinstance(literal, ast.Dict) and any(
                                isinstance(key, ast.Constant) and key.value == "simulation_tick" for key in literal.keys):
                            inspect_dict(literal)
                if isinstance(node, ast.Subscript):
                    chain = []
                    base = node
                    while isinstance(base, ast.Subscript):
                        chain.append(base.slice.value if isinstance(base.slice, ast.Constant) else None)
                        base = base.value
                    chain.reverse()
                    if "frame_records" in chain:
                        offset = chain.index("frame_records") + 2  # skip the array index
                        key_path = tuple(chain[offset:])
                        # A computed key (a loop variable) cannot be checked statically;
                        # every literal key path is still checked.
                        if key_path and all(isinstance(key, str) for key in key_path):
                            self.assertIn(key_path, paths)

        for fixture in fixtures:
            with self.subTest(fixture=fixture):
                inspect_tree(ast.parse((Path(__file__).parent / fixture).read_text(encoding="utf-8")))
        from test_validate_release_gates import verdict
        def check(value, prefix=()):
            for key, child in value.items():
                self.assertIn(prefix + (key,), paths)
                if isinstance(child, dict):
                    check(child, prefix + (key,))

        for raw in (sweep_verdict(), verdict()):
            for frame in raw["frame_records"]:
                check(frame)

    def test_validator_keys_match_native_writer(self):
        self.assertEqual(set(gates.FRAME_KEYS), {path[0] for path in self.writer_paths()})
        paths = {(key,) for key in gates.FRAME_KEYS}
        for parent, keys in (("frame_health_flags", gates.FRAME_HEALTH_FLAGS),
                             ("edge_black", gates.EDGE_BLACK_KEYS),
                             ("bright_specks", gates.BRIGHT_SPECK_KEYS),
                             ("horizon_glow", gates.HORIZON_GLOW_KEYS),
                             ("water_mesh_horizon", gates.WATER_MESH_KEYS)):
            paths.update((parent, key) for key in keys)
        paths.update(("edge_black", "touches", key) for key in gates.EDGE_TOUCH_KEYS)
        self.assertEqual(paths, self.writer_paths())
        source = (smoke.ROOT / "src/luminumbra_client/rendering/CaptureVerdict.cpp").read_text(encoding="utf-8")
        check = source.split("Json Check(", 1)[1].split("bool Clear(", 1)[0]
        self.assertEqual(set(re.findall(r'\{\s*"([^"\n]+)"\s*,', check)), gates.VERDICT_CHECK_KEYS)
        twilight = source.split("Json Twilight(", 1)[1].split("Json MoonNight(", 1)[0]
        self.assertEqual(set(re.findall(r'check\["([^"\n]+)"\]', twilight)), gates.TWILIGHT_EXTRA_KEYS)
        passage = twilight.split("passages.push_back(", 1)[1].split("if (!reason.empty())", 1)[0]
        self.assertEqual(set(re.findall(r'\{\s*"([^"\n]+)"\s*,', passage)), gates.TWILIGHT_PASSAGE_KEYS)
        weather = source.split("Json CrossingWeather(", 1)[1].split("std::string WeatherIneligibleReason", 1)[0]
        self.assertEqual(set(re.findall(r'\{\s*"([^"\n]+)"\s*,', weather)), gates.TWILIGHT_WEATHER_KEYS)
        moon = source.split("Json MoonNight(", 1)[1].split("void AppendBandChecks(", 1)[0]
        self.assertEqual(set(re.findall(r'check\["([^"\n]+)"\]', moon)), gates.MOON_NIGHT_EXTRA_KEYS)
        bands = source.split("void AppendBandChecks(", 1)[1].split("Json Churn(", 1)[0]
        for name, begin, end in (("predawn_glow", "if (glow_input)", "if (step_input)"),
                                  ("night_horizon_row_step", "if (step_input)", "if (bright_input)"),
                                  ("night_horizon_bright_band", "if (bright_input)", "if (water_input)"),
                                  ("water_above_horizon", 'auto check = water_check("water_above_horizon"',
                                   'checks.push_back(water_check("water_near_vertical"'),
                                  ("water_near_vertical", 'checks.push_back(water_check("water_near_vertical"', None)):
            body = bands.split(begin, 1)[1]
            if end:
                body = body.split(end, 1)[0]
            self.assertEqual(set(re.findall(r'check\["([^"\n]+)"\]', body)),
                             gates.OPTIONAL_CHECK_EXTRA_KEYS[name], name)
        report = source.split("const Json report{", 1)[1].split("return {report.dump()", 1)[0]
        self.assertEqual(set(re.findall(r'\{\s*"([^"\n]+)"\s*,', report)), gates.VERDICT_KEYS)
        check_ids = set(re.findall(r'Check\(\s*"([^"\n]+)"', source)) - {"run_complete"}
        defect_ids = set(re.findall(r'Check\(specks \? "([^"\n]+)" : "([^"\n]+)"', source)[0])
        water_ids = set(re.findall(r'water_check\("([^"\n]+)"', source))
        self.assertEqual(check_ids | defect_ids | water_ids,
                         gates.VERDICT_REQUIRED_CHECK_IDS["timelapse"] | gates.OPTIONAL_CHECK_EXTRA_KEYS.keys())
        self.assertEqual({"frame_health"} | defect_ids, gates.VERDICT_REQUIRED_CHECK_IDS["survey"])
        from test_validate_release_gates import verdict, RecordTests
        for fixture in (verdict(), sweep_verdict(), RecordTests.band_report()):
            frame_paths = set()
            def collect(value, prefix=()):
                for key, child in value.items():
                    frame_paths.add(prefix + (key,))
                    if isinstance(child, dict):
                        collect(child, prefix + (key,))
            collect(fixture["frame_records"][0])
            expected = self.writer_paths()
            for key in ("horizon_glow", "water_mesh_horizon"):
                if fixture["frame_records"][0][key] is None:
                    expected = {path for path in expected if len(path) == 1 or path[0] != key}
            self.assertEqual(frame_paths, expected)
            gates.validate_verdict(json.dumps(fixture).encode(), "fixture", VERSION, (COMMIT,))

    def test_real_nested_frames_are_normalized_and_malformed_frames_refused(self):
        frame = {"simulation_tick": 0, "sun_elevation_degrees": -90,
                 "frame_health_flags": {"anomalous": False}}
        raw = lambda frames: json.dumps({"frame_records": frames}).encode()
        self.assertEqual(gates.smoke_frame_records(raw([frame])), [
            {"simulation_tick": 0, "sun_elevation_degrees": -90, "anomalous": False}])
        for flags in (None, {}, {"anomalous": 0}, {"anomalous": "false"}, []):
            with self.subTest(flags=flags):
                self.assertEqual(gates.smoke_frame_records(raw([dict(frame, frame_health_flags=flags)])), [])
        for frames in ([], None, [None], [dict(frame, simulation_tick=-1)], [frame, frame],
                       [dict(frame, sun_elevation_degrees=91)], [frame] * 98):
            with self.subTest(frames=frames):
                self.assertEqual(gates.smoke_frame_records(raw(frames)), [])
        for payload in (b"", b"{", b'{}'):
            self.assertEqual(gates.smoke_frame_records(payload), [])
        self.assertEqual(gates.smoke_frame_records(raw([
            {"simulation_tick": 0, "sun_elevation_degrees": -90, "anomalous": False}])), [])


def sweep_verdict(version=VERSION, commit=COMMIT):
    """A 97-frame -90..90 degree sweep with the native writer's complete verdict structure.

    Built from the release validator's writer-complete fixture so the strict
    verdict validation (recomputed checks, twilight passages) accepts it.
    """
    import copy
    import test_validate_release_gates as release_fixture  # lazy: that module imports this one
    report = release_fixture.verdict(commit, version)
    template = report["frame_records"][0]
    report["frame_records"] = [dict(copy.deepcopy(template), simulation_tick=i * 60,
                                    sun_elevation_degrees=-90 + i * 180 / 96) for i in range(97)]
    release_fixture.derive_checks(report)
    return report


def smoke_record(version=VERSION, commit=COMMIT):
    identity = {"version": version, "numeric": version.split("-")[0], "git_sha": commit[:12]}
    report = {"schema": gates.SMOKE_SCHEMA, "gate": gates.GATE_IDS[-1], "version": version,
              "platform": dict(WINDOWS_PLATFORM),
              "commit": commit, "result": "pass", "failure": "", "time_budget_seconds": 1500,
              "elapsed_ms": 40, "client": {"name": "fixture.py", "sha256": "a" * 64, "size": 123,
                                            **identity}, "steps": []}
    raw = json.dumps(sweep_verdict(version, commit))
    for index, name in enumerate(gates.SMOKE_STEP_IDS):
        evidence = smoke.empty_evidence(index)
        evidence["shutdown"] = {"schema": "luminumbra.shutdown.v1", "complete": True, "jobs_drained": True}
        if index == 0:
            evidence.update(menu_captured=True, version_json=json.dumps(identity))
        elif index == 1:
            evidence["verdict_json"] = raw
        else:
            evidence["phase"] = {"schema": gates.SMOKE_PHASE_SCHEMA, "phase": "save" if index == 2 else "load",
                                 "world_hash": "a" * 16}
            if index == 2:
                evidence["phase"]["edited_chunk_ids"] = ["123"]
        report["steps"].append({"id": name, "status": "pass", "failure": "", "exit_code": 0,
                                "duration_ms": 10, "timeout_seconds": 360, "clean_quit": True, "evidence": evidence})
    report["frames"] = gates.smoke_frames(gates.smoke_frame_records(raw.encode()), smoke.hashlib.sha256(raw.encode()).hexdigest())
    return report


FAKE = """
import json, os, signal, sys, time
from pathlib import Path
args = sys.argv[1:]
def arg(key):
    return args[args.index(key) + 1]
def write(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value), encoding="utf-8")
config = json.loads(Path(CONFIG_PATH).read_text(encoding="utf-8"))
mode = config.get("mode", "pass")
if "--version-json" in args:
    if mode == "identity-hang":
        time.sleep(10)
    if mode == "identity-nonzero":
        sys.exit(7)
    if mode == "identity-abnormal":
        if os.name == "nt":
            os._exit(-1073741819)
        os.kill(os.getpid(), signal.SIGTERM)
    if mode == "identity-invalid":
        print('{')
        sys.exit(0)
    print(json.dumps({"version": "9.8.7-dev+0123456789ab", "numeric": "9.8.7", "git_sha": "0123456789ab"}))
    sys.exit(0)
artifact = Path(arg("--runtime-artifact-dir"))
step = artifact.parent.name
write(artifact / "argv.json", {"argv": args, "moon": os.environ.get("LUMIN_MOON"),
    "diagnostics": os.environ.get("LUMIN_CAPTURE_DIAGNOSTICS"), "visual": os.environ.get("LUMINUMBRA_VISUAL_SWEEP")})
if step == config.get("target", "boot-menu"):
    if mode == "hang":
        time.sleep(10)
    if mode == "crash":
        write(Path(arg("--crash-dir")) / "crash.dmp", {})
        sys.exit(7)
    if mode == "abnormal":
        if os.name == "nt":
            os._exit(-1073741819)
        os.kill(os.getpid(), signal.SIGTERM)
    if mode == "crash-zero":
        write(Path(arg("--crash-dir")) / "crash.dmp", {})
    if mode == "nonzero-exit":
        sys.exit(7)
write(artifact / "shutdown.json", {"schema": "luminumbra.shutdown.v1", "complete": mode != "unclean-shutdown", "jobs_drained": True})
if mode == "partial-shutdown":
    (artifact / "shutdown.json").write_text('{', encoding="utf-8")
if "--ui-screenshot" in args and mode != "missing-menu":
    dest = Path(arg("--ui-screenshot-dir")) / "ui-main_menu.ppm"
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(b"P6\\n1 1\\n255\\nabc")
if "--verdict-out" in args:
    verdict = config["verdict"]
    if mode == "unhealthy-frames":
        verdict["frame_records"][2]["frame_health_flags"]["anomalous"] = True
    if mode == "invalid-frames":
        verdict["frame_records"][2]["frame_health_flags"]["anomalous"] = 1
    if mode == "short-sweep":
        for frame in verdict["frame_records"]:
            frame["sun_elevation_degrees"] = 1
    if mode == "failed-verdict":
        verdict["verdict"] = "fail"
    if mode == "wrong-capture-size":
        for frame in verdict["frame_records"]:
            frame.update(analysis_width=1028, analysis_height=749)
    if mode == "missing-records":
        del verdict["frame_records"]
    if mode == "wrong-count":
        verdict["frames"] = 96
    if mode == "unordered-ticks":
        verdict["frame_records"][1]["simulation_tick"] = 0
    dest = Path(arg("--verdict-out"))
    if mode == "partial-verdict":
        dest.write_text('{', encoding="utf-8")
    elif mode == "nonfile-verdict":
        dest.mkdir()
    elif mode != "missing-verdict":
        write(dest, verdict)
if "--persistence-phase" in args:
    phase = arg("--persistence-phase")
    if mode == "missing-artifact" and phase == "save":
        sys.exit(0)
    session = Path(arg("--persistence-session-dir"))
    if phase == "save":
        write(session / "marker.json", {"saved": True})
    elif not (session / "marker.json").is_file():
        sys.exit(8)
    if phase == "load":
        saved = json.loads((artifact / "persistence-runtime-roundtrip-phase-save.json").read_text(encoding="utf-8"))
        assert saved["edited_chunk_ids"] == ["123"]
    data = {"schema": "luminumbra.persistence_runtime_roundtrip_phase.v1", "phase": phase,
            "world_hash": "b" * 16 if mode == "world-mismatch" and phase == "load" else "a" * 16}
    if phase == "save":
        data["edited_chunk_ids"] = ["123"]
    if mode == "empty-edits" and phase == "save":
        data["edited_chunk_ids"] = []
    if mode == "wrong-phase-schema":
        data["schema"] = "unknown"
    dest = artifact / ("persistence-runtime-roundtrip-phase-" + phase + ".json")
    write(dest, data)
    if mode == "partial-phase":
        dest.write_text('{', encoding="utf-8")
"""


class NativeSmokeTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.client = self.root / "fake client.py"
        self.client.write_text(FAKE.replace("CONFIG_PATH", repr(str(self.client.with_suffix(".json")))), encoding="utf-8")
        self.out = self.root / "smoke out"

    def run_fixture(self, mode="pass", target="boot-menu", **options):
        self.client.with_suffix(".json").write_text(json.dumps({"mode": mode, "target": target,
                                                               "verdict": sweep_verdict()}), encoding="utf-8")
        report = smoke.run_smoke(self.client, VERSION, COMMIT, self.out,
                                 client_launcher=[sys.executable, "-I", "-B"],
                                 platform_probe=lambda: dict(WINDOWS_PLATFORM), **options)
        data = (self.out / "smoke.json").read_bytes()
        self.assertEqual(json.loads(data), report)
        self.assertEqual(gates.validate_smoke_record(data, "fixture", VERSION, (COMMIT,)), report)
        return report

    def test_all_pass_and_real_flags(self):
        with mock.patch.dict(os.environ, {"LUMIN_CAPTURE_DIAGNOSTICS": "1", "LUMINUMBRA_VISUAL_SWEEP": "1"}):
            report = self.run_fixture()
        self.assertEqual(report["result"], "pass")
        self.assertEqual(report["platform"], WINDOWS_PLATFORM)
        self.assertEqual(report["client"]["version"], VERSION)
        for name in gates.SMOKE_STEP_IDS:
            observation = json.loads((self.out / name / "artifacts" / "argv.json").read_text(encoding="utf-8"))
            args = observation["argv"]
            for flag in ("--hidden-window", "--no-audio", "--hang-watchdog-seconds",
                         "--runtime-root", "--save-root", "--crash-dir"):
                self.assertIn(flag, args)
            self.assertEqual("--no-ui" in args, name != "boot-menu")
            self.assertEqual(observation["moon"], "1")
            self.assertIsNone(observation["diagnostics"])
            self.assertIsNone(observation["visual"])
        args = json.loads((self.out / gates.SMOKE_STEP_IDS[1] / "artifacts/argv.json").read_text(encoding="utf-8"))["argv"]
        for key, expected in (("--timelapse-frames", "97"), ("--timelapse-daystep", str(1 / 96)),
                              ("--timelapse-tod", "0"), ("--timelapse-ticks", "60"),
                              ("--timelapse-weather", "clear"), ("--readiness-timeout", "120")):
            self.assertEqual(args[args.index(key) + 1], expected)

    def test_wrong_capture_size_refuses_smoke_verdict(self):
        report = self.run_fixture("wrong-capture-size", gates.SMOKE_STEP_IDS[1])
        self.assertEqual(report["result"], "unhealthy-frames")
        self.assertEqual(report["steps"][1]["status"], "fail")
        self.assertTrue(all(step["status"] == "skipped" for step in report["steps"][2:]))

    def test_launch_uses_hashed_copy_after_original_replacement(self):
        original = self.client.read_bytes()
        library = self.root / "runtime.DLL"
        library.write_bytes(b"fixture runtime")
        real_invoke = smoke.invoke
        launches = []
        def replace_then_invoke(command, directory, timeout, env):
            if not launches:
                replacement = self.root / "replacement.py"
                replacement.write_text("raise RuntimeError('replaced original')", encoding="utf-8")
                replacement.replace(self.client)
                library.write_bytes(b"replaced runtime")
            launched = Path(command[3])
            self.assertNotEqual(launched, self.client)
            self.assertTrue(launched.is_relative_to(self.out))
            self.assertEqual(launched.read_bytes(), original)
            self.assertEqual((launched.parent / library.name).read_bytes(), b"fixture runtime")
            launches.append(launched)
            return real_invoke(command, directory, timeout, env)
        with mock.patch.object(smoke, "invoke", side_effect=replace_then_invoke):
            report = self.run_fixture()
        self.assertEqual(report["result"], "pass", report["failure"])
        self.assertEqual(len(launches), 5)
        self.assertEqual(len(set(launches)), 1)
        self.assertEqual(report["client"]["sha256"], smoke.hashlib.sha256(original).hexdigest())
        self.assertEqual(report["client"]["size"], len(original))

    def test_snapshot_refusals_never_launch(self):
        for case in ("empty-client", "directory-client", "empty-dll", "directory-dll", "existing-copy"):
            with self.subTest(case=case), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                client = root / "client.exe"
                client.write_bytes(b"fixture")
                out = root / "out"
                if case == "empty-client":
                    client.write_bytes(b"")
                elif case == "directory-client":
                    client.unlink()
                    client.mkdir()
                elif case == "empty-dll":
                    (root / "library.dll").write_bytes(b"")
                elif case == "directory-dll":
                    (root / "library.dll").mkdir()
                else:
                    (out / "client").mkdir(parents=True)
                    (out / "client" / client.name).write_bytes(b"previous")
                with mock.patch.object(smoke, "invoke") as launch:
                    report = smoke.run_smoke(client, VERSION, COMMIT, out,
                                             platform_probe=lambda: dict(WINDOWS_PLATFORM))
                launch.assert_not_called()
                self.assertEqual(report["result"], "internal-error")
                self.assertEqual(report["client"]["sha256"], "")
                self.assertTrue(all(step["exit_code"] is None for step in report["steps"]))
                if case == "existing-copy":
                    self.assertEqual((out / "client" / client.name).read_bytes(), b"previous")

    def test_copy_refuses_partial_growing_unreadable_and_unwritable_files(self):
        destination = self.root / "copy.py"
        info = os.stat(self.client)
        original = self.client.read_bytes()
        # Model size changes through the actual opened stream, without replacing
        # an open file (which Windows refuses).
        for data in (original[:-1], original + b"x"):
            @contextlib.contextmanager
            def opened(path):
                yield io.BytesIO(data), info
            with self.subTest(size=len(data)), mock.patch.object(gates, "open_regular_file", opened):
                with self.assertRaisesRegex(ValueError, "changed during copy|grew during copy"):
                    smoke.copy_runtime_file(self.client, destination, smoke.time.monotonic(), 10)
            destination.unlink()
        with mock.patch.object(gates, "open_regular_file", side_effect=PermissionError("unreadable")):
            with self.assertRaises(PermissionError):
                smoke.copy_runtime_file(self.client, destination, smoke.time.monotonic(), 10)
        with mock.patch.object(Path, "open", side_effect=PermissionError("unwritable")):
            with self.assertRaises(PermissionError):
                smoke.copy_runtime_file(self.client, destination, smoke.time.monotonic(), 10)
        target = mock.MagicMock()
        target.__enter__.return_value = target
        for failure in ("write", "flush"):
            target.write.side_effect = OSError("write failed") if failure == "write" else None
            target.__exit__.side_effect = OSError("flush failed") if failure == "flush" else None
            with self.subTest(failure=failure), mock.patch.object(Path, "open", return_value=target):
                with self.assertRaisesRegex(OSError, "failed"):
                    smoke.copy_runtime_file(self.client, destination, smoke.time.monotonic(), 10)
        target.__exit__.side_effect = None
        target.write.side_effect = None
        target.write.return_value = len(original) - 1
        with mock.patch.object(Path, "open", return_value=target):
            with self.assertRaisesRegex(ValueError, "partial runtime copy"):
                smoke.copy_runtime_file(self.client, destination, smoke.time.monotonic(), 10)
        self.assertFalse(destination.exists())

    def test_snapshot_scan_bound_and_deadlines(self):
        # The entry cap counts ignored files, so a non-DLL directory cannot
        # bypass the bound. Use names only; production never trusts DirEntry.stat.
        entries = [mock.Mock(name="entry") for _ in range(4097)]
        for entry in entries:
            entry.name = "ignored.txt"
        listing = mock.MagicMock()
        listing.__enter__.return_value = iter(entries)
        with mock.patch.object(smoke.os, "scandir", return_value=listing):
            with self.assertRaisesRegex(ValueError, "too many entries"):
                smoke.snapshot_client(self.client, self.root / "bounded", smoke.time.monotonic(), 10)
        for phase in ("scan", "dll"):
            destination = self.root / phase
            (self.root / "runtime.dll").write_bytes(b"runtime")
            def now():
                expired = (destination / self.client.name).exists() if phase == "scan" else (destination / "runtime.dll").exists()
                return 2 if expired else 0
            with self.subTest(phase=phase), mock.patch.object(smoke.time, "monotonic", side_effect=now):
                with self.assertRaisesRegex(TimeoutError, "exceeded time budget"):
                    smoke.snapshot_client(self.client, destination, 0, 1)

    def test_non_windows_probe_refuses_before_launch(self):
        self.client.with_suffix(".json").write_text(json.dumps({"verdict": sweep_verdict()}), encoding="utf-8")
        for system in ("Linux", "Darwin", "", "windows"):
            with self.subTest(system=system):
                self.out = self.root / ("platform-" + system)
                host = dict(WINDOWS_PLATFORM, system=system)
                report = smoke.run_smoke(self.client, VERSION, COMMIT, self.out,
                                         platform_probe=lambda: host,
                                         client_launcher=[sys.executable, "-I", "-B"])
                self.assertNotEqual(report["result"], "pass")
                self.assertEqual(report["platform"], host)
                self.assertIn("Windows", report["steps"][0]["evidence"]["internal_error"])
                self.assertTrue(all(step["exit_code"] is None for step in report["steps"]))
                self.assertFalse((self.out / "boot-menu").exists())
                with self.assertRaises(gates.GateError):
                    gates.validate_smoke_record((self.out / "smoke.json").read_bytes(), "fixture", VERSION, (COMMIT,))

    def test_missing_or_unreadable_platform_metadata_fails_before_launch(self):
        cases = (None, {}, "Windows", dict(WINDOWS_PLATFORM, release=""),
                 dict(WINDOWS_PLATFORM, machine=" "), dict(WINDOWS_PLATFORM, machine=None),
                 dict(WINDOWS_PLATFORM, release="x" * 257), dict(WINDOWS_PLATFORM, extra="unknown"))
        for index, host in enumerate(cases):
            with self.subTest(host=host):
                self.out = self.root / f"metadata-{index}"
                report = smoke.run_smoke(self.client, VERSION, COMMIT, self.out, platform_probe=lambda: host)
                self.assertEqual(report["result"], "internal-error")
                self.assertIn("platform", report["failure"])
                self.assertFalse((self.out / "boot-menu").exists())
                self.assertEqual(json.loads((self.out / "smoke.json").read_bytes()), report)
        probe = mock.Mock(side_effect=OSError("platform unavailable"))
        self.out = self.root / "probe-error"
        report = smoke.run_smoke(self.client, VERSION, COMMIT, self.out, platform_probe=probe)
        self.assertEqual(report["result"], "internal-error")
        self.assertIn("platform unavailable", report["failure"])
        self.assertFalse((self.out / "boot-menu").exists())

    def test_named_failures_write_structurally_valid_records_and_skip(self):
        cases = [("crash", "boot-menu", "crash"),
                 ("crash-zero", "boot-menu", "crash"), ("abnormal", "boot-menu", "crash"),
                 ("partial-shutdown", "boot-menu", "unclean-shutdown"), ("nonzero-exit", "boot-menu", "nonzero-exit"),
                 ("unclean-shutdown", "boot-menu", "unclean-shutdown"),
                 ("missing-menu", "boot-menu", "missing-artifact"),
                 ("unhealthy-frames", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("invalid-frames", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("partial-verdict", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("short-sweep", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("missing-verdict", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("missing-artifact", "save", "missing-artifact"),
                 ("world-mismatch", "reload", "world-mismatch")]
        cases.extend((mode, gates.SMOKE_STEP_IDS[1], "unhealthy-frames") for mode in (
            "failed-verdict", "missing-records", "wrong-count", "unordered-ticks", "nonfile-verdict"))
        cases.extend((mode, "save", "missing-artifact") for mode in (
            "empty-edits", "wrong-phase-schema", "partial-phase"))
        cases.extend((("identity-invalid", "boot-menu", "internal-error"),
                      ("identity-nonzero", "boot-menu", "nonzero-exit"),
                      ("identity-abnormal", "boot-menu", "crash")))
        for number, (mode, target, expected) in enumerate(cases):
            with self.subTest(mode=mode):
                self.out = self.root / f"case-{number}"
                report = self.run_fixture(mode, target)
                self.assertEqual(report["result"], expected)
                index = gates.SMOKE_STEP_IDS.index(target)
                self.assertEqual(report["steps"][index]["status"], "fail")
                self.assertTrue(all(step["status"] == "skipped" for step in report["steps"][index + 1:]))

    def test_timeout_kills_fake(self):
        report = self.run_fixture("hang", step_timeout_seconds=0.2)
        self.assertEqual(report["result"], "hang")

    def test_total_budget_exhaustion(self):
        # Force the actual process budget expiry, without depending on startup speed.
        report = self.run_fixture("identity-hang", time_budget_seconds=0.05)
        self.assertEqual(report["result"], "hang")

    def test_exhaustion_before_launch_records_hang(self):
        with mock.patch.object(smoke.time, "monotonic", side_effect=[0, 0, 2, 2, 2, 2, 2]), \
                mock.patch.object(smoke, "invoke", side_effect=AssertionError("must not launch")):
            report = self.run_fixture(time_budget_seconds=1)
        self.assertEqual(report["result"], "hang")
        self.assertIsNone(report["steps"][0]["exit_code"])

    def test_exhaustion_during_hash_records_hang(self):
        with mock.patch.object(smoke.time, "monotonic", side_effect=[0, 401, 401, 401]), \
                mock.patch.object(smoke, "invoke", side_effect=AssertionError("must not launch")):
            report = self.run_fixture(time_budget_seconds=400, step_timeout_seconds=1)
        self.assertEqual(report["result"], "hang")
        self.assertEqual(report["client"]["sha256"], "")

    def test_abnormal_exit_classification_both_platforms(self):
        for code in (-11, 0xC0000005):
            report = smoke_record()
            report["steps"][0]["exit_code"] = code
            self.assertEqual(gates.smoke_step_result(report, 0), "crash")

    def test_internal_error_writes_record(self):
        with mock.patch.object(smoke, "invoke", side_effect=OSError("fixture launch failed")):
            report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")
        self.assertIn("fixture launch failed", report["steps"][0]["evidence"]["internal_error"])

    def test_output_reuse_refused_and_missing_client_recorded(self):
        self.run_fixture()
        report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")
        self.assertIn("fresh", report["steps"][0]["evidence"]["internal_error"])
        self.out = self.root / "absent-client-output"
        self.client.unlink()
        report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")

    def test_registration_covers_native_smoke(self):
        sys.path.insert(0, str(smoke.ROOT / "tools/ci"))
        import ci_paths
        self.assertIn("tools/release/test_native_smoke.py", ci_paths.PYTHON_TESTS)
        self.assertIn("tools/release/native_smoke.py", ci_paths.PYTHON_MODULES)
        self.assertIn("tools/release/native_smoke.py", ci_paths.CI_ENTRYPOINTS)
        self.assertTrue(ci_paths.needs_cpp(".github/workflows/native-smoke.yml"))
        cmake = (smoke.ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('NAME NativeSmokeScriptContract', cmake)
        self.assertIn('"${CMAKE_CURRENT_SOURCE_DIR}/release/test_native_smoke.py"', cmake)

    def test_artifact_reader_refuses_nonfiles_and_changed_identity(self):
        with self.assertRaises((OSError, ValueError)):
            smoke.read_regular(self.root, 10)
        path = self.root / "artifact.json"
        path.write_bytes(b"12345678901")
        with self.assertRaisesRegex(ValueError, "exceeds limit"):
            smoke.read_regular(path, 10)
        with mock.patch.object(gates.os.path, "samestat", return_value=False), \
                self.assertRaisesRegex(ValueError, "identity changed"):
            smoke.read_regular(path, 100)
        with mock.patch.object(smoke.os.path, "lexists", return_value=True):
            report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")

    def test_dry_print_never_launches_client(self):
        with mock.patch.object(smoke, "invoke", side_effect=AssertionError("must not launch")), \
                contextlib.redirect_stdout(io.StringIO()) as output:
            smoke.run_smoke(self.client, VERSION, COMMIT, self.out, dry_print=True)
        self.assertEqual(len(output.getvalue().splitlines()), 4)
        self.assertFalse((self.out / "smoke.json").exists())

    def test_cli_validation_checks_expected_identity_and_result(self):
        self.run_fixture()
        for extra, expected in (([], 0), (["--commit", "f" * 40], 1)):
            with mock.patch.object(sys, "argv", ["native_smoke.py", "validate", str(self.out / "smoke.json"), *extra]), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(smoke.main(), expected)


if __name__ == "__main__":
    unittest.main()
