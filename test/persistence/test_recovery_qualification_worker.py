#!/usr/bin/env python3
"""CTest integration contract for the Linux recovery qualification worker."""
import contextlib
import io
import json
from pathlib import Path
import shlex
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/persistence"))
import recovery_qualification_runner as runner


class WorkerTests(unittest.TestCase):
    def run_matrix(self, worker, *options):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        output = Path(temporary.name) / "run"
        with contextlib.redirect_stdout(io.StringIO()):
            code = runner.main(["--out-dir", str(output), "--worker", shlex.quote(str(worker)),
                                "--candidate", "1" * 40, "--sandbox", "process", *options])
        return code, json.loads((output / "verdict.json").read_bytes()), output

    def test_missing_worker_cannot_qualify(self):
        code, verdict, _ = self.run_matrix(WORKER.with_suffix(".missing"), "--require-complete")
        self.assertEqual(code, 1)
        self.assertEqual(verdict["counts"]["unevaluated"], 54)
        for cell in verdict["cells"]:
            if cell["lane"] == "posix":
                self.assertEqual(cell["reason"], "missing worker binary")

    def test_native_matrix(self):
        code, verdict, output = self.run_matrix(WORKER)
        failures = [(c["case"], c["mechanism"], c["reason"]) for c in verdict["cells"]
                    if c["lane"] == "posix" and c["status"] not in ("passed", "simulated_passed")]
        self.assertEqual(failures, [])
        self.assertEqual(code, 0)
        self.assertEqual(verdict["counts"], {"passed": 12, "simulated_passed": 6,
                                             "failed": 0, "unevaluated": 36})
        self.assertFalse(verdict["native_qualified"])
        self.assertFalse(verdict["vm_reset_qualified"])
        self.assertFalse(verdict["physical_power_loss_qualified"])
        for cell in verdict["cells"]:
            case, mechanism = cell["case"], cell["mechanism"]
            if cell["lane"] != "posix":
                self.assertEqual(cell["status"], "unevaluated")
                self.assertIn("Windows lane", cell["reason"])
                continue
            with self.subTest(case=case, mechanism=mechanism):
                directory = output / "cells" / "posix" / f"{case}.{mechanism}"
                report = json.loads((directory / "cell.json").read_bytes())
                self.assertEqual(report["recovery_identity"], "native-device-inode")
                phases = {phase["name"]: phase for phase in report["phases"]}
                self.assertEqual(phases["recover-again"]["worker_result"]["RecoveryOutcome"], "NothingToDo")
                self.assertFalse(phases["inspect"]["worker_result"]["journal_present"])
                if mechanism == "injected_fault":
                    fault = phases["fault"]
                    self.assertIn(fault["fault_step"], fault["worker_result"]["steps"])
                    self.assertTrue(fault["worker_result"]["journal_present"])
                else:
                    self.assertEqual(phases["mutate-stop"]["signal"], runner.KILL_SIGNAL)
                    if runner.DEFINITIONS[case].get("two_stops"):
                        self.assertEqual(phases["recovery-stop"]["signal"], runner.KILL_SIGNAL)
                if mechanism == "abrupt_vm_reset":
                    self.assertEqual(cell["status"], "simulated_passed")
                    self.assertTrue((directory / "images/powerloss.tree.json").is_file())


if __name__ == "__main__":
    WORKER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
