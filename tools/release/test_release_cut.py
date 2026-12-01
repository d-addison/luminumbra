"""Offline decision, CLI and workflow trust regressions for automatic cuts."""

import copy
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = Path(__file__).with_name("release_cut.py")
SPEC = importlib.util.spec_from_file_location("release_cut", SCRIPT)
cut = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(cut)
HEAD = "abcdef0123" * 4
OTHER = "0123456789" * 4


def inputs(**changes):
    result = dict(version_text="0.3.2-dev", branch="devel", head_sha=HEAD,
                  milestones=[dict(title="v0.3.2 — Engine/SDK foundations and separation",
                                   state="open", open_issues=0, closed_issues=4)],
                  gates=dict(commit=HEAD, results={name: "pass" for name in cut.REQUIRED_GATES}),
                  tags={})
    result.update(changes)
    return result


def job_blocks(text):
    starts = list(re.finditer(r"(?m)^  ([a-z][a-z-]*):\n", text.split("jobs:\n", 1)[1]))
    body = text.split("jobs:\n", 1)[1]
    return {match[1]: body[match.start():starts[index + 1].start() if index + 1 < len(starts) else len(body)]
            for index, match in enumerate(starts)}


class DecisionTests(unittest.TestCase):
    def noop(self, values, reason):
        decision = cut.decide(**values)
        self.assertEqual((decision.action, decision.tag, decision.sha), ("NOOP", "", ""))
        self.assertTrue(decision.reason)
        self.assertIn(reason.lower(), decision.reason.lower())

    def test_rc_and_final(self):
        for branch, version, action, tag in (
                ("devel", "0.3.2-dev\r\n", "CUT-RC", "v0.3.2-rc.1"),
                ("main", "0.3.2", "CUT-FINAL", "v0.3.2")):
            with self.subTest(branch=branch):
                decision = cut.decide(**inputs(branch=branch, version_text=version, head_sha=HEAD.upper()))
                self.assertEqual((decision.action, decision.tag, decision.sha), (action, tag, HEAD))
                self.assertTrue(decision.reason)

    def test_version_refusals_and_precedence(self):
        for version in (None, "", "0.3", "0.3.2-rc.1", "v0.3.2", "00.3.2", "0.03.2",
                        "0.3.02", "-1.2.3", "0.3.2+build", 32, [], {}):
            with self.subTest(version=version):
                self.noop(inputs(version_text=version, branch=None, milestones=None), "VERSION")

    def test_branch_and_suffix_mismatch(self):
        for branch, version in (("devel", "0.3.2"), ("main", "0.3.2-dev")):
            with self.subTest(branch=branch):
                self.noop(inputs(branch=branch, version_text=version), branch)
                self.noop(inputs(branch=branch, version_text=version), "mismatch")
        for branch in (None, "feature", "", [], {}):
            self.noop(inputs(branch=branch), "branch")

    def test_bad_head(self):
        for head in (None, "", HEAD[:-1], HEAD + "0", "g" * 40, 123, True):
            self.noop(inputs(head_sha=head), "40-hex")

    def test_milestone_title_boundaries_and_single_object(self):
        for title in ("v0.3.2", "0.3.2", "v0.3.2 — description", "v0.3.2–description",
                      "v0.3.2: description", "v0.3.2-description", "0.3.2 description"):
            values = inputs()
            milestone = values["milestones"][0]
            milestone["title"] = title
            values["milestones"] = milestone
            with self.subTest(title=title):
                self.assertEqual(cut.decide(**values).action, "CUT-RC")
        for title in ("v0.3.3", "v0.3.20", "prefix v0.3.2", "v0.3.2other", "v0.3.2.1"):
            values = inputs()
            values["milestones"][0]["title"] = title
            self.noop(values, "VERSION 0.3.2 has no milestone (mismatch)")

    def test_missing_duplicate_and_malformed_milestones(self):
        self.noop(inputs(milestones=[]), "no milestone")
        values = inputs()
        values["milestones"] *= 2
        self.noop(values, "multiple")
        for milestones in (None, "", [None], [{}], [{"title": False}], ["v0.3.2"]):
            with self.subTest(milestones=milestones):
                self.noop(inputs(milestones=milestones), "milestone")

    def test_milestone_state_and_issue_counts(self):
        cases = [("state", value, "open") for value in (None, "closed", "OPEN", True)]
        cases += [("open_issues", value, "open issues") for value in (None, True, False, "0", 0.0, -1, 1, 23)]
        cases += [("closed_issues", value, "closed issue") for value in (None, True, False, "1", 1.0, -1, 0)]
        for field, value, reason in cases:
            values = inputs()
            values["milestones"][0][field] = value
            with self.subTest(field=field, value=value):
                self.noop(values, reason)
        values = inputs()
        values["milestones"][0]["open_issues"] = 3
        self.noop(values, "milestone has 3 open issues")

    def test_tag_map_is_validated_before_gates(self):
        for tags in (None, [], "", {"v1.2.3": "short"}, {"other": True}, {None: HEAD}):
            self.noop(inputs(tags=tags, gates=None), "tags")

    def test_existing_final_blocks_both_branches(self):
        for branch, version in (("main", "0.3.2"), ("devel", "0.3.2-dev")):
            self.noop(inputs(branch=branch, version_text=version, tags={"v0.3.2": OTHER}, gates=None),
                      "already released")

    def test_final_requires_milestone_and_current_green_gates(self):
        final = inputs(branch="main", version_text="0.3.2")
        self.noop({**final, "milestones": []}, "no milestone")
        self.noop({**final, "gates": {"commit": OTHER, "results": final["gates"]["results"]}}, "stale")
        for name in cut.REQUIRED_GATES:
            for missing in (False, True):
                values = copy.deepcopy(final)
                if missing:
                    del values["gates"]["results"][name]
                else:
                    values["gates"]["results"][name] = "fail"
                self.noop(values, name)

    def test_rc_numbers_skip_gaps_and_ignore_other_tags(self):
        tags = {tag: OTHER for tag in ("v0.3.2-rc.1", "v0.3.2-rc.3", "v0.3.2-rc.0",
                                      "v0.3.2-rc.04", "v0.3.2-rc.99.extra", "v0.3.3-rc.999")}
        self.assertEqual(cut.decide(**inputs(tags=tags)).tag, "v0.3.2-rc.4")
        self.assertEqual(cut.decide(**inputs(branch="main", version_text="0.3.2", tags=tags)).tag, "v0.3.2")

    def test_same_commit_is_not_cut_twice(self):
        # The RC at this head is never re-cut; without promotion inputs nothing happens.
        self.noop(inputs(tags={"v0.3.2-rc.3": HEAD.upper()}), "v0.3.2-rc.3 was cut from this commit")
        self.noop(inputs(tags={"v0.3.2-rc.3": HEAD.upper()}, gates=None), "commit")
        for tag in ("v0.3.3-rc.3", "v0.3.2-rc.03", "v0.3.2-rc.0"):
            self.assertEqual(cut.decide(**inputs(tags={tag: HEAD})).tag, "v0.3.2-rc.1")

    def test_rc_number_carry_and_unbounded_integer_text(self):
        for number, expected in (("9", "10"), ("199", "200"), ("9" * 5000, "1" + "0" * 5000)):
            decision = cut.decide(**inputs(tags={"v0.3.2-rc." + number: OTHER}))
            self.assertEqual(decision.tag, "v0.3.2-rc." + expected)

    def test_duplicate_rc_commit_reason_is_order_independent(self):
        tags = {"v0.3.2-rc.3": HEAD, "v0.3.2-rc.1": HEAD}
        self.assertEqual(cut.decide(**inputs(tags=tags)),
                         cut.decide(**inputs(tags=dict(reversed(list(tags.items()))))))

    def test_gates_require_current_commit(self):
        for gates in (None, {}, [], {"commit": None}, {"commit": OTHER}, {"commit": HEAD[:-1]}):
            self.noop(inputs(gates=gates), "commit")
        values = inputs()
        values["gates"]["commit"] = HEAD.upper()
        self.assertEqual(cut.decide(**values).action, "CUT-RC")

    def test_missing_red_and_unknown_gate_values(self):
        for name in cut.REQUIRED_GATES:
            for value in (None, "fail", "pending", "PASS", True, [], {}):
                values = inputs()
                values["gates"]["results"][name] = value
                with self.subTest(name=name, value=value):
                    self.noop(values, name)
            values = inputs()
            del values["gates"]["results"][name]
            self.noop(values, name)
        for results in (None, [], "pass", {}):
            self.noop(inputs(gates={"commit": HEAD, "results": results}), "release-gates")
        values = inputs()
        values["gates"]["results"]["unrelated"] = "fail"
        self.assertEqual(cut.decide(**values).action, "CUT-RC")

    def promotion(self, **changes):
        values = inputs(tags={"v0.3.2-rc.2": HEAD}, main_version_text="0.3.1\n", branches=[], open_prs=[])
        values.update(changes)
        return values

    def test_promote_after_rc_cut_from_this_head(self):
        decision = cut.decide(**self.promotion())
        self.assertEqual((decision.action, decision.tag, decision.sha), ("PROMOTE", "", HEAD))
        self.assertEqual((decision.branch, decision.base, decision.version), ("release/v0.3.2", "main", "0.3.2"))
        self.assertIn("v0.3.2-rc.2", decision.reason)
        # Main without a VERSION file yet (explicit empty text) may be promoted to.
        self.assertEqual(cut.decide(**self.promotion(main_version_text="")).action, "PROMOTE")

    def test_promotion_is_red_without_its_prerequisites(self):
        # No RC at this head: the decision is an RC cut, never a promotion.
        self.assertEqual(cut.decide(**self.promotion(tags={"v0.3.2-rc.2": OTHER})).action, "CUT-RC")
        for name in cut.REQUIRED_GATES:
            values = self.promotion()
            values["gates"]["results"][name] = "fail"
            self.noop(values, name)
        values = self.promotion()
        values["milestones"][0]["open_issues"] = 1
        self.noop(values, "open issues")
        self.noop(self.promotion(gates={"commit": OTHER, "results": {n: "pass" for n in cut.REQUIRED_GATES}}), "stale")

    def test_promotion_fails_closed_on_missing_or_bad_inputs(self):
        self.noop(self.promotion(main_version_text=None), "main version input is missing")
        for text in ("garbage", "0.3.2-rc.1", 5):
            self.noop(self.promotion(main_version_text=text), "main version")
        for branches, open_prs in ((None, []), ([], None), ("release/v0.3.2", []), ([], [None]), ([7], [])):
            with self.subTest(branches=branches, open_prs=open_prs):
                self.noop(self.promotion(branches=branches, open_prs=open_prs), "required")

    def test_promotion_is_idempotent(self):
        self.noop(self.promotion(branches=["release/v0.3.2"]), "already in flight")
        self.noop(self.promotion(open_prs=["release/v0.3.2"]), "already in flight")
        self.assertEqual(cut.decide(**self.promotion(branches=["release/v0.3.1", "other"])).action, "PROMOTE")
        # Once main carries the version the promotion is over, even if the branch is gone.
        for text in ("0.3.2", "0.3.2-dev"):
            self.noop(self.promotion(main_version_text=text), "already promoted")
        self.noop(self.promotion(main_version_text="0.4.0"), "newer")

    def test_promotion_is_only_for_devel(self):
        for branch, version in (("main", "0.3.2"), ("devel", "0.3.2")):
            decision = cut.decide(**self.promotion(branch=branch, version_text=version))
            self.assertNotEqual(decision.action, "PROMOTE")

    def bump(self, **changes):
        milestones = [dict(title="v0.3.2", state="open", open_issues=0, closed_issues=4),
                      dict(title="v0.3.3 — next", state="open", open_issues=3, closed_issues=0),
                      dict(title="v0.4.0", state="open", open_issues=1, closed_issues=0)]
        values = inputs(tags={"v0.3.2": OTHER}, milestones=milestones, branches=[], open_prs=[], gates=None)
        values.update(changes)
        return values

    def test_bump_devel_after_final_tag(self):
        decision = cut.decide(**self.bump())
        self.assertEqual((decision.action, decision.sha), ("BUMP-DEVEL", HEAD))
        self.assertEqual((decision.branch, decision.base, decision.version),
                         ("release/v0.3.3-dev", "devel", "0.3.3-dev"))
        # The lowest later open milestone wins, regardless of list order or numeric width.
        milestones = [dict(title=t, state="open", open_issues=0, closed_issues=0)
                      for t in ("v0.10.0", "v0.4.0", "v0.3.9", "v0.3.1")]
        self.assertEqual(cut.decide(**self.bump(milestones=milestones)).version, "0.3.9-dev")

    def test_bump_devel_fails_closed(self):
        later = dict(title="v0.3.3", state="closed", open_issues=0, closed_issues=0)
        self.noop(self.bump(milestones=[later]), "already released")
        self.noop(self.bump(milestones=[]), "already released")
        self.noop(self.bump(branches=None), "required")
        self.noop(self.bump(branches=["release/v0.3.3-dev"]), "already in flight")
        self.noop(self.bump(open_prs=["release/v0.3.3-dev"]), "already in flight")
        # Once devel carries the next VERSION the old final tag no longer matters.
        self.assertEqual(cut.decide(**self.bump(version_text="0.3.3-dev", tags={"v0.3.2": OTHER},
                                                gates=inputs()["gates"])).action, "NOOP")

    def test_input_objects_are_unchanged(self):
        values = inputs()
        before = copy.deepcopy(values)
        cut.decide(**values)
        self.assertEqual(values, before)

    def test_parse_ls_remote(self):
        lines = [f"{OTHER}\trefs/tags/v0.3.2", f"{HEAD.upper()}\trefs/tags/v0.3.2^{{}}",
                 f"{OTHER}\trefs/tags/v0.3.2-rc.1", "", "garbage", "short refs/tags/bad",
                 f"{HEAD} refs/heads/main", f"{HEAD} refs/tags/", f"{HEAD} refs/tags/^{{}}"]
        for ordered in (lines, list(reversed(lines))):
            self.assertEqual(cut.parse_ls_remote("\r\n".join(ordered)),
                             {"v0.3.2": HEAD, "v0.3.2-rc.1": OTHER})
        self.assertEqual(cut.parse_ls_remote(None), {})

    def test_tag_matches_version_table(self):
        for version, tag, expected in (
                ("0.3.2-dev", "v0.3.2-rc.1", "0.3.2"),
                ("0.3.2-dev\r\n", "v0.3.2-rc.12", "0.3.2"),
                ("0.3.2", "v0.3.2", "0.3.2"), ("0.0.0", "v0.0.0", "0.0.0"),
                ("0.3.2-dev", "v0.3.2", None), ("0.3.2", "v0.3.2-rc.1", None),
                ("0.3.2-dev", "v0.3.3-rc.1", None), ("0.3.2", "v0.3.3", None),
                ("0.3.2-dev", "v0.3.2-rc.0", None), ("0.3.2-dev", "v0.3.2-rc.01", None),
                ("0.3.2-dev", "v0.3.2-rc.-1", None), ("0.3.2-dev", "v0.3.2-rc.1\n", None),
                ("0.3.2-rc.1", "v0.3.2-rc.1", None), ("00.3.2", "v00.3.2", None),
                (None, "v0.3.2", None), ("", "v0.3.2", None), ("0.3.2", None, None)):
            with self.subTest(version=version, tag=tag):
                self.assertEqual(cut.tag_matches_version(tag, version), expected)


class CliTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.files = {name: self.root / name for name in ("VERSION", "milestones", "gates", "tags")}
        values = inputs()
        self.files["VERSION"].write_text(values["version_text"], encoding="utf-8")
        for name in ("milestones", "gates"):
            self.files[name].write_text(json.dumps(values[name]), encoding="utf-8")
        self.files["tags"].write_text("", encoding="utf-8")

    def run_cli(self, *arguments):
        return subprocess.run([sys.executable, "-I", "-B", str(SCRIPT), *arguments],
                              cwd=self.root, capture_output=True, text=True, check=False, timeout=15)

    def decide_cli(self, *extra):
        return self.run_cli("decide", "--branch", "devel", "--head", HEAD,
                            "--version-file", str(self.files["VERSION"]),
                            "--milestones", str(self.files["milestones"]),
                            "--gates", str(self.files["gates"]), "--tags", str(self.files["tags"]), *extra)

    def test_decide_appends_github_outputs(self):
        output = self.root / "output"
        output.write_text("existing=value\n", encoding="utf-8")
        result = self.decide_cli("--github-output", str(output))
        self.assertEqual(result.returncode, 0, result.stderr)
        decision = json.loads(result.stdout)
        self.assertEqual(set(decision), {"action", "tag", "sha", "reason", "branch", "base", "version"})
        self.assertEqual(decision["action"], "CUT-RC")
        lines = output.read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines[0], "existing=value")
        self.assertEqual(dict(line.split("=", 1) for line in lines[1:]), decision)

    def candidate_cli(self, branch, head=HEAD):
        return self.run_cli("candidate", "--branch", branch, "--head", head,
                            "--version-file", str(self.files["VERSION"]), "--tags", str(self.files["tags"]))

    def test_candidate_is_the_rc_the_gates_must_qualify(self):
        other = "b" * 40
        result = self.candidate_cli("devel")
        self.assertEqual((result.returncode, result.stdout), (0, "0.3.2-rc.1\n"))
        self.files["tags"].write_text(f"{other}\trefs/tags/v0.3.2-rc.2\n", encoding="utf-8")
        self.assertEqual(self.candidate_cli("devel").stdout, "0.3.2-rc.3\n")
        self.files["tags"].write_text(
            f"{HEAD}\trefs/tags/v0.3.2-rc.1\n{other}\trefs/tags/v0.3.2-rc.2\n", encoding="utf-8")
        self.assertEqual(self.candidate_cli("devel").stdout, "0.3.2-rc.1\n")

    def test_candidate_for_main_is_the_final_and_refuses_mismatches(self):
        self.files["VERSION"].write_text("0.3.2\n", encoding="utf-8")
        self.assertEqual(self.candidate_cli("main").stdout, "0.3.2\n")
        self.assertEqual(self.candidate_cli("devel").returncode, 1)
        self.files["VERSION"].write_text("0.3.2-dev\n", encoding="utf-8")
        self.assertEqual(self.candidate_cli("main").returncode, 1)
        self.assertEqual(self.candidate_cli("devel", "short").returncode, 1)
        self.files["VERSION"].write_text("garbage\n", encoding="utf-8")
        result = self.candidate_cli("devel")
        self.assertEqual((result.returncode, result.stdout), (1, ""))

    def test_promotion_inputs_through_the_cli(self):
        self.files["tags"].write_text(f"{HEAD}\trefs/tags/v0.3.2-rc.1\n", encoding="utf-8")
        main = self.root / "main-version"
        branches = self.root / "branches"
        prs = self.root / "prs"
        main.write_text("0.3.1\n", encoding="utf-8")
        branches.write_text(f"{HEAD}\trefs/heads/release/v0.3.1\n{HEAD}\trefs/heads/devel\n", encoding="utf-8")
        prs.write_text(json.dumps([{"headRefName": "feature/x"}]), encoding="utf-8")
        extra = ("--main-version-file", str(main), "--branches", str(branches), "--open-prs", str(prs))
        decision = json.loads(self.decide_cli(*extra).stdout)
        self.assertEqual((decision["action"], decision["branch"], decision["base"], decision["version"]),
                         ("PROMOTE", "release/v0.3.2", "main", "0.3.2"))
        # Without the extra inputs the same state is a NOOP, never a promotion.
        self.assertEqual(json.loads(self.decide_cli().stdout)["action"], "NOOP")
        prs.write_text(json.dumps([{"headRefName": "release/v0.3.2"}]), encoding="utf-8")
        self.assertEqual(json.loads(self.decide_cli(*extra).stdout)["action"], "NOOP")
        prs.write_text("{garbage", encoding="utf-8")
        result = self.decide_cli(*extra)
        self.assertEqual(json.loads(result.stdout)["action"], "NOOP")
        self.assertIn("::warning::input unreadable:", result.stderr)
        self.assertEqual(cut.parse_ls_remote_heads(f"{HEAD}\trefs/heads/a/b\n{HEAD}\trefs/tags/t\njunk"), ["a/b"])

    def test_missing_and_unreadable_inputs_warn_and_noop(self):
        for name, path in self.files.items():
            original = path.read_bytes()
            for directory in (False, True):
                with self.subTest(name=name, directory=directory):
                    path.unlink()
                    if directory:
                        path.mkdir()
                    result = self.decide_cli()
                    self.assertEqual(result.returncode, 0)
                    self.assertIn("::warning::", result.stderr)
                    decision = json.loads(result.stdout)
                    self.assertEqual(decision["action"], "NOOP")
                    self.assertTrue(decision["reason"].startswith("input unreadable: "))
                    if directory:
                        path.rmdir()
                    path.write_bytes(original)

    def test_garbage_json_and_encoding_warn_and_noop(self):
        for name in ("milestones", "gates"):
            path = self.files[name]
            original = path.read_bytes()
            for invalid in (b"{garbage", b"", b"\xff"):
                path.write_bytes(invalid)
                result = self.decide_cli()
                self.assertEqual(result.returncode, 0)
                self.assertEqual(json.loads(result.stdout)["action"], "NOOP")
                self.assertIn("::warning::input unreadable:", result.stderr)
            path.write_bytes(original)
        self.files["VERSION"].write_text("garbage", encoding="utf-8")
        self.assertEqual(json.loads(self.decide_cli().stdout)["action"], "NOOP")

    def test_special_inputs_refuse_without_blocking(self):
        if hasattr(os, "mkfifo"):
            path = self.files["gates"]
            path.unlink()
            os.mkfifo(path)
            result = self.decide_cli()
            self.assertEqual(result.returncode, 0)
            self.assertEqual(json.loads(result.stdout)["action"], "NOOP")
            self.assertIn("not a regular input file", result.stderr)

    def test_unreadable_input_outputs_are_single_line(self):
        self.files["gates"] = self.root / "missing\nfile"
        output = self.root / "output"
        result = self.decide_cli("--github-output", str(output))
        self.assertEqual(result.returncode, 0)
        self.assertEqual(len(output.read_text(encoding="utf-8").splitlines()), 7)
        self.assertEqual(json.loads(result.stdout)["action"], "NOOP")

    def test_output_failure_does_not_change_exit_status(self):
        result = self.decide_cli("--github-output", str(self.root))
        self.assertEqual(result.returncode, 0)
        self.assertIn("::warning::output unwritable:", result.stderr)

    def test_check_tag_accepts_and_refuses(self):
        for version, tag, status in (("0.3.2-dev", "v0.3.2-rc.2", 0),
                                     ("0.3.2", "v0.3.2", 0),
                                     ("0.3.2-dev", "v0.3.2", 1),
                                     ("0.3.2", "v0.3.2-rc.2", 1),
                                     ("broken", "v0.3.2", 1)):
            self.files["VERSION"].write_text(version, encoding="utf-8")
            result = self.run_cli("check-tag", "--tag", tag, "--version-file", str(self.files["VERSION"]))
            self.assertEqual(result.returncode, status, result.stderr)
            self.assertEqual(result.stdout, "0.3.2\n" if status == 0 else "")
            if status:
                self.assertTrue(result.stderr)
        self.files["VERSION"].unlink()
        self.assertEqual(self.run_cli("check-tag", "--tag", "v0.3.2", "--version-file",
                                      str(self.files["VERSION"])).returncode, 1)
        self.files["VERSION"].write_bytes(b"\xff")
        self.assertEqual(self.run_cli("check-tag", "--tag", "v0.3.2", "--version-file",
                                      str(self.files["VERSION"])).returncode, 1)
        self.files["VERSION"].unlink()
        self.files["VERSION"].mkdir()
        self.assertEqual(self.run_cli("check-tag", "--tag", "v0.3.2", "--version-file",
                                      str(self.files["VERSION"])).returncode, 1)

    def test_argparse_errors_exit_two(self):
        self.assertEqual(self.run_cli("decide").returncode, 2)
        self.assertEqual(self.run_cli("check-tag").returncode, 2)


class WorkflowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        cls.release = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")

    def test_cut_triggers_and_top_level_permissions(self):
        triggers = self.workflow.split("on:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertEqual(re.findall(r"(?m)^  ([a-z_]+):", triggers), ["schedule", "workflow_dispatch"])
        self.assertIn('cron: "23 */6 * * *"', triggers)
        self.assertRegex(triggers, r"dry_run:\n(?:        .*\n)*        type: boolean\n        default: true")
        self.assertEqual(self.workflow.split("\npermissions:\n", 1)[1].split("\n\n", 1)[0], "  contents: read")
        self.assertIn("  group: release-cut\n  cancel-in-progress: false", self.workflow)

    def test_decision_is_read_only_and_trusted(self):
        jobs = job_blocks(self.workflow)
        self.assertEqual(set(jobs), {"decide", "cut", "promote", "publish"})
        decision = jobs["decide"]
        permissions = decision.split("    permissions:\n", 1)[1].split("    outputs:", 1)[0]
        self.assertEqual(dict(re.findall(r"      ([a-z-]+): ([a-z]+)", permissions)),
                         {"contents": "read", "issues": "read", "pull-requests": "read", "checks": "read", "statuses": "read"})
        self.assertNotIn("secrets.", decision)
        self.assertIn("          ref: devel", decision)
        self.assertIn("          fetch-depth: 0", decision)
        self.assertIn("          persist-credentials: false", decision)
        self.assertIn("for branch in main devel; do", decision)
        # Gates qualify the candidate version (final, or the devel RC) in a checkout of the head.
        self.assertIn('release_cut.py candidate --branch "$branch" --head "$head"', decision)
        self.assertIn('git worktree add --detach "$tree" "$head"', decision)
        self.assertIn('--repo-root "$tree"', decision)
        self.assertIn('--version "$candidate" --tag-commit "$head"', decision)
        self.assertIn('--verdicts "$tree/docs/release-gates/verdicts/v${candidate}"', decision)
        self.assertIn('"$head:docs/release-gates/v${candidate}.json"', decision)
        for output in ("action", "tag", "sha", "reason"):
            self.assertIn(f"{output}: ${{{{ steps.decide.outputs.{output} }}}}", decision)
        shell = decision.split("        run: |\n", 1)[1]
        self.assertNotIn("${{", shell)
        self.assertLess(shell.index('echo "action=NOOP"'), shell.index("git fetch"))
        self.assertIn('release_gate=fail', shell)
        self.assertIn('native_gate=fail', shell)
        for endpoint in ("rules/branches/main", "statuses", "check-runs"):
            self.assertRegex(shell, r"gh api --include --paginate [^\n]*" + endpoint)
        self.assertIn('milestones?state=all&per_page=100', shell)
        self.assertIn('--repository-id "$RELEASE_REPOSITORY_ID"', shell)

    def test_only_cut_can_write_and_dispatch(self):
        job = job_blocks(self.workflow)["cut"]
        permissions = job.split("    permissions:\n", 1)[1].split("    steps:", 1)[0]
        self.assertEqual(dict(re.findall(r"      ([a-z-]+): ([a-z]+)", permissions)),
                         {"contents": "write", "actions": "write"})
        self.assertEqual(len(re.findall(r"(?m)^      contents: write$", self.workflow)), 2)
        self.assertEqual(len(re.findall(r"(?m)^      actions: write$", self.workflow)), 1)
        self.assertIn("    environment: release-cut", job)
        self.assertIn("""contains(fromJSON('["CUT-RC","CUT-FINAL"]'), needs.decide.outputs.action)""", job)
        self.assertIn("github.event_name == 'schedule' || inputs.dry_run == false", job)
        self.assertIn('gh workflow run release.yml --ref "$TAG"\n', job)
        self.assertNotIn("publish=true", job)
        shell = job.split("        run: |\n", 1)[1]
        self.assertNotIn("${{", shell)
        self.assertLess(shell.index("git ls-remote --exit-code"), shell.index("git tag -s"))
        self.assertIn('test "$status" -ne 2', shell)
        self.assertIn('git push origin "refs/tags/$TAG"', shell)
        self.assertNotIn("--force", shell)
        for value in ("RELEASE_SIGNING_KEY", "SIGNER_NAME", "SIGNER_EMAIL"):
            self.assertIn(f'test -z "${value}"', shell)
        self.assertIn('chmod 600 "$key"', shell)
        self.assertIn("git config gpg.format ssh", shell)

    def test_release_dispatch_identity_and_publication_dependencies(self):
        triggers = self.release.split("on:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertEqual(re.findall(r"(?m)^  ([a-z_]+):", triggers), ["push", "workflow_dispatch"])
        self.assertNotIn("inputs:", triggers)
        identity = self.release.split("        id: identity\n", 1)[1].split("      - name:", 1)[0]
        self.assertIn('test "${GITHUB_REF_TYPE}" = tag', identity)
        self.assertIn('release_cut.py check-tag --tag "$GITHUB_REF_NAME" --version-file VERSION', identity)
        self.assertIn('echo "version=${GITHUB_REF_NAME#v}"', identity)
        self.assertNotIn("gate_version", self.release)
        # The validator and the verdict directory use the full version, including -rc.N.
        self.assertIn("RELEASE_VERSION: ${{ steps.identity.outputs.version }}", self.release)
        self.assertIn('--verdicts "docs/release-gates/verdicts/v${RELEASE_VERSION}"', self.release)
        self.assertNotIn("publish", job_blocks(self.release))
        self.assertNotRegex(self.release, r"gh\s+release\s+edit\b")

    def test_promotion_job_uses_a_token_that_triggers_required_checks(self):
        promote = job_blocks(self.workflow)["promote"]
        self.assertIn("""contains(fromJSON('["PROMOTE","BUMP-DEVEL"]'), needs.decide.outputs.action)""", promote)
        self.assertIn("github.event_name == 'schedule' || inputs.dry_run == false", promote)
        permissions = promote.split("    permissions:\n", 1)[1].split("    steps:", 1)[0]
        self.assertEqual(dict(re.findall(r"      ([a-z-]+): ([a-z]+)", permissions)), {"contents": "read"})
        # Pushes and pull requests by GITHUB_TOKEN do not start workflows: use the PAT for both.
        self.assertIn("token: ${{ secrets.RELEASE_PR_TOKEN }}", promote)
        self.assertIn("GH_TOKEN: ${{ secrets.RELEASE_PR_TOKEN }}", promote)
        self.assertNotIn("github.token", promote)
        shell = promote.split("        run: |\n", 1)[1]
        self.assertNotIn("${{", shell)
        self.assertNotIn("--force", shell)
        self.assertNotIn("--admin", shell)
        self.assertLess(shell.index("git ls-remote --exit-code --heads"), shell.index("git switch -c"))
        self.assertLess(shell.index("gh pr list --state open --head"), shell.index("git switch -c"))
        self.assertLess(shell.index("git push origin"), shell.index("gh pr create"))
        self.assertLess(shell.index("gh pr create"), shell.index("gh pr merge"))
        self.assertIn('git merge --no-edit -m "Merge main into $BRANCH" refs/remotes/origin/main', shell)
        self.assertIn("git config commit.gpgsign true", shell)
        self.assertIn("PROMOTE:main|BUMP-DEVEL:devel", shell)
        for outputs in ("branch", "base", "version"):
            self.assertIn(f"{outputs}: ${{{{ steps.decide.outputs.{outputs} }}}}", self.workflow)
        self.assertIn("--main-version-file main-version.txt --branches branches.txt --open-prs open-prs.json", self.workflow)

    def test_cut_workflow_publishes_only_after_release_run_succeeds(self):
        publish = job_blocks(self.workflow)["publish"]
        self.assertIn("needs: [decide, cut]", publish)
        self.assertIn("if: needs.cut.result == 'success'", publish)
        permissions = publish.split("    permissions:\n", 1)[1].split("    steps:", 1)[0]
        self.assertEqual(dict(re.findall(r"      ([a-z-]+): ([a-z]+)", permissions)),
                         {"contents": "write", "actions": "read"})
        self.assertNotIn("secrets.", publish)
        self.assertNotIn("${{", publish.split("        run: |\n", 1)[1])
        shell = publish.split("        run: |\n", 1)[1]
        self.assertLess(shell.index("gh run watch"), shell.index("gh release edit"))
        self.assertIn("--exit-status", shell)
        for job in ("Signed source release", "Publish enabled binary packages"):
            self.assertIn(job, shell)
        self.assertIn('test "$is_draft" = true', shell)
        self.assertIn('gh release edit "$TAG" --draft=false --prerelease', shell)
        self.assertIn('gh release edit "$TAG" --draft=false --latest', shell)

    def test_ci_registrations(self):
        source = (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8")
        self.assertIn('"tools/release/test_release_cut.py"', source.split("PYTHON_MODULES", 1)[0])
        self.assertIn('"tools/release/release_cut.py"', source.split("PYTHON_MODULES", 1)[1].split("AUTHORING_", 1)[0])
        self.assertIn('"tools/release/release_cut.py"', source.split("CI_ENTRYPOINTS =", 1)[1])


if __name__ == "__main__":
    unittest.main()
