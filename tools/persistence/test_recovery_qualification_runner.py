#!/usr/bin/env python3
"""Runner regressions and an independent tiny filesystem worker fixture."""
import json
import os
from pathlib import Path
import signal
import shutil
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import recovery_cell_validator as validator
import powerloss_model as model


class InjectedFault(Exception):
    pass


def fake_worker():
    """Exercise real fsyncs with deterministic bytes; never invent shim events."""
    save = Path(os.environ["LUM_RQ_DIR"])
    mode = os.environ["LUM_RQ_MODE"]
    scenario = os.environ.get("LUM_RQ_SCENARIO", "update")
    steps = []
    fault_armed = False
    fault_pending = False
    buggy = "--buggy" in sys.argv
    ignored = "--ignore-kill" in sys.argv
    count = 0
    outcome = "NothingToDo"
    index = save / validator.INDEX
    journal = save / "journal"
    carrier = save / "journal.receipts.fake"
    members = ["aether_state.efs", "world_info.json"]

    def step(name):
        nonlocal fault_armed, fault_pending, count
        steps.append(name)
        if name == os.environ.get("LUM_RQ_FAULT_STEP") and not fault_armed and "--ignore-fault" not in sys.argv:
            fault_armed = True
            fault_pending = True
        if name == "before-replace" and "--unexpected-kill" in sys.argv:
            os.kill(os.getpid(), signal.SIGKILL)
        if name == os.environ.get("LUM_RQ_KILL_STEP"):
            count += 1
            if count == int(os.environ.get("LUM_RQ_KILL_NTH", "1")) and not ignored:
                os.kill(os.getpid(), signal.SIGKILL)

    def sync_dir(path):
        nonlocal fault_pending
        if fault_pending:
            fault_pending = False
            raise InjectedFault("directory flush failed once")
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)

    def parents(path):
        missing = []
        cursor = path
        while cursor.is_relative_to(save) and not cursor.exists():
            missing.append(cursor)
            cursor = cursor.parent
        path.mkdir(parents=True, exist_ok=True)
        for created in reversed(missing):
            sync_dir(created.parent)

    def write(path, data, flush=True, restoring=False):
        parents(path.parent)
        temporary = path.with_name(path.name + ".stage")
        fd = os.open(temporary, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o600)
        try:
            os.write(fd, data)
            if flush:
                os.fsync(fd)
        finally:
            os.close(fd)
        os.replace(temporary, path)
        if restoring:
            step("crash-before-restoration-completion")
        if flush:
            sync_dir(path.parent)

    def retire():
        if (journal / "txn.json").exists():
            os.replace(journal / "txn.json", carrier)
            sync_dir(save)
            sync_dir(journal)
        step("journal-unlinked")
        sync_dir(save)
        if journal.exists():
            for item in sorted(journal.iterdir()):
                item.unlink()
            sync_dir(journal)
            journal.rmdir()
            sync_dir(save)
        if carrier.exists():
            carrier.unlink()
            sync_dir(save)

    def recover(explicit=False):
        nonlocal outcome
        if not journal.exists():
            return
        state = json.loads((journal / "state").read_bytes())
        if not explicit and index.exists() and json.loads(index.read_bytes()).get("generation") == 2:
            outcome = "DiscardedStale"
            retire()
            return
        step("before-rollback")
        for name in [validator.INDEX] + state["members"]:
            if name == validator.INDEX and explicit and "--skip-abort-index" in sys.argv:
                continue
            destination = save / name
            saved = journal / ("undo-" + name.replace("/", "_"))
            if saved.exists():
                write(destination, saved.read_bytes(), restoring=True)
            elif destination.exists():
                destination.unlink()
                step("crash-artifact-removed")
                sync_dir(destination.parent)
            elif destination == index:
                # Initial creation may not have made the index directory yet.
                sync_dir(next(parent for parent in destination.parents if parent.is_dir()))
        outcome = "RolledBack"
        retire()

    errors = []
    try:
        if mode in ("seed", "mutate"):
            baseline = mode == "seed"
            generation = 1 if baseline else 2
            names = members + (["chunks/region/plant-entities.json"] if scenario.startswith("absent") and not baseline else [])
            if not baseline:
                parents(journal)
                write(journal / "txn.json", b'{"schema":"luminumbra.journal.v6"}\n')
                write(journal / "state", json.dumps({"members": names}, sort_keys=True).encode())
                for name in [validator.INDEX] + names:
                    source = save / name
                    if source.exists():
                        write(journal / ("undo-" + name.replace("/", "_")), source.read_bytes())
            data = {"aether_state.efs": b"aether-seed" if baseline else b"aether-new",
                    "world_info.json": b"world-seed" if baseline else b"world-new",
                    "chunks/region/plant-entities.json": b"created-new"}
            for name in names:
                write(save / name, data[name], flush=not (buggy and not baseline))
            if scenario.endswith("_abort"):
                recover(explicit=True)
            else:
                parents(index.parent)
                if "--replace-inode" in sys.argv:
                    # Same bytes, different identity, no directory barrier.
                    replacement = save / "replacement"
                    replacement.write_bytes((save / members[0]).read_bytes())
                    replacement.replace(save / members[0])
                if "--volatile-stage" in sys.argv:
                    (save / "snapshot.json.tmp.1.2").write_bytes(b"unpublished")
                step("before-replace")
                document = {"schema": "luminumbra.snapshot.v1", "generation": generation, "tick": generation, "txn_id": generation, "anchors": [],
                            "members": [{"path": name, "class": "authoritative", "state": "present",
                                         "bytes": len(data[name]), "fnv64": validator.fnv64(data[name]),
                                         "generation": generation} for name in sorted(names)]}
                write(index, (json.dumps(document, sort_keys=True) + "\n").encode())
                step("commit-point")
                sync_dir(save)
                if not baseline:
                    retire()
        elif mode == "recover":
            recover()
        elif mode != "inspect":
            raise ValueError("unknown fake mode")
    except InjectedFault as error:
        errors.append(str(error))
    result = {"recovery_identity": "native-device-inode" if "--native-identity" in sys.argv else "path", "mode": mode, "success": not errors, "RecoveryOutcome": outcome,
              "errors": errors, "steps": steps, "fault_armed": fault_armed,
              "journal_present": journal.exists() or carrier.exists()}
    if "--non-object" in sys.argv:
        result = []
    elif "--malformed-fault" in sys.argv and fault_armed:
        result["fault_armed"] = "false"
        del result["success"]
    Path(os.environ["LUM_RQ_RESULT"]).write_text(json.dumps(result) + "\n", encoding="utf-8")
    return int(bool(errors))


