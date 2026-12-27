"""Contract and lifecycle checks; these do not qualify engine rendering."""
from __future__ import annotations

import argparse
import copy
import configparser
import importlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, MagicMock, patch

if sys.version_info >= (3, 11):  # tomllib is absent on the Python 3.10 floor
    import tomllib
sys.path.insert(0, str(Path(__file__).resolve().parent))

import build_tools
from common import atomic_json, canonical, digest, parse_json, read_json
from compare_exports import compare
from contracts import Refusal, graph_semantic_digest, project_path, validate_asset
from fixtures import asset, cases, graph, run
from mock_service import MockService

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS


class Contracts(unittest.TestCase):
    def blender_entry(self, filename, version):
        # Stub only the Blender boundary; execute the actual public entry point.
        bpy = MagicMock()
        bpy.app.version = version
        bpy.app.version_string = ".".join(map(str, version))
        bpy.app.background = True
        bpy.types.Operator = type("Operator", (), {})
        bpy.types.Panel = type("Panel", (), {})
        bpy.app.handlers.persistent = lambda function: function
        with patch.dict(sys.modules, {"bpy": bpy, "bpy.app": bpy.app,
                                     "bpy.app.handlers": bpy.app.handlers}):
            entry = runpy.run_path(str(Path(__file__).parent / filename))
        return bpy, entry

    def test_blender_fixture_exact_profile(self):
        for version in ((5, 2, 5), (5, 1, 0), (5, 2, 3), (5, 2, 4), (5, 2, 6), (5, 3, 0), (4, 5, 4)):
            with self.subTest(version=version), tempfile.TemporaryDirectory() as root:
                bpy, entry = self.blender_entry("blender_fixture.py", version)
                bpy.ops.object.select_all.side_effect = RuntimeError("qualified boundary")
                output = Path(root) / "outputs"
                argv = ["blender", "--", "--suite", "prop", "--output", str(output)]
                expected = "qualified boundary" if version == (5, 2, 5) else "expected exact 5.2.5 LTS profile"
                with patch.object(sys, "argv", argv), self.assertRaisesRegex(RuntimeError, expected):
                    entry["main"]()
                self.assertEqual(output.exists(), version == (5, 2, 5))
                self.assertEqual(bpy.ops.object.select_all.call_count, int(version == (5, 2, 5)))

    def test_blender_extension_exact_profile(self):
        for version in ((5, 2, 5), (5, 1, 0), (5, 2, 3), (5, 2, 4), (5, 2, 6), (5, 3, 0), (4, 5, 4)):
            with self.subTest(version=version):
                bpy, entry = self.blender_entry("extension/__init__.py", version)
                bpy.utils.register_class.side_effect = RuntimeError("qualified boundary")
                expected = "qualified boundary" if version == (5, 2, 5) else "pinned to Blender 5.2.5 LTS"
                with self.assertRaisesRegex(RuntimeError, expected):
                    entry["register"]()
                self.assertEqual(bpy.utils.register_class.call_count, int(version == (5, 2, 5)))
                bpy.app.timers.register.assert_not_called()

    def test_blender_extension_session_close_survives_broken_stdin(self):
        _, entry = self.blender_entry("extension/__init__.py", (5, 2, 5))
        for error in (None, BrokenPipeError("worker exited"), OSError("pipe failed"),
                      ValueError("pipe already closed")):
            for timeouts in range(4):
                with self.subTest(error=error, timeouts=timeouts):
                    session = object.__new__(entry["Session"])
                    session.process = Mock()
                    session.process.stdin.close.side_effect = error
                    session.process.wait.side_effect = [
                        subprocess.TimeoutExpired("worker", 0.3) for _ in range(timeouts)
                    ] + [0]
                    session.log = Mock()
                    if timeouts == 3:
                        with self.assertRaises(subprocess.TimeoutExpired):
                            session.close()
                    else:
                        session.close()
                    session.process.stdin.close.assert_called_once_with()
                    self.assertEqual(session.process.wait.call_count, min(timeouts + 1, 3))
                    for wait_call in session.process.wait.call_args_list:
                        self.assertEqual(wait_call.args, ())
                        self.assertEqual(wait_call.kwargs, {"timeout": 0.3})
                    self.assertEqual(session.process.terminate.call_count, int(timeouts >= 1))
                    self.assertEqual(session.process.kill.call_count, int(timeouts >= 2))
                    session.log.close.assert_called_once_with()

    def test_blender_extension_session_close_without_stdin(self):
        _, entry = self.blender_entry("extension/__init__.py", (5, 2, 5))
        session = object.__new__(entry["Session"])
        session.process = Mock(stdin=None)
        session.log = Mock()
        session.close()
        session.process.wait.assert_called_once_with(timeout=0.3)
        session.process.terminate.assert_not_called()
        session.process.kill.assert_not_called()
        session.log.close.assert_called_once_with()

    def test_blender_extension_session_close_closes_log_on_process_errors(self):
        _, entry = self.blender_entry("extension/__init__.py", (5, 2, 5))
        for stage in ("stdin", "wait", "terminate", "kill"):
            with self.subTest(stage=stage):
                session = object.__new__(entry["Session"])
                session.process = Mock()
                session.log = Mock()
                if stage == "stdin":
                    session.process.stdin.close.side_effect = RuntimeError("unexpected close failure")
                else:
                    if stage != "wait":
                        session.process.wait.side_effect = subprocess.TimeoutExpired("worker", 0.3)
                    getattr(session.process, stage).side_effect = RuntimeError("process cleanup failed")
                with self.assertRaises(RuntimeError):
                    session.close()
                session.log.close.assert_called_once_with()

    def test_blender_extension_stop_resets_session_when_close_fails(self):
        for error in (None, OSError("close failed"), ValueError("log closed"),
                      subprocess.TimeoutExpired("worker", 0.3)):
            with self.subTest(error=error):
                _, entry = self.blender_entry("extension/__init__.py", (5, 2, 5))
                # run_path returns a copy; mutate the globals used by the function.
                entry = entry["stop"].__globals__
                session = Mock()
                session.close.side_effect = error
                entry["_session"] = session
                if error is None:
                    entry["stop"]()
                else:
                    with self.assertRaises(type(error)):
                        entry["stop"]()
                self.assertIsNone(entry["_session"])
                entry["stop"]()
                session.close.assert_called_once_with()

    def test_blender_extension_unregister_completes_when_stop_fails(self):
        for error in (None, OSError("close failed"), subprocess.TimeoutExpired("worker", 0.3)):
            with self.subTest(error=error):
                bpy, entry = self.blender_entry("extension/__init__.py", (5, 2, 5))
                entry = entry["stop"].__globals__
                session = Mock()
                session.close.side_effect = error
                entry["_session"] = session
                bpy.app.timers.is_registered.return_value = True
                bpy.app.handlers.load_pre = [entry["file_changed"]]
                for name in ("python", "project", "source", "revision"):
                    setattr(bpy.types.Scene, "lum_mock_" + name, Mock())
                if error is None:
                    entry["unregister"]()
                else:
                    with self.assertRaises(type(error)):
                        entry["unregister"]()
                session.close.assert_called_once_with()
                bpy.app.timers.unregister.assert_called_once_with(entry["timer"])
                self.assertNotIn(entry["file_changed"], bpy.app.handlers.load_pre)
                for name in ("python", "project", "source", "revision"):
                    self.assertFalse(hasattr(bpy.types.Scene, "lum_mock_" + name))
                self.assertEqual(bpy.utils.unregister_class.call_count, len(entry["CLASSES"]))
                self.assertEqual([args.args[0] for args in bpy.utils.unregister_class.call_args_list],
                                 list(reversed(entry["CLASSES"])))
                self.assertIsNone(entry["_session"])

    def test_blender_extension_probe_exact_profile(self):
        for version in ((5, 2, 5), (5, 1, 0), (5, 2, 3), (5, 2, 4), (5, 2, 6), (5, 3, 0), (4, 5, 4)):
            with self.subTest(version=version), tempfile.TemporaryDirectory() as root:
                bpy, entry = self.blender_entry("blender_extension_probe.py", version)
                repos = bpy.context.preferences.extensions.repos
                repos.__bool__.return_value = False
                repos.new.side_effect = RuntimeError("qualified boundary")
                output = Path(root) / "outputs"
                argv = ["blender", "--", "--archive", str(Path(root) / "mock.zip"),
                        "--output", str(output), "--python", sys.executable]
                error = RuntimeError if version == (5, 2, 5) else AssertionError
                expected = "qualified boundary" if version == (5, 2, 5) else "exact Blender profile"
                with patch.object(sys, "argv", argv), self.assertRaisesRegex(error, expected):
                    entry["main"]()
                receipt = read_json(output / "extension-receipt.json")
                self.assertEqual(receipt["checks"], [{"check": "exact Blender profile",
                                                     "passed": version == (5, 2, 5)}])
                self.assertEqual(repos.new.call_count, int(version == (5, 2, 5)))
                bpy.ops.extensions.package_install_files.assert_not_called()

    @unittest.skipUnless(sys.version_info >= (3, 11), "tomllib needs Python 3.11")
    def test_blender_manifest_exact_profile(self):
        manifest = Path(__file__).parent / "extension/blender_manifest.toml"
        # These assertions inspect string fields; ConfigParser preserves the TOML
        # string literals without requiring Python 3.11's TOML parser.
        fields = configparser.ConfigParser(interpolation=None, delimiters=("=",), comment_prefixes=("#",))
        fields.optionxform = str
        fields.read_string("[manifest]\n" + manifest.read_text(encoding="utf-8"))
        value = {key: json.loads(fields["manifest"][key])
                 for key in ("blender_version_min", "blender_version_max")}
        self.assertEqual(value["blender_version_min"], "5.2.5")
        self.assertEqual(value["blender_version_max"], "5.2.6")

    def test_blender_identity_uses_52_exporter_paths(self):
        runner = importlib.import_module("run")
        for executable in ("blender.exe", "blender"):
            with self.subTest(executable=executable), tempfile.TemporaryDirectory() as root:
                root = Path(root)
                (root / executable).write_bytes(b"portable executable fixture")
                exporter = root / "5.2/scripts/addons_core/io_scene_gltf2"
                (exporter / "nested").mkdir(parents=True)
                files = [("nested/é.py", b"# nested source\n"), ("__init__.py", b"# exporter\n")]
                for name, content in files:
                    (exporter / name).write_bytes(content)
                (exporter / "ignored.txt").write_bytes(b"not Python")
                records = [{"path": name, "sha256": digest(content)} for name, content in sorted(files)]
                with patch.object(runner, "command", return_value={}):
                    identity = runner.identity(root)
                self.assertEqual(identity["exporter"]["files"], records)
                self.assertEqual(identity["exporter"]["count"], 2)
                self.assertEqual(identity["exporter"]["tree_sha256"], digest(canonical(records)))
                self.assertEqual(identity["blender"]["path"], str(root / executable))
                self.assertEqual(identity["blender"]["sha256"], digest(b"portable executable fixture"))
                self.assertFalse(identity["blender"]["executed"])

    def test_blender_packaging_uses_52_cli_path(self):
        runner = importlib.import_module("run")
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            blender_root = root / "portable Blender"
            cli = blender_root / "5.2/scripts/addons_core/bl_pkg/cli/blender_ext.py"
            cli.parent.mkdir(parents=True)
            cli.write_bytes(b"# packaging fixture\n")
            command = Mock(return_value={"returncode": 0})
            result = SimpleNamespace(testsRun=1, failures=[], errors=[], skipped=[], wasSuccessful=lambda: True)
            # The outer suite covers these tests; avoid recursive execution here.
            with patch.object(runner, "ROOT", root), patch.object(runner, "identity", return_value={}), \
                    patch.object(runner, "command", command), \
                    patch.object(unittest.TextTestRunner, "run", return_value=result), \
                    patch.dict(sys.modules, {"jsonschema": None}), \
                    patch.object(sys, "stdout", io.StringIO()), \
                    patch.object(sys, "argv", ["run.py", "--suite", "service", "--blender-root", str(blender_root)]):
                self.assertEqual(runner.main(), 0)
            command.assert_called_once()
            argv = command.call_args.args[0]
            self.assertEqual(argv[:4], [sys.executable, "-B", str(cli), "validate"])
            self.assertTrue(Path(argv[4]).is_file())
            latest = read_json(root / "evidence/latest.json")
            validation = read_json(Path(latest["report"]).parent / "extension-validation.json")
            self.assertEqual(validation["tool_sha256"], digest(b"# packaging fixture\n"))

    def test_valid_asset(self):
        validate_asset(asset())

    def test_refuse_unknown_required_schema(self):
        value = asset()
        value["required_schemas"] = ["game.unknown.v99"]
        with self.assertRaises(Refusal):
            validate_asset(value)

    def test_refuse_unknown_profile_and_fields(self):
        for key, value in (("profile", "production"), ("script", "os.execute")):
            doc = asset()
            doc[key] = value
            with self.assertRaises(Refusal):
                validate_asset(doc)

    def test_duplicate_identity_and_cycles(self):
        for mode in ("duplicate", "cycle", "missing"):
            doc = asset()
            if mode == "duplicate":
                doc["objects"].append(copy.deepcopy(doc["objects"][0]))
            else:
                doc["objects"][0]["parent"] = "fixture.root" if mode == "cycle" else "missing"
            with self.assertRaises(Refusal):
                validate_asset(doc)

    def test_new_instance_id_preserves_asset_identity(self):
        doc = asset()
        second = copy.deepcopy(doc["objects"][0])
        second["id"] = "fixture.second"
        doc["objects"].append(second)
        validate_asset(doc)

    def test_components_never_execute(self):
        doc = asset()
        doc["objects"][0]["components"] = [{"type": "game.battery.v1"}]
        with self.assertRaises(Refusal) as found:
            validate_asset(doc)
        self.assertEqual(found.exception.finding["rule_id"], "component.unregistered")

    def test_nonfinite_refused(self):
        doc = asset()
        doc["objects"][0]["transform"][0] = float("nan")
        with self.assertRaises(Refusal):
            validate_asset(doc)

    def test_optional_annotations_are_inert(self):
        doc = asset()
        doc["annotations"] = {"game.notes": {"script": "never execute"}}
        validate_asset(doc)

    def test_layout_only_graph_change(self):
        before = graph()
        after = copy.deepcopy(before)
        after["layout"]["sum"] = [500, 700]
        self.assertEqual(graph_semantic_digest(before), graph_semantic_digest(after))
        after["nodes"][0]["layout"] = "an actual semantic field"
        self.assertNotEqual(graph_semantic_digest(before), graph_semantic_digest(after))

    def test_graph_save_reload_preserves_ports_definitions_and_connections(self):
        before = graph()
        after = json.loads(canonical(before))
        self.assertEqual(before, after)
        for target in ("definitions", "connections"):
            after = copy.deepcopy(before)
            after[target].pop()
            self.assertNotEqual(graph_semantic_digest(before), graph_semantic_digest(after))

    def test_strict_json(self):
        with tempfile.TemporaryDirectory() as root:
            source = Path(root) / "bad.json"
            for text in ('{"x":1,"x":2}', '{"x":NaN}'):
                source.write_text(text, encoding="utf-8")
                with self.assertRaises(ValueError):
                    read_json(source)
                with self.assertRaises(ValueError):
                    parse_json(text.encode())

    def test_label_matches_schema(self):
        value = asset()
        value["objects"][0]["label"] = 123
        with self.assertRaises(Refusal):
            validate_asset(value)


