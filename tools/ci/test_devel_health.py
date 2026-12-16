"""Offline push-run and merge-history fixtures for the pre-landing gate."""
from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import devel_health as health


def run(sha, conclusion, *, branch="devel", event="push"):
    return {"head_sha": sha, "head_branch": branch, "event": event,
            "status": "completed" if conclusion else "in_progress", "conclusion": conclusion}


class DevelHealth(unittest.TestCase):
    def test_december_16_cancelled_pushes_hide_a_stale_success(self):
        commits = [f"{number:02x}" * 20 for number in range(17, 0, -1)]
        runs = [run(sha, "cancelled") for sha in commits[:-1]] + [run(commits[-1], "success")]
        ok, message = health.assess("devel", commits[:3], runs)
        self.assertFalse(ok)
        self.assertIn(f"no completed devel CI since {commits[2][:12]}: last 16 runs cancelled", message)

    def test_success_at_window_boundary_despite_pending_and_cancelled_pushes(self):
        runs = [run("tip", None), run("parent", "cancelled"), run("third", "success")]
        self.assertTrue(health.assess("devel", ["tip", "parent", "third"], runs)[0])
        self.assertFalse(health.assess("devel", ["tip", "parent"], runs)[0])

    def test_newer_failure_wins_over_older_success(self):
        runs = [run("tip", "cancelled"), run("parent", "failure"), run("third", "success")]
        ok, message = health.assess("devel", ["tip", "parent", "third"], runs)
        self.assertFalse(ok)
        self.assertIn("devel CI red at parent", message)

    def test_no_evidence_on_this_branch(self):
        for runs in ([], [run("tip", None)], [run("tip", "cancelled")],
                     [run("tip", "success", branch="main")], [run("tip", "success", event="pull_request")]):
            with self.subTest(runs=runs):
                self.assertFalse(health.assess("devel", ["tip"], runs)[0])

    def probe(self, responses, *args):
        output = io.StringIO()
        with patch.object(subprocess, "check_output", side_effect=responses) as gh, \
                redirect_stdout(output), redirect_stderr(output):
            code = health.main(["--repo", "owner/project", *args])
        commands = [call.args[0] for call in gh.call_args_list]
        for command in commands:
            self.assertEqual(command[:2], ["gh", "api"])
        return code, output.getvalue(), [command[2] for command in commands]

    def test_default_window_follows_first_parents_only(self):
        for candidate, expected in (("third", 0), ("side", 1)):
            responses = [
                json.dumps({"sha": "tip", "parents": [{"sha": "parent"}, {"sha": "side"}]}),
                json.dumps({"sha": "parent", "parents": [{"sha": "third"}]}),
                json.dumps({"workflow_runs": [run(candidate, "success")], "total_count": 1}),
            ]
            code, message, endpoints = self.probe(responses)
            self.assertEqual(code, expected, message)
            self.assertIn("repos/owner/project/commits/parent", endpoints)
            self.assertIn("/actions/workflows/ci.yml/runs?", endpoints[-1])
            self.assertIn("branch=devel", endpoints[-1])
            self.assertIn("event=push", endpoints[-1])

    def test_custom_branch_and_window_and_second_page(self):
        branch = "release/test"
        responses = [
            json.dumps({"sha": "tip", "parents": [{"sha": "older"}]}),
            json.dumps({"workflow_runs": [run("tip", "cancelled", branch=branch)], "total_count": 2}),
            json.dumps({"workflow_runs": [run("tip", "success", branch=branch)], "total_count": 2}),
        ]
        code, message, endpoints = self.probe(responses, "--branch", branch, "--k", "1")
        self.assertEqual(code, 0, message)
        self.assertIn("branch=release%2Ftest", endpoints[-1])
        self.assertIn("page=2", endpoints[-1])

    def test_older_green_rerun_cannot_override_newer_failed_push(self):
        responses = [
            json.dumps({"sha": "tip", "parents": [{"sha": "parent"}]}),
            json.dumps({"workflow_runs": [
                dict(run("parent", "success"), run_number=11, run_attempt=2),
                dict(run("tip", "failure"), run_number=12, run_attempt=1),
            ], "total_count": 2}),
        ]
        code, message, _ = self.probe(responses, "--k", "2")
        self.assertEqual(code, 1, message)
        self.assertIn("devel CI red at tip", message)

    def test_missing_commit_identity_is_never_green(self):
        responses = [
            json.dumps({"sha": "", "parents": []}),
            json.dumps({"workflow_runs": [run("", "success")], "total_count": 1}),
        ]
        self.assertEqual(self.probe(responses)[0], 2)

    def test_incomplete_or_unavailable_api_fails_closed(self):
        for error in ("{}", "not JSON", subprocess.CalledProcessError(1, "gh")):
            with self.subTest(error=error):
                code, message, _ = self.probe([error])
                self.assertEqual(code, 2)
                self.assertTrue(message)


if __name__ == "__main__":
    unittest.main()