if __name__ == "__main__" and "--fake-worker" in sys.argv:
    raise SystemExit(fake_worker())

import contextlib
import io
import tempfile
import unittest
from unittest import mock
import recovery_qualification_runner as runner

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402

NATIVE_AVAILABLE = sys.platform.startswith("linux") and shutil.which("cc") is not None


def fake_command(*flags):
    import shlex
    return shlex.join([sys.executable, "-I", "-B", str(Path(__file__).resolve()), "--fake-worker", *flags])


class RunnerTests(unittest.TestCase):
    def invoke(self, base, *arguments, command=None):
        output = Path(base) / "output"
        with contextlib.redirect_stdout(io.StringIO()):
            code = runner.main(["--out-dir", str(output), "--worker", command or fake_command(),
                                "--candidate", "1" * 40, "--sandbox", "process", *arguments])
        return code, json.loads((output / "verdict.json").read_text(encoding="utf-8")) if (output / "verdict.json").exists() else None

    def test_correct_all_cells(self):
        with tempfile.TemporaryDirectory() as first:
            code, verdict = self.invoke(first, "--require-linux-model", "--jobs", "6")
            if not NATIVE_AVAILABLE:
                self.assertEqual(code, 1)
                self.assertEqual(verdict["counts"]["unevaluated"], 54)
                self.assertTrue(all(item["reason"] for item in verdict["cells"]))
                return
            self.assertEqual(code, 0, [(item["case"], item["mechanism"], item["reason"]) for item in verdict["cells"] if item["status"] == "failed"])
            self.assertEqual(len(verdict["cells"]), 54)
            self.assertEqual(len({(item["lane"], item["case"], item["mechanism"]) for item in verdict["cells"]}), 54)
            self.assertEqual(verdict["counts"], {"passed": 12, "simulated_passed": 6, "unevaluated": 36, "failed": 0})
            for item in verdict["cells"]:
                if item["lane"].startswith("windows"):
                    self.assertEqual(item["status"], "unevaluated")
                    self.assertIn("Windows lane", item["reason"])
                elif item["mechanism"] == "abrupt_vm_reset":
                    self.assertEqual(item["status"], "simulated_passed")
                    self.assertEqual(item["fidelity"], "user-mode-power-loss-simulation")
            cell = Path(first) / "output/cells/posix/matching_restore.process_termination"
            for name in ("before", "interrupted", "after", "expected"):
                self.assertTrue((cell / f"images/{name}.tree.json").is_file())
            self.assertTrue((cell / "cell.json").is_file())
            for case in runner.CASES:
                evidence = Path(first) / f"output/cells/posix/{case}.injected_fault/cell.json"
                phases = json.loads(evidence.read_text(encoding="utf-8"))["phases"]
                fault = next(phase for phase in phases if phase["name"] == "fault")
                expected_step = ("before-rollback" if case in ("abort_previous_commit", "abort_initial_creation")
                                 else runner.DEFINITIONS[case]["step"])
                self.assertEqual(fault["fault_step"], expected_step)

    def test_determinism(self):
        with tempfile.TemporaryDirectory() as first, tempfile.TemporaryDirectory() as second:
            selected = ("--cells", "abort_initial_creation.injected_fault")
            code, verdict = self.invoke(first, *selected)
            repeated_code, repeated = self.invoke(second, *selected)
            self.assertEqual(code, 0)
            self.assertEqual(repeated_code, 0)
            self.assertEqual(verdict, repeated)

    def test_worker_identity_hashes_script_contents_and_filter_is_confined(self):
        import shlex
        with tempfile.TemporaryDirectory() as temporary:
            script = Path(temporary) / "worker script.py"
            script.write_text("pass\n", encoding="utf-8")
            command = shlex.join([sys.executable, str(script)])
            _, error, before = runner.worker_command(command)
            self.assertFalse(error)
            script.write_text("print('changed')\n", encoding="utf-8")
            _, _, after = runner.worker_command(command)
            self.assertEqual(before["executable_sha256"], after["executable_sha256"])
            self.assertNotEqual(before["command_sha256"], after["command_sha256"])
            with self.assertRaisesRegex(ValueError, "filter"):
                runner.worker_command(shlex.join([sys.executable, "--gtest_filter=*"]))

    def test_missing_worker_cc_and_require_complete(self):
        with tempfile.TemporaryDirectory() as temporary:
            code, verdict = self.invoke(temporary, command="missing-qualification-worker")
            self.assertEqual(code, 0)
            self.assertEqual(verdict["counts"]["unevaluated"], 54)
        with tempfile.TemporaryDirectory() as temporary:
            code, verdict = self.invoke(temporary, "--require-linux-model", command="missing-qualification-worker")
            self.assertEqual(code, 1)
            self.assertEqual(verdict["counts"]["unevaluated"], 54)
        with tempfile.TemporaryDirectory() as temporary:
            code, verdict = self.invoke(temporary, "--require-linux-model", "--cells",
                                        "matching_restore.process_termination")
            self.assertEqual(code, 1)
            self.assertGreaterEqual(verdict["counts"]["unevaluated"], 53)
        actual_which = runner.shutil.which
        with tempfile.TemporaryDirectory() as temporary, mock.patch.object(
                runner.shutil, "which", side_effect=lambda name: None if name == "cc" else actual_which(name)):
            code, verdict = self.invoke(temporary, "--require-complete")
            self.assertEqual(code, 1)
            self.assertEqual(verdict["counts"]["unevaluated"], 54)
            reason = next(item for item in verdict["cells"] if item["lane"] == "posix")["reason"]
            self.assertIn("missing cc" if sys.platform.startswith("linux") else "requires Linux", reason)

    def test_never_fired_and_buggy_workers_fail(self):
        for flags, cell in [(('--ignore-kill',), 'abort_previous_commit.process_termination'),
                            (('--ignore-fault',), 'matching_restore.injected_fault'),
                            (('--unexpected-kill',), 'cleanup_committed_journal.injected_fault'),
                            (('--buggy',), 'cleanup_committed_journal.abrupt_vm_reset')]:
            with self.subTest(flags=flags), tempfile.TemporaryDirectory() as temporary:
                code, verdict = self.invoke(temporary, "--cells", cell, command=fake_command(*flags))
                if not NATIVE_AVAILABLE:
                    self.assertEqual(code, 0)
                    self.assertEqual(verdict["counts"]["unevaluated"], 54)
                    self.assertTrue(all(item["reason"] for item in verdict["cells"]))
                    continue
                self.assertEqual(code, 1)
                self.assertEqual(verdict["counts"]["failed"], 1)
                failure = next(item for item in verdict["cells"] if item["status"] == "failed")
                if flags == ('--ignore-kill',):
                    self.assertIn("unreached injection", failure["reason"])

    @unittest.skipUnless(NATIVE_AVAILABLE, "requires Linux and cc")
    def test_correct_retry_cannot_hide_an_unordered_explicit_abort(self):
        with tempfile.TemporaryDirectory() as temporary:
            code, verdict = self.invoke(temporary, "--cells", "absent_create.injected_fault",
                                        command=fake_command("--skip-abort-index"))
            self.assertEqual(code, 1)
            failure = next(item for item in verdict["cells"] if item["status"] == "failed")
            self.assertIn("abort:", failure["reason"])
            self.assertIn("index parent", failure["reason"])

    @unittest.skipUnless(NATIVE_AVAILABLE, "requires Linux and cc")
    def test_native_identity_replays_only_durable_names(self):
        with tempfile.TemporaryDirectory() as temporary:
            code, verdict = self.invoke(temporary, "--cells", "abort_initial_creation.abrupt_vm_reset",
                                        command=fake_command("--native-identity", "--volatile-stage"))
            self.assertEqual(code, 0)
            self.assertEqual(verdict["counts"]["simulated_passed"], 1)
            cell = Path(temporary) / "output/cells/posix/abort_initial_creation.abrupt_vm_reset"
            self.assertEqual((cell / "powerloss/volatile/snapshot.json.tmp.1.2").read_bytes(), b"unpublished")

    def test_native_identity_copy_is_unevaluated_without_forging_journals(self):
        with tempfile.TemporaryDirectory() as temporary:
            code, verdict = self.invoke(temporary, "--cells", "abort_initial_creation.abrupt_vm_reset",
                                        command=fake_command("--native-identity", "--replace-inode"))
            self.assertEqual(code, 0)
            self.assertEqual(verdict["counts"]["failed"], 0)
            self.assertEqual(verdict["counts"]["unevaluated"], 54)
            if NATIVE_AVAILABLE:
                cell = next(item for item in verdict["cells"] if item["lane"] == "posix" and item["case"] == "abort_initial_creation" and item["mechanism"] == "abrupt_vm_reset")
                self.assertIn("identity-preserving", cell["reason"])
                image = Path(temporary) / "output/cells/posix/abort_initial_creation.abrupt_vm_reset/images/powerloss.tree.json"
                self.assertTrue(image.is_file())

    def test_output_refusals(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            (base / "output").mkdir()
            (base / "output/keep").write_text("keep", encoding="utf-8")
            code, _ = self.invoke(base)
            self.assertEqual(code, 2)
            self.assertEqual((base / "output/keep").read_text(encoding="utf-8"), "keep")
            with self.assertRaises(ValueError):
                runner.prepare_output(Path(__file__).parent / "uncreated-output")
            try:
                (base / "alias").symlink_to(base / "output", target_is_directory=True)
            except OSError:
                self.assertFalse((base / "alias").exists())
            else:
                with self.assertRaises(ValueError):
                    runner.prepare_output(base / "alias")

    def test_timeout_only_signals_own_session(self):
        process = mock.Mock(pid=987654)
        process.wait.side_effect = [runner.subprocess.TimeoutExpired("worker", 1), -9]
        with tempfile.TemporaryDirectory() as temporary, mock.patch.object(
                runner.subprocess, "Popen", return_value=process) as launch, mock.patch.object(runner.os, "killpg", create=True) as kill:
            result = runner.child(["worker"], cwd=temporary, env={}, timeout=1, output=Path(temporary) / "capture")
            self.assertTrue(result["timed_out"])
            self.assertTrue(launch.call_args.kwargs["start_new_session"])
            kill.assert_called_once_with(process.pid, runner.KILL_SIGNAL)

    def test_deadline_exit_race_is_reaped(self):
        process = mock.Mock(pid=987654)
        process.wait.side_effect = [runner.subprocess.TimeoutExpired("worker", 1), 0]
        with tempfile.TemporaryDirectory() as temporary, mock.patch.object(
                runner.subprocess, "Popen", return_value=process), mock.patch.object(
                    runner.os, "killpg", side_effect=ProcessLookupError, create=True):
            result = runner.child(["worker"], cwd=temporary, env={}, timeout=1, output=Path(temporary) / "capture")
            self.assertTrue(result["timed_out"])
            self.assertEqual(process.wait.call_count, 2)

    def test_missing_result_is_failure(self):
        with tempfile.TemporaryDirectory() as temporary:
            import shlex
            command = shlex.join([sys.executable, "-I", "-B", "-c", "pass"])
            code, verdict = self.invoke(temporary, "--cells", "abort_previous_commit.injected_fault", command=command)
            if not NATIVE_AVAILABLE:
                self.assertEqual(code, 0)
                self.assertEqual(verdict["counts"]["unevaluated"], 54)
                return
            self.assertEqual(code, 1)
            self.assertIn("missing worker result", next(item["reason"] for item in verdict["cells"] if item["status"] == "failed"))

    @unittest.skipUnless(NATIVE_AVAILABLE, "requires Linux and cc")
    def test_malformed_record_fails_the_cell_and_retains_verdict(self):
        for flag in ("--non-object", "--malformed-fault"):
            with self.subTest(flag=flag), tempfile.TemporaryDirectory() as temporary:
                code, verdict = self.invoke(temporary, "--cells", "matching_restore.injected_fault",
                                            command=fake_command(flag))
                self.assertEqual(code, 1)
                self.assertEqual(verdict["counts"]["failed"], 1)
                failure = next(item for item in verdict["cells"] if item["status"] == "failed")
                self.assertIn("malformed worker result", failure["reason"])

    def test_cli_stdout_and_exit_codes(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            command = [sys.executable, "-I", "-B", str(Path(runner.__file__).resolve()),
                       "--out-dir", str(base / "output"), "--worker", "missing-qualification-worker",
                       "--candidate", "1" * 40]
            for number, expected in enumerate((0, 2)):
                result = runner.child(command, cwd=base, env=os.environ.copy(),
                                      timeout=HANG_GUARD_SECONDS, output=base / f"stdout-{number}")
                self.assertEqual(result["returncode"], expected)
            document = json.loads((base / "stdout-0").read_bytes())
            self.assertEqual(document, json.loads((base / "output/verdict.json").read_bytes()))
            self.assertEqual(document["counts"]["unevaluated"], 54)

    def test_invalid_options_are_usage_errors_before_output(self):
        with tempfile.TemporaryDirectory() as temporary:
            for option in (("--timeout-seconds", "nan"), ("--timeout-seconds", "0"), ("--jobs", "0"), ("--cells", "unknown.cell")):
                with self.subTest(option=option), self.assertRaises(SystemExit) as raised:
                    self.invoke(temporary, *option)
                self.assertEqual(raised.exception.code, 2)
                self.assertFalse((Path(temporary) / "output").exists())

    def test_bwrap_only_preloads_observer_in_worker(self):
        # Loading the shim into the launcher would log an extra root with
        # sequence 1 before the worker starts its own log at sequence 1.
        stopped = {"returncode": 1, "timed_out": False, "duration_seconds": 0}
        with tempfile.TemporaryDirectory() as temporary, mock.patch.object(
                runner, "child", return_value=stopped) as launch:
            cell = Path(temporary) / "cell"
            library = cell.parent / "observer.so"
            runner.run_cell(cell, runner.DEFINITIONS["matching_restore"], "injected_fault",
                            ["worker"], library, "bwrap", [], 1)
            self.assertIsNone(launch.call_args.kwargs["env"].get("LD_PRELOAD"))
            command = launch.call_args.args[0]
            start = command.index("--setenv")
            self.assertEqual(command[start:start + 3], ["--setenv", "LD_PRELOAD", str(library)])
            self.assertLess(start, command.index("--"))

    def test_non_linux_and_unusable_sandbox(self):
        with tempfile.TemporaryDirectory() as temporary, mock.patch.object(runner.sys, "platform", "darwin"):
            code, verdict = self.invoke(temporary)
            self.assertEqual(code, 0)
            self.assertEqual(verdict["counts"]["unevaluated"], 54)
        with tempfile.TemporaryDirectory() as temporary, mock.patch.object(runner, "sandbox_probe", return_value=(None, "unusable sandbox")):
            code, verdict = self.invoke(temporary)
            self.assertEqual(code, 0)
            self.assertEqual(verdict["counts"]["unevaluated"], 54)


if __name__ == "__main__":
    if "--fake-worker" in sys.argv:
        raise SystemExit(fake_worker())
    unittest.main()