class Service(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.token = "a" * 48
        atomic_json(self.root / "asset.json", asset())
        self.service = MockService(self.root, self.token)

    def tearDown(self):
        self.service.close()
        self.temp.cleanup()

    def call(self, op, **params):
        return self.service.request({"op": op, "params": params, "token": self.token})

    def submit(self):
        return self.call("build", source="asset.json", revision=1)["job_id"]

    def finish(self, job_id):
        for _ in range(3):
            result = self.call("job.status", job_id=job_id)
        self.assertEqual(result["status"], "succeeded", result)
        return result

    def test_capabilities_never_claim_native_support(self):
        caps = self.call("capabilities")
        self.assertEqual(caps["mode"], "MOCK")
        self.assertFalse(caps["engine_preview"])
        self.assertEqual(self.call("registry")["components"], [])

    def test_invalid_token_and_operation(self):
        with self.assertRaises(Refusal):
            self.service.request({"token": "wrong", "op": "build"})
        with self.assertRaises(Refusal):
            self.call("python.exec", code="anything")

    def test_one_service_owner(self):
        with self.assertRaises(Refusal):
            MockService(self.root, self.token)

    def test_recovery_error_releases_project_lock(self):
        self.service.close()
        with patch.object(MockService, "_recover", side_effect=ValueError("corrupt receipt")):
            with self.assertRaises(ValueError):
                MockService(self.root, self.token)
        self.service = MockService(self.root, self.token)

    def test_mock_state_cannot_be_a_dependency(self):
        value = asset()
        path = self.service.root / "reserved.json"
        atomic_json(path, {})
        value["dependencies"] = [".mock-author/reserved.json"]
        atomic_json(self.root / "asset.json", value)
        with self.assertRaises(Refusal) as found:
            self.submit()
        self.assertEqual(found.exception.finding["rule_id"], "path.reserved")
        if os.name != "nt":
            (self.root / "alias.json").symlink_to(path)
            value["dependencies"] = ["alias.json"]
            atomic_json(self.root / "asset.json", value)
            with self.assertRaises(Refusal) as found:
                self.submit()
            self.assertEqual(found.exception.finding["rule_id"], "path.reserved")

    def test_atomic_publish_and_repeat_identity(self):
        first = self.submit()
        self.assertIsNone(self.service.current())
        receipt = self.finish(first)
        self.assertEqual(self.service.current()["job_id"], first)
        second = self.submit()
        self.assertEqual(self.service.current()["job_id"], first)
        self.assertEqual(receipt["build_identity"], self.finish(second)["build_identity"])

    def test_cancellation_at_every_phase_preserves_valid_generation(self):
        first = self.submit()
        self.finish(first)
        for steps in (0, 1, 2):
            job = self.submit()
            for _ in range(steps):
                self.call("job.status", job_id=job)
            self.assertEqual(self.call("job.cancel", job_id=job)["status"], "cancelled")
            self.assertEqual(self.call("job.status", job_id=job)["status"], "cancelled")
            self.assertEqual(self.service.current()["job_id"], first)

    def test_stale_source_even_without_revision_bump(self):
        first = self.submit()
        self.finish(first)
        job = self.submit()
        source = asset()
        source["objects"][0]["transform"][12] = 17
        atomic_json(self.root / "asset.json", source)
        self.assertEqual(self.call("job.status", job_id=job)["status"], "stale")
        self.assertEqual(self.service.current()["job_id"], first)

    def test_revision_mismatch(self):
        with self.assertRaises(Refusal):
            self.call("build", source="asset.json", revision=0)

    def test_changed_dependency(self):
        (self.root / "mesh.glb").write_bytes(b"synthetic")
        source = asset()
        source["dependencies"] = ["mesh.glb"]
        atomic_json(self.root / "asset.json", source)
        first = self.submit()
        self.finish(first)
        job = self.submit()
        (self.root / "mesh.glb").write_bytes(b"changed")
        self.assertEqual(self.call("job.status", job_id=job)["status"], "stale")
        self.assertEqual(self.service.current()["job_id"], first)

    def test_invalid_new_export_preserves_valid_generation(self):
        first = self.submit()
        self.finish(first)
        source = asset()
        source["required_schemas"] = ["unregistered"]
        atomic_json(self.root / "asset.json", source)
        with self.assertRaises(Refusal):
            self.submit()
        self.assertEqual(self.service.current()["job_id"], first)

    def test_output_corruption_preserves_valid_generation(self):
        first = self.submit()
        self.finish(first)
        job = self.submit()
        self.call("job.status", job_id=job)
        self.call("job.status", job_id=job)
        candidate = self.service.root / "jobs" / job / "outputs" / "snapshot.mock.json"
        candidate.write_bytes(b"corrupt")
        self.assertEqual(self.call("job.status", job_id=job)["status"], "failed")
        self.assertEqual(self.service.current()["job_id"], first)

    def test_hold_old_generation_and_stale_camera(self):
        first = self.submit()
        self.finish(first)
        preview = self.call("preview.open", job_id=first)["preview_id"]
        second = self.submit()
        self.finish(second)
        frame = self.call("preview.frame", preview_id=preview)
        self.assertEqual(frame["job_id"], first)
        self.assertIsNone(frame["depth"])
        self.assertFalse(frame["rendered"])
        self.call("preview.update", preview_id=preview, camera_revision=3)
        with self.assertRaises(Refusal):
            self.call("preview.update", preview_id=preview, camera_revision=2)
        self.assertEqual(self.call("preview.reset", preview_id=preview)["epoch"], 1)
        self.call("preview.close", preview_id=preview)
        with self.assertRaises(Refusal):
            self.call("preview.frame", preview_id=preview)

    def test_input_snapshot_corruption_refused(self):
        job = self.submit()
        self.call("job.status", job_id=job)
        directory = self.service.root / "jobs" / job / "inputs"
        next(directory.iterdir()).write_bytes(b"corrupted immutable input")
        result = self.call("job.status", job_id=job)
        self.assertEqual(result["status"], "failed")
        self.assertEqual(result["findings"][0]["rule_id"], "input.corrupt")
        self.assertIsNone(self.service.current())

    def test_multiple_preview_isolation(self):
        job = self.submit()
        self.finish(job)
        a = self.call("preview.open", job_id=job)["preview_id"]
        b = self.call("preview.open", job_id=job)["preview_id"]
        self.call("preview.update", preview_id=a, camera_revision=2)
        self.assertEqual(self.call("preview.frame", preview_id=b)["camera_revision"], 0)

    def test_recover_crash_before_publication(self):
        first = self.submit()
        self.finish(first)
        job = self.submit()
        self.service.lock.close()  # Simulate OS dropping process-owned lock.
        self.service.closed = True
        self.service = MockService(self.root, self.token)
        self.assertEqual(self.call("job.status", job_id=job)["status"], "failed")
        self.assertEqual(self.service.current()["job_id"], first)

    def test_recover_crash_after_pointer_commit(self):
        job = self.submit()
        self.call("job.status", job_id=job)
        self.call("job.status", job_id=job)
        real_atomic = atomic_json
        def crash_after_commit(path, value):
            real_atomic(path, value)
            if Path(path).name == "current.json":
                raise SystemExit("simulated crash")
        with patch("mock_service.atomic_json", crash_after_commit):
            with self.assertRaises(SystemExit):
                self.call("job.status", job_id=job)
        self.service.lock.close()
        self.service.closed = True
        self.service = MockService(self.root, self.token)
        self.assertEqual(self.call("job.status", job_id=job)["status"], "succeeded")

    def test_shutdown_cancels_owned_jobs(self):
        job = self.submit()
        self.service.close()
        receipt = read_json(self.service.root / "jobs" / job / "receipt.json")
        self.assertEqual(receipt["status"], "cancelled")

    def test_path_escape_and_symlink(self):
        for path in ("../asset.json", "/etc/passwd", "C:/outside", "..\\outside"):
            with self.assertRaises(Refusal):
                project_path(self.root, path)
        if os.name != "nt":
            (self.root / "escape").symlink_to("/etc/passwd")
            with self.assertRaises(Refusal):
                project_path(self.root, "escape")

    def test_stdio_crash_recovery(self):
        self.service.close()
        env = {**os.environ, "LUMINUMBRA_MOCK_TOKEN": self.token}
        with subprocess.Popen([sys.executable, str(Path(__file__).with_name("mock_service.py")),
                               "--project", str(self.root)], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="strict", env=env) as process:
            try:
                process.stdin.write(json.dumps({"token": self.token, "op": "build",
                                                "params": {"source": "asset.json", "revision": 1}}) + "\n")
                process.stdin.flush()
                result = json.loads(process.stdout.readline())
                self.assertTrue(result["ok"], result)
                job = result["result"]["job_id"]
            finally:
                process.terminate()  # Only our isolated child; no external process discovery.
                process.wait(timeout=HANG_GUARD_SECONDS)
        self.service = MockService(self.root, self.token)
        self.assertEqual(self.call("job.status", job_id=job)["status"], "failed")


class ImporterEvidence(unittest.TestCase):
    def test_export_comparison_reads_serialized_glbs(self):
        with tempfile.TemporaryDirectory() as root:
            run(root)
            result = compare(Path(root) / "clean_static.glb", Path(root) / "clean_static.repeat.glb")
            self.assertTrue(result["exact_bytes_equal"])
            self.assertTrue(result["canonical_document_and_buffer_equal"])
            different = compare(Path(root) / "clean_static.glb", Path(root) / "transformed_instances_unknown_schema.glb")
            self.assertFalse(different["canonical_document_and_buffer_equal"])

    def test_fixture_findings_and_repeatability(self):
        with tempfile.TemporaryDirectory() as root:
            records = {item["fixture"]: item for item in run(root)}
        for name in ("transformed_instances_unknown_schema", "child_before_parent", "matrix_joint_bind", "step_animation", "cubicspline_animation"):
            # Record the selected validator's findings, including future fixes.
            # An accepted unsupported asset is evidence, never a success criterion.
            self.assertIsInstance(records[name]["findings"], list)
            self.assertTrue(records[name]["exact_repeat"])
        self.assertEqual(records["unknown_required_extension"]["findings"][0]["rule_id"], "extension.unsupported")

    def test_standalone_tool_build_private_basisu_root_and_dependency_staging(self):
        probes_dir = Path(__file__).parent
        repo_root = probes_dir.parents[3]
        cmake = (probes_dir / "tool_build/CMakeLists.txt").read_text(encoding="utf-8")
        basisu = (probes_dir / "tool_build/basisu.cmake").read_text(encoding="utf-8")
        builder = (probes_dir / "build_tools.py").read_text(encoding="utf-8")
        git_lock = dict(
            line.split("=", 1)
            for line in (repo_root / "tools/ci/image/git.lock").read_text(encoding="utf-8").splitlines()
            if "=" in line
        )
        self.assertNotIn("ExternalProject_Add", cmake)
        self.assertNotIn("LUMINUMBRA_ENGINE_ONLY", cmake)
        self.assertIn("LANGUAGES C CXX", cmake)
        self.assertIn("AuthoringProcessorLinks", cmake)
        # Never scavenge BasisU sources from another build directory.
        self.assertNotIn("${ENGINE_SOURCE}/build", basisu)
        self.assertIn('set(_probe_basisu_root "${CMAKE_BINARY_DIR}/basisu-source-root")', basisu)
        self.assertIn("init", basisu)
        self.assertIn("download", basisu)
        self.assertIn("verify", basisu)
        self.assertLess(basisu.index("if(LUMINUMBRA_BASISU_PACK)"),
                        basisu.index("elseif(FETCHCONTENT_FULLY_DISCONNECTED)"))
        self.assertIn("basisu_transcoder", basisu)
        self.assertIn("basisu_encoder", basisu)
        # build_tools.py stages GLM and JSON consistently with tool_build/CMakeLists.txt and git.lock.
        self.assertIn(git_lock["glm"], builder)
        self.assertIn(git_lock["nlohmann_json"], builder)
        self.assertIn("LUMINUMBRA_BASISU_PACK", builder)
        self.assertIn("AuthoringProcessorLinks", builder)
        self.assertIn("nlohmann/json.hpp", cmake)
        self.assertIn("glm/glm.hpp", cmake)
        for source in (
            "tools/asset_processor.cpp",
            "tools/ActionCompression.cpp",
            "tools/morph_asset_processor.cpp",
            "src/luminumbra_common/animation/ActionSet.cpp",
            "src/luminumbra_common/animation/AnimationRuntime.cpp",
            "src/luminumbra_common/animation/BodyPose.cpp",
            "src/luminumbra_common/animation/BodyRootPath.cpp",
            "src/luminumbra_common/animation/MorphMesh.cpp",
            "src/luminumbra_common/animation/BodyPalette.cpp",
            "src/luminumbra_common/animation/RigCompanion.cpp",
            "src/luminumbra_common/materials/PhysicalMaterial.cpp",
            "src/luminumbra_common/core/FilesystemPath.cpp",
            "tools/kit/KitFinish.cpp",
            "tools/kit/KitLibrary.cpp",
            "tools/kit/KitTextures.cpp",
            "tools/kit/KitMeshCodec.cpp",
            "tools/kit/KitLod.cpp",
            "tools/kit/KitLodManifest.cpp",
            "tools/kit/KitLodDeviation.cpp",
            "src/luminumbra_client/rendering/static_scene/MaterialLibrary.cpp",
            "src/luminumbra_client/rendering/kit/AtlasTexture.cpp",
            "src/luminumbra_client/rendering/kit/KitTexture.cpp",
            "src/luminumbra_common/authoring/PrefabDigest.cpp",
            "src/luminumbra_client/app/WorldContentKit.cpp",
            "src/luminumbra_common/destruction/FractureSet.cpp",
            "src/luminumbra_common/authoring/VariationSet.cpp",
        ):
            with self.subTest(source=source):
                self.assertIn(source, cmake)

        # Exercise the real dependency_source.py ownership lifecycle against an existing
        # CMake binary directory (old behavior refuses; private root init + download + verify succeeds).
        import importlib.util
        import zlib
        dep_spec = importlib.util.spec_from_file_location(
            "_probe_dep_source", repo_root / "tools/ci/dependency_source.py")
        dep = importlib.util.module_from_spec(dep_spec)
        dep_spec.loader.exec_module(dep)

        def write_git_object(repo: Path, kind: str, payload: bytes) -> str:
            raw = f"{kind} {len(payload)}\0".encode("ascii") + payload
            oid = dep.hashlib.sha1(raw).hexdigest()
            obj = repo / ".git/objects" / oid[:2] / oid[2:]
            obj.parent.mkdir(parents=True, exist_ok=True)
            obj.write_bytes(zlib.compress(raw))
            return oid

        with tempfile.TemporaryDirectory(prefix="probe-basisu-root-") as tmp:
            root = Path(tmp).resolve()
            repo = root / "repo"
            repo.mkdir()
            dep.git(repo, "init", "--template=")
            before, after = b"old\n", b"new\n"
            blob = write_git_object(repo, "blob", before)
            tree = write_git_object(repo, "tree", b"100644 file.txt\0" + bytes.fromhex(blob))
            commit = write_git_object(repo, "commit", (
                f"tree {tree}\nauthor Fixture <fixture@example.invalid> 1 +0000\n"
                "committer Fixture <fixture@example.invalid> 1 +0000\n\nfixture\n").encode("ascii"))
            (repo / ".git/HEAD").write_bytes((commit + "\n").encode("ascii"))
            dep.git(repo, "pack-objects", "--all", str(root / "offline"))
            pack, = root.glob("offline-*.pack")
            change = b"--- a/file.txt\n+++ b/file.txt\n@@ -1 +1 @@\n-old\n+new\n"
            patch_file = root / "fixture.patch"
            patch_file.write_bytes(change)
            pin = dep.BASISU._replace(
                revision=commit, tree=tree, patch_sha=dep.digest(change), patch_size=len(change),
                file_count=1, source_bytes=len(before), executable_count=0)
            manifest = root / "manifest.json"
            manifest.write_bytes(dep.encoded(dict(
                schema=1, tree=tree, revision=commit, patch_sha256=pin.patch_sha,
                source_identity=pin.source_id, file_count=1, pristine_bytes=len(before),
                patched_bytes=len(after),
                files={"file.txt": dict(mode="100644", blob=blob, size=len(before),
                                        patched_size=len(after),
                                        pristine_sha256=dep.digest(before),
                                        patched_sha256=dep.digest(after))})))
            spec = dep.Specification(manifest, patch_file, pin)

            cmake_binary_dir = root / "cmake-build"
            cmake_binary_dir.mkdir()
            # Old behavior: downloading directly into already-created CMAKE_BINARY_DIR refuses.
            with self.assertRaises((dep.Refusal, OSError)):
                dep.Workspace(cmake_binary_dir, spec).download(pack)
            with self.assertRaises(dep.Refusal):
                dep.Workspace(cmake_binary_dir, spec).initialize()

            # New behavior: initialize private root once, then download (pack) and verify.
            private_root = cmake_binary_dir / "basisu-source-root"
            workspace = dep.Workspace(private_root, spec)
            workspace.initialize()
            workspace.download(pack)
            workspace.verify()
            # Re-configure reuses the verified private root even when fully disconnected.
            workspace.preflight(True)
            workspace.verify()
            self.assertEqual((workspace.source / "file.txt").read_bytes(), after)


class BuildToolsGuards(unittest.TestCase):
    """build_tools.py: one limit for the whole build, early input checks, selectable source commit."""

    def git(self, repo, *args):
        return subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True, text=True,
                              encoding="utf-8", timeout=60).stdout.strip()

    def make_source(self, root, with_actions):
        repo = Path(root) / "source"
        (repo / "tools").mkdir(parents=True)
        (repo / "tools/asset_processor.cpp").write_text("int main() {}\n", encoding="utf-8")
        if with_actions:
            (repo / "tools/ActionCompression.cpp").write_text("// actions\n", encoding="utf-8")
        self.git(repo, "init", "-q")
        self.git(repo, "add", ".")
        self.git(repo, "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-m", "x")
        return repo, self.git(repo, "rev-parse", "HEAD")

    def build(self, root, repo, commit, deps):
        probe_root = Path(root) / "probe-root"
        probe_root.mkdir(exist_ok=True)
        with patch.object(build_tools, "ROOT", probe_root), patch.object(build_tools, "SOURCE", repo):
            try:
                build_tools.build(deps, commit, 3600)
            except build_tools.BuildError as error:
                return probe_root, str(error)
        self.fail("build_tools.build did not refuse")

    def test_one_deadline_covers_every_command_and_expiry_is_reported(self):
        # A fake clock: each command consumes its share of one budget and is handed what is left.
        clock = [0.0]
        granted = []

        def fake_run(argv, cwd, seconds):
            granted.append(seconds)
            cost = int(argv[0])
            if cost > seconds:
                clock[0] += seconds
                return None, "", ""
            clock[0] += cost
            return 0, "ok", ""

        with tempfile.TemporaryDirectory() as root:
            output = Path(root) / "receipt.json"
            receipt = {"commands": []}
            with patch.object(build_tools, "time", SimpleNamespace(monotonic=lambda: clock[0])), \
                    patch.object(build_tools, "run_limited", fake_run):
                runner = build_tools.Runner(Path(root), receipt, output, 100)
                runner([40])
                runner([40])
                self.assertEqual(granted, [100, 60])
                with self.assertRaises(build_tools.BuildError) as raised:
                    runner([40])  # only 20 s of the shared budget remain
                self.assertEqual(granted[-1], 20)
                self.assertIn("--time-limit", str(raised.exception))
                with self.assertRaises(build_tools.BuildError):
                    runner([1])  # nothing left: refused without starting the command
                self.assertEqual(len(granted), 3)
            written = json.loads(output.read_text(encoding="utf-8"))
            self.assertIs(written["passed"], False)
            self.assertIn("time limit", written["error"])
            self.assertIsNone(written["commands"][-1]["returncode"])

    def alive(self, pid):
        state = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True,
                               encoding="utf-8", timeout=60).stdout.strip()
        return bool(state) and not state.startswith("Z")

    def pid_of(self, path):
        for _ in range(100):
            if path.exists() and path.read_text(encoding="utf-8"):
                return int(path.read_text(encoding="utf-8"))
            time.sleep(0.1)  # short-wait: pacing interval of a polling loop, not a limit
        self.fail(f"{path.name} was never written: the host was too slow to start the command")

    def assert_gone(self, *pids):
        for _ in range(100):
            if not any(self.alive(pid) for pid in pids):
                return
            time.sleep(0.1)  # short-wait: pacing interval of a polling loop, not a limit
        self.fail("still running after the command was stopped: " + str([p for p in pids if self.alive(p)]))

    @unittest.skipUnless(os.name == "posix", "process groups")
    def test_expiry_stops_the_command_and_everything_it_started_and_nothing_else(self):
        # Ninja gives every job a process group of its own, so a group signal misses them. The
        # command starts: a child in its own group, a child in its own session, and a child that
        # ignores SIGTERM. A bystander that the command did not start must survive.
        child = ("import os,sys,time;{0};open(sys.argv[1],'w').write(str(os.getpid()));time.sleep(120)")
        kinds = {"group": child.format("os.setpgid(0,0)"), "session": child.format("os.setsid()"),
                 "deaf": child.format("os.setpgid(0,0);__import__('signal').signal(15,__import__('signal').SIG_IGN)")}
        root_code = ("import subprocess,sys,time\n"
                     "for name,code in {kinds!r}.items():\n"
                     "    subprocess.Popen([sys.executable,'-c',code,sys.argv[1]+'/'+name])\n"
                     "time.sleep(120)").format(kinds=kinds)
        with tempfile.TemporaryDirectory() as root:
            bystander = subprocess.Popen([sys.executable, "-c", "import time;time.sleep(120)"],
                                         start_new_session=True)
            try:
                with patch.object(build_tools, "TERM_GRACE_SECONDS", 1):
                    code, _, _ = build_tools.run_limited([sys.executable, "-c", root_code, root], root, 6)  # short-wait: expiry is the behaviour under test
                self.assertIsNone(code)
                pids = [self.pid_of(Path(root) / name) for name in kinds]
                self.assert_gone(*pids)
                self.assertIsNone(bystander.poll(), "a process that the command did not start was killed")
            finally:
                bystander.kill()
                bystander.wait(timeout=60)

    @unittest.skipUnless(os.name == "posix", "process groups")
    def test_expiry_asks_with_sigterm_before_it_kills(self):
        # A command that can clean up after itself (ninja removes half-written outputs) must get the chance.
        with tempfile.TemporaryDirectory() as root:
            marker = Path(root) / "cleaned-up"
            script = ("import signal,sys,time\n"
                      "def stop(*_):\n"
                      "    open(sys.argv[1],'w').write('done')\n"
                      "    sys.exit(0)\n"
                      "signal.signal(signal.SIGTERM, stop)\n"
                      "time.sleep(120)")
            code, _, _ = build_tools.run_limited([sys.executable, "-c", script, marker], root, 4)  # short-wait: expiry is the behaviour under test
            self.assertIsNone(code)
            self.assertEqual(marker.read_text(encoding="utf-8"), "done")

    @unittest.skipUnless(os.name == "posix" and shutil.which("ninja"), "needs ninja")
    def test_expiry_stops_the_jobs_of_a_real_ninja_build(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / "build.ninja").write_text(
                "rule job\n  command = echo $$$$ > $out.pid; exec sleep 120\n"
                "build a.stamp: job\nbuild b.stamp: job\ndefault a.stamp b.stamp\n", encoding="utf-8")
            code, _, _ = build_tools.run_limited(["ninja", "-j2"], root, 4)  # short-wait: expiry is the behaviour under test
            self.assertIsNone(code)
            self.assert_gone(*[self.pid_of(Path(root) / (name + ".stamp.pid")) for name in ("a", "b")])

    def test_a_limit_that_runs_out_during_a_clone_leaves_no_dependency_folder(self):
        with tempfile.TemporaryDirectory() as root:
            repo, commit = self.make_source(root, True)
            deps = Path(root) / "deps"
            deps.mkdir()
            (deps / "basisu.pack").write_bytes(b"PACK" + bytes(64))
            probe_root = Path(root) / "probe-root"
            probe_root.mkdir()
            leftover = probe_root / "dependencies" / "meshoptimizer.incomplete"
            leftover.mkdir(parents=True)
            (leftover / "stale").write_text("from an earlier run", encoding="utf-8")
            real = build_tools.run_limited
            seen = {}

            def timed_out_clone(argv, cwd, seconds):
                if "clone" in argv:
                    seen["stale_present"] = (leftover / "stale").exists()
                    Path(argv[-1]).mkdir()
                    (Path(argv[-1]) / "half").write_text("x", encoding="utf-8")
                    return None, "", ""
                return real(argv, cwd, seconds)

            with patch.object(build_tools, "ROOT", probe_root), patch.object(build_tools, "SOURCE", repo), \
                    patch.object(build_tools, "run_limited", timed_out_clone):
                with self.assertRaises(build_tools.BuildError):
                    build_tools.build(deps, commit, 3600)
            self.assertFalse(seen["stale_present"], "the folder of an earlier stopped clone was reused")
            self.assertEqual(sorted(p.name for p in (probe_root / "dependencies").iterdir()), [])

    def test_missing_basisu_pack_is_refused_before_any_work(self):
        with tempfile.TemporaryDirectory() as root:
            repo, commit = self.make_source(root, True)
            deps = Path(root) / "deps"
            deps.mkdir()
            probe_root, message = self.build(root, repo, commit, deps)
            self.assertIn("basisu.pack", message)
            self.assertIn("pack-objects", message)
            self.assertFalse((probe_root / "dependencies").exists())
            (deps / "basisu.pack").write_bytes(b"not a pack, but long enough to pass a size check....")
            self.assertIn("not a Git object pack", self.build(root, repo, commit, deps)[1])

    def test_action_tools_are_reached_through_a_named_source_commit(self):
        with tempfile.TemporaryDirectory() as root:
            repo, commit = self.make_source(root, True)
            deps = Path(root) / "deps"
            deps.mkdir()
            self.assertNotEqual(commit, build_tools.PIN)
            # A different commit is not rejected as "not the baseline": it proceeds to the pack check.
            self.assertIn("basisu.pack", self.build(root, repo, commit, deps)[1])
            # A commit other than the clone's HEAD is refused.
            self.assertIn("clean clone at " + build_tools.PIN, self.build(root, repo, build_tools.PIN, deps)[1])
            # A non-baseline commit without the action tools has nothing to add.
            plain_root = Path(root) / "plain"
            plain_root.mkdir()
            plain, plain_commit = self.make_source(plain_root, False)
            self.assertIn("no tools/ActionCompression.cpp", self.build(plain_root, plain, plain_commit, deps)[1])
        for bad in ("main", "657c731f1", "657C731F19DB95B8B127BA418951ADB64483ADC3", commit[:-1]):
            with self.assertRaises(argparse.ArgumentTypeError):
                build_tools.commit_argument(bad)
        self.assertEqual(build_tools.commit_argument(commit), commit)

    def test_unclean_clone_is_refused(self):
        with tempfile.TemporaryDirectory() as root:
            repo, commit = self.make_source(root, True)
            (repo / "tools/asset_processor.cpp").write_text("int main() { return 1; }\n", encoding="utf-8")
            (Path(root) / "deps").mkdir()
            self.assertIn("clean clone", self.build(root, repo, commit, Path(root) / "deps")[1])


STANDALONE_TOTAL_SECONDS = 1500


class StandaloneToolBuild(unittest.TestCase):
    """Clean isolated CMake configure, build and AuthoringProcessorLinks check for CI/queue."""

    def test_clean_isolated_configure_and_authoring_processor_links(self):
        if os.environ.get("LUMINUMBRA_STANDALONE_TOOL_TEST") != "1":
            self.skipTest("Set LUMINUMBRA_STANDALONE_TOOL_TEST=1 with isolated dependency paths")
        probes_dir = Path(__file__).resolve().parent
        repo_root = probes_dir.parents[3]
        cmake_bin = os.environ.get("LUMINUMBRA_STANDALONE_CMAKE", "cmake")
        ctest_bin = os.environ.get("LUMINUMBRA_STANDALONE_CTEST", "ctest")
        with tempfile.TemporaryDirectory(prefix="standalone-processor-") as tmp:
            build_dir = Path(tmp).resolve() / "build"
            cmd = [
                cmake_bin,
                "-S", str(probes_dir / "tool_build"),
                "-B", str(build_dir),
                f"-DENGINE_SOURCE={repo_root}",
                f"-DPython3_EXECUTABLE={sys.executable}",
                "-DFETCHCONTENT_FULLY_DISCONNECTED=ON",
            ]
            if os.environ.get("LUMINUMBRA_STANDALONE_GENERATOR"):
                cmd += ["-G", os.environ["LUMINUMBRA_STANDALONE_GENERATOR"]]
            if os.environ.get("LUMINUMBRA_STANDALONE_MAKE_PROGRAM"):
                cmd.append(f"-DCMAKE_MAKE_PROGRAM={os.environ['LUMINUMBRA_STANDALONE_MAKE_PROGRAM']}")
            if os.environ.get("LUMINUMBRA_STANDALONE_C_COMPILER"):
                cmd.append(f"-DCMAKE_C_COMPILER={os.environ['LUMINUMBRA_STANDALONE_C_COMPILER']}")
            if os.environ.get("LUMINUMBRA_STANDALONE_CXX_COMPILER"):
                cmd.append(f"-DCMAKE_CXX_COMPILER={os.environ['LUMINUMBRA_STANDALONE_CXX_COMPILER']}")
            if os.environ.get("LUMINUMBRA_STANDALONE_BUILD_TYPE"):
                cmd.append(f"-DCMAKE_BUILD_TYPE={os.environ['LUMINUMBRA_STANDALONE_BUILD_TYPE']}")
            config = os.environ.get("LUMINUMBRA_STANDALONE_CONFIG", "")
            for var in (
                "FETCHCONTENT_SOURCE_DIR_MESHOPTIMIZER",
                "FETCHCONTENT_SOURCE_DIR_STB",
                "FETCHCONTENT_SOURCE_DIR_ENTT",
                "FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON",
                "FETCHCONTENT_SOURCE_DIR_GLM",
                "LUMINUMBRA_BASISU_PACK",
                "BASISU_SOURCE_DIR",
            ):
                val = os.environ.get(var, "")
                if val:
                    cmd.append(f"-D{var}={Path(val).as_posix()}")
            build_cmd = [cmake_bin, "--build", str(build_dir), "--target", "asset_processor", "--parallel", "2"]
            ctest_cmd = [ctest_bin, "--test-dir", str(build_dir), "-R", "^AuthoringProcessorLinks$",
                         "--output-on-failure"]
            if config:
                build_cmd += ["--config", config]
                ctest_cmd += ["-C", config]
            # One limit for the three steps together: the cold build compiles the full BasisU
            # encoder and the action tool. The ctest TIMEOUT in test/CMakeLists.txt is larger.
            deadline = time.monotonic() + STANDALONE_TOTAL_SECONDS
            for step in (cmd, build_cmd, ctest_cmd):
                # run_limited stops the whole command on expiry, including the compile jobs.
                returncode, stdout, stderr = build_tools.run_limited(
                    step, None, max(1.0, deadline - time.monotonic()))
                self.assertIsNotNone(returncode, f"time limit of {STANDALONE_TOTAL_SECONDS} s ran out in: {step}")
                self.assertEqual(returncode, 0,
                                 f"command failed: {step}\nSTDOUT:\n{stdout}\nSTDERR:\n{stderr}")


if __name__ == "__main__":
    unittest.main()
