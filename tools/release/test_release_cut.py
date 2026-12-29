"""Offline decision, CLI and workflow trust regressions for automatic cuts."""

import copy
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = Path(__file__).resolve().with_name("release_cut.py")
sys.path.insert(0, str(ROOT / "tools" / "release"))
sys.path.insert(0, str(ROOT / "tools" / "ci"))
import ci_shell  # noqa: E402

# On Windows a bare bash resolves to the System32 WSL shim before Git Bash on PATH. Under the
# runner's service account it has no distribution and exits 1 without running the step.
BASH = ci_shell.bash_executable()


def stub_path_header(directory):
    """Shell lines that put the stub directory first on PATH inside the step script.

    Git for Windows' launcher prepends its own /mingw64/bin and /usr/bin to PATH, so the real git
    would win over a stub placed on PATH from Python; prepending inside the script keeps it first.
    """
    quoted = shlex.quote(directory.as_posix())
    if sys.platform == "win32":
        return f'export PATH="$(cygpath -u {quoted}):$PATH"\n'
    return f'export PATH={quoted}:"$PATH"\n'


SPEC = importlib.util.spec_from_file_location("release_cut", SCRIPT)
cut = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(cut)
GATE_SPEC = importlib.util.spec_from_file_location("validate_release_gates",
                                                   Path(__file__).with_name("validate_release_gates.py"))
gate = importlib.util.module_from_spec(GATE_SPEC)
GATE_SPEC.loader.exec_module(gate)
HEAD = "abcdef0123" * 4
OTHER = "0123456789" * 4


# These tests use 0.x versions as fixtures but pin the gates that apply from 1.0.0.
from_1_0_rule = patch.object(
    cut, "required_gates", lambda branch, core: cut.PROMOTE_GATES if branch == "devel" else cut.REQUIRED_GATES)


def inputs(**changes):
    """Decision inputs for devel at 0.3.2-dev with every gate green."""
    result = dict(version_text="0.3.2-dev", branch="devel", head_sha=HEAD,
                  milestones=[dict(title="v0.3.2 — Engine/SDK foundations and separation",
                                   state="open", open_issues=0, closed_issues=4)],
                  gates=dict(commit=HEAD, results={name: "pass" for name in
                             ("main-checks", "release-gates", "native-evidence", "windows-self-hosted",
                              "windows-hosted")}),
                  tags={})
    result.update(changes)
    return result


def main_inputs(**changes):
    """Decision inputs for main at 0.3.2-rc.1 with every gate green."""
    return inputs(**{"branch": "main", "version_text": "0.3.2-rc.1", **changes})


def published(*tags):
    return [dict(tagName=tag, isDraft=False) for tag in tags]


def job_blocks(text):
    starts = list(re.finditer(r"(?m)^  ([a-z][a-z-]*):\n", text.split("jobs:\n", 1)[1]))
    body = text.split("jobs:\n", 1)[1]
    return {match[1]: body[match.start():starts[index + 1].start() if index + 1 < len(starts) else len(body)]
            for index, match in enumerate(starts)}


def release_script(block):
    """The shell of the step that signs and dispatches (cut) or the first run step (other jobs).

    The cut job starts with a read-only guard step that proves the decided commit is on
    main; its shell is covered separately and is not the release script.
    """
    marker = "      - name: Sign tag and dispatch release\n"
    if marker in block:
        block = block.split(marker, 1)[1]
    return block.split("        run: |\n", 1)[1]


class PromotionRatchetPreflightTests(unittest.TestCase):
    def test_promote_refuses_unproven_selection_before_publishing(self):
        # Missing devel proof must never admit a potentially whole-release selection.
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, "-B", str(SCRIPT), "promotion-preflight",
                                     "--repo-root", directory, "--branch", "release/v1.2.3-rc.1",
                                     "--base", "main", "--candidate", "HEAD"],
                                    capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("selection may defer", result.stderr)
        self.assertIn("devel", result.stderr)


class DecisionTests(unittest.TestCase):
    def noop(self, values, reason):
        decision = cut.decide(**values)
        self.assertEqual((decision.action, decision.tag, decision.sha), ("NOOP", "", ""))
        self.assertTrue(decision.reason)
        self.assertIn(reason.lower(), decision.reason.lower())

    def test_in_progress_required_check_decides_waiting(self):
        checks = [{"total_count": 1, "check_runs": [{
            "id": 1, "name": "Linux", "head_sha": HEAD,
            "status": "in_progress", "conclusion": None}]}]
        with self.assertRaises(gate.GateError) as failure:
            gate.validate_check_runs(checks, (("Linux", None),), HEAD, [])
        self.assertIn(f"waiting for CI on {HEAD}", str(failure.exception))
        values = main_inputs()
        values["gates"]["results"] = {"release-gates": "waiting", "native-evidence": "fail"}
        self.noop(values, f"waiting for CI on {HEAD}")

    def test_rc_and_final_are_cut_on_main(self):
        for version, action, tag in (("0.3.2-rc.1\r\n", "CUT-RC", "v0.3.2-rc.1"),
                                     ("0.3.2-rc.12", "CUT-RC", "v0.3.2-rc.12"),
                                     ("0.3.2", "CUT-FINAL", "v0.3.2")):
            with self.subTest(version=version):
                decision = cut.decide(**inputs(branch="main", version_text=version, head_sha=HEAD.upper()))
                self.assertEqual((decision.action, decision.tag, decision.sha), (action, tag, HEAD))
                self.assertTrue(decision.reason)
                self.assertEqual((decision.branch, decision.base, decision.version), ("", "", ""))

    def test_devel_never_yields_a_cut(self):
        # The validator qualifies only commits on main, so a tag at the devel head can
        # never be released. No devel state, however green, may produce a cut action.
        tag_sets = ({}, {"v0.3.2-rc.1": OTHER}, {"v0.3.2-rc.1": HEAD}, {"v0.3.2": OTHER},
                    {"v0.3.2-rc.1": HEAD, "v0.3.2-rc.2": OTHER})
        for tags in tag_sets:
            for main_version in (None, "", "0.3.1", "0.3.2-rc.1", "0.3.2"):
                for in_main in (None, True, False):
                    with self.subTest(tags=tags, main=main_version, in_main=in_main):
                        decision = cut.decide(**inputs(tags=tags, main_version_text=main_version, branches=[],
                                                       open_prs=[], devel_in_main=in_main, releases=[]))
                        self.assertNotIn(decision.action, ("CUT-RC", "CUT-FINAL"))
                        self.assertEqual(decision.tag, "")
        # Without promotion inputs the green default state is a refusal, never an RC.
        self.noop(inputs(), "main version input is missing")

    def test_version_refusals_and_precedence(self):
        for version in (None, "", "0.3", "0.3.2-rc.0", "0.3.2-rc.01", "0.3.2-rc", "0.3.2-rc.1.2",
                        "0.3.2-beta.1", "v0.3.2", "00.3.2", "0.03.2",
                        "0.3.02", "-1.2.3", "0.3.2+build", 32, [], {}):
            with self.subTest(version=version):
                self.noop(inputs(version_text=version, branch=None, milestones=None), "VERSION")

    def test_branch_and_suffix_mismatch(self):
        for branch, version in (("devel", "0.3.2"), ("devel", "0.3.2-rc.1"), ("main", "0.3.2-dev")):
            with self.subTest(branch=branch, version=version):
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
            values = main_inputs()
            milestone = values["milestones"][0]
            milestone["title"] = title
            values["milestones"] = milestone
            with self.subTest(title=title):
                self.assertEqual(cut.decide(**values).action, "CUT-RC")
        for title in ("v0.3.3", "v0.3.20", "prefix v0.3.2", "v0.3.2other", "v0.3.2.1"):
            values = main_inputs()
            values["milestones"][0]["title"] = title
            self.noop(values, "VERSION 0.3.2 has no milestone (mismatch)")

    def test_missing_duplicate_and_malformed_milestones(self):
        self.noop(main_inputs(milestones=[]), "no milestone")
        values = main_inputs()
        values["milestones"] *= 2
        self.noop(values, "multiple")
        for milestones in (None, "", [None], [{}], [{"title": False}], ["v0.3.2"]):
            with self.subTest(milestones=milestones):
                self.noop(main_inputs(milestones=milestones), "milestone")

    def test_milestone_state_and_issue_counts(self):
        cases = [("state", value, "open") for value in (None, "closed", "OPEN", True)]
        cases += [("open_issues", value, "open issues") for value in (None, True, False, "0", 0.0, -1, 1, 23)]
        cases += [("closed_issues", value, "closed issue") for value in (None, True, False, "1", 1.0, -1, 0)]
        for field, value, reason in cases:
            for make in (main_inputs, self.promotion):
                values = make()
                values["milestones"][0][field] = value
                with self.subTest(field=field, value=value, make=make.__name__):
                    self.noop(values, reason)
        values = main_inputs()
        values["milestones"][0]["open_issues"] = 3
        self.noop(values, "milestone has 3 open issues")

    def test_tag_map_is_validated_before_gates(self):
        for tags in (None, [], "", {"v1.2.3": "short"}, {"other": True}, {None: HEAD}):
            self.noop(main_inputs(tags=tags, gates=None), "tags")

    def test_existing_final_blocks_main(self):
        for version in ("0.3.2", "0.3.2-rc.1"):
            self.noop(main_inputs(version_text=version, tags={"v0.3.2": OTHER}, gates=None), "already released")
        self.noop(inputs(tags={"v0.3.2": OTHER}, gates=None), "already released")

    @from_1_0_rule
    def test_final_requires_milestone_and_current_green_gates(self):
        for version in ("0.3.2", "0.3.2-rc.1"):
            final = main_inputs(version_text=version)
            self.noop({**final, "milestones": []}, "no milestone")
            self.noop({**final, "gates": {"commit": OTHER, "results": final["gates"]["results"]}}, "stale")
            for name in cut.REQUIRED_GATES:
                for missing in (False, True):
                    values = copy.deepcopy(final)
                    if missing:
                        del values["gates"]["results"][name]
                    else:
                        values["gates"]["results"][name] = "fail"
                    with self.subTest(version=version, gate=name, missing=missing):
                        self.noop(values, name)

    def test_main_cuts_the_rc_in_version_whatever_other_tags_exist(self):
        tags = {tag: OTHER for tag in ("v0.3.2-rc.0", "v0.3.2-rc.04", "v0.3.2-rc.99.extra", "v0.3.3-rc.999",
                                      "v0.3.1-rc.1", "v0.3.2-rc.7")}
        self.assertEqual(cut.decide(**main_inputs(tags=tags)).tag, "v0.3.2-rc.1")
        self.assertEqual(cut.decide(**main_inputs(version_text="0.3.2-rc.12", tags=tags)).tag, "v0.3.2-rc.12")
        self.assertEqual(cut.decide(**main_inputs(version_text="0.3.2", tags=tags)).tag, "v0.3.2")

    def test_an_rc_is_never_cut_twice(self):
        # The RC named by VERSION already exists: at another commit it is a refusal.
        self.noop(main_inputs(tags={"v0.3.2-rc.1": OTHER}), "already exists at another commit")
        # At this head it is a finalization candidate or a resumption, never another cut.
        decision = cut.decide(**main_inputs(tags={"v0.3.2-rc.1": HEAD.upper()}, branches=[], open_prs=[],
                                            releases=None))
        self.assertEqual(decision.action, "NOOP")
        for releases in ([], published("v0.3.2-rc.2")):
            decision = cut.decide(**main_inputs(tags={"v0.3.2-rc.1": HEAD.upper()}, branches=[], open_prs=[],
                                                releases=releases))
            self.assertEqual((decision.action, decision.tag), ("RESUME-CUT", "v0.3.2-rc.1"))
        for tag in ("v0.3.3-rc.1", "v0.3.2-rc.01", "v0.3.2-rc.0", "v0.3.2-rc.2"):
            self.assertEqual(cut.decide(**main_inputs(tags={tag: HEAD})).tag, "v0.3.2-rc.1")

    def test_windows_evidence_is_required_only_from_1_0(self):
        for branch in ("devel", "main"):
            full = cut.PROMOTE_GATES if branch == "devel" else cut.REQUIRED_GATES
            for core in ("0.3.3", "0.9.0", "0.99.99"):
                self.assertEqual(cut.required_gates(branch, core), ("release-gates",))
            for core in ("1.0.0", "1.2.3", "10.0.0"):
                self.assertEqual(cut.required_gates(branch, core), full)
        ci_only = dict(commit=HEAD, results={"main-checks": "pass", "release-gates": "pass", "native-evidence": "fail",
                                             "windows-self-hosted": "fail", "windows-hosted": "fail"})
        self.assertEqual(cut.decide(**main_inputs(gates=ci_only)).action, "CUT-RC")
        one = dict(version_text="1.0.0-rc.1", milestones=[dict(
            title="v1.0.0", state="open", open_issues=0, closed_issues=4)])
        self.noop(main_inputs(gates=ci_only, **one), "native-evidence")
        self.assertEqual(cut.decide(**main_inputs(**one)).tag, "v1.0.0-rc.1")
        ci_only["results"]["release-gates"] = "fail"
        self.noop(main_inputs(gates=ci_only), "release-gates")

    def test_gates_require_current_commit(self):
        for gates in (None, {}, [], {"commit": None}, {"commit": OTHER}, {"commit": HEAD[:-1]}):
            self.noop(main_inputs(gates=gates), "commit")
        values = main_inputs()
        values["gates"]["commit"] = HEAD.upper()
        self.assertEqual(cut.decide(**values).action, "CUT-RC")

    @from_1_0_rule
    def test_missing_red_and_unknown_gate_values(self):
        for name in cut.REQUIRED_GATES:
            for value in (None, "fail", "pending", "PASS", True, [], {}):
                values = main_inputs()
                values["gates"]["results"][name] = value
                with self.subTest(name=name, value=value):
                    self.noop(values, name)
            values = main_inputs()
            del values["gates"]["results"][name]
            self.noop(values, name)
        for results in (None, [], "pass", {}):
            self.noop(main_inputs(gates={"commit": HEAD, "results": results}), "release-gates")
        values = main_inputs()
        values["gates"]["results"]["unrelated"] = "fail"
        self.assertEqual(cut.decide(**values).action, "CUT-RC")

    def promotion(self, **changes):
        """Devel at 0.3.2-dev, main at the older 0.3.1, no RC yet."""
        values = inputs(main_version_text="0.3.1\n", branches=[], open_prs=[], devel_in_main=False)
        values.update(changes)
        return values

    def test_promote_writes_the_first_rc_into_version(self):
        decision = cut.decide(**self.promotion())
        self.assertEqual((decision.action, decision.tag, decision.sha), ("PROMOTE", "", HEAD))
        self.assertEqual((decision.branch, decision.base, decision.version),
                         ("release/v0.3.2-rc.1", "main", "0.3.2-rc.1"))
        # Main without a VERSION file yet (explicit empty text) may be promoted to.
        self.assertEqual(cut.decide(**self.promotion(main_version_text="")).version, "0.3.2-rc.1")

    def test_promote_numbers_the_rc_past_every_existing_one(self):
        for tags, main, expected in (
                ({"v0.3.2-rc.1": OTHER}, "0.3.2-rc.1", "0.3.2-rc.2"),
                ({"v0.3.2-rc.1": OTHER, "v0.3.2-rc.3": OTHER}, "0.3.2-rc.3", "0.3.2-rc.4"),
                # An untagged RC on main is superseded: devel has changes it never carried.
                ({}, "0.3.2-rc.1", "0.3.2-rc.2"),
                ({"v0.3.2-rc.1": OTHER}, "0.3.2-rc.4", "0.3.2-rc.5"),
                # Other versions, malformed numbers and gaps do not count.
                ({tag: OTHER for tag in ("v0.3.2-rc.1", "v0.3.2-rc.3", "v0.3.2-rc.0", "v0.3.2-rc.04",
                                         "v0.3.2-rc.99.extra", "v0.3.3-rc.999", "v0.3.1-rc.9")},
                 "0.3.1", "0.3.2-rc.4"),
                ({"v0.3.2-rc.9": OTHER}, "0.3.2-rc.9", "0.3.2-rc.10"),
                ({"v0.3.2-rc.199": OTHER}, "0.3.1", "0.3.2-rc.200"),
                ({"v0.3.2-rc." + "9" * 5000: OTHER}, "0.3.1", "0.3.2-rc.1" + "0" * 5000)):
            with self.subTest(tags=list(tags)[:2], main=main):
                decision = cut.decide(**self.promotion(tags=tags, main_version_text=main))
                self.assertEqual((decision.action, decision.version), ("PROMOTE", expected))
                self.assertEqual(decision.branch, "release/v" + expected)

    def test_an_rc_fix_on_devel_is_promoted_as_the_next_rc(self):
        # rc.1 was cut and published from main; a fix then landed on devel.
        values = self.promotion(tags={"v0.3.2-rc.1": OTHER}, main_version_text="0.3.2-rc.1\n",
                                releases=published("v0.3.2-rc.1"))
        decision = cut.decide(**values)
        self.assertEqual((decision.action, decision.branch, decision.base, decision.version),
                         ("PROMOTE", "release/v0.3.2-rc.2", "main", "0.3.2-rc.2"))
        # The same state with the devel head already inside main has nothing to promote.
        self.noop({**values, "devel_in_main": True}, "already promoted")

    def test_promotion_is_red_without_its_prerequisites(self):
        values = self.promotion()
        values["gates"]["results"]["release-gates"] = "fail"
        self.noop(values, "release-gates")
        # Native evidence cannot exist before main carries the RC; Windows proof is still required.
        values = self.promotion()
        values["gates"]["results"] = {name: "pass" for name in cut.PROMOTE_GATES}
        self.assertEqual(cut.decide(**values).action, "PROMOTE")
        self.noop(self.promotion(gates={"commit": OTHER, "results": {n: "pass" for n in cut.REQUIRED_GATES}}), "stale")
        self.noop(self.promotion(milestones=[]), "no milestone")

    @from_1_0_rule
    def test_windows_evidence_is_required_for_promotion_and_hosted_for_cuts(self):
        for name in ("windows-self-hosted", "windows-hosted"):
            for value in (None, "fail", "skipped", "neutral", "success", True):
                with self.subTest(gate=name, value=value):
                    values = self.promotion()
                    if value is None:
                        del values["gates"]["results"][name]
                    else:
                        values["gates"]["results"][name] = value
                    self.noop(values, name)
                    if name == "windows-hosted":
                        values = main_inputs()
                        values["gates"]["results"][name] = value
                        self.noop(values, name)

    def test_promotion_fails_closed_on_missing_or_bad_inputs(self):
        self.noop(self.promotion(main_version_text=None), "main version input is missing")
        for value in (None, "true", 1, 0):
            self.noop(self.promotion(devel_in_main=value), "devel head is required")
        for text in ("garbage", "0.3.2-beta.1", 5):
            self.noop(self.promotion(main_version_text=text), "main version")
        self.noop(self.promotion(main_version_text="0.3.2-dev"), "must not be a -dev")
        for branches, open_prs in ((None, []), ([], None), ("release/v0.3.2", []), ([], [None]), ([7], [])):
            with self.subTest(branches=branches, open_prs=open_prs):
                self.noop(self.promotion(branches=branches, open_prs=open_prs), "required")

    def test_promotion_is_idempotent(self):
        self.noop(self.promotion(branches=["release/v0.3.2-rc.1"]), "already in flight")
        self.noop(self.promotion(open_prs=["release/v0.3.2-rc.1"]), "already in flight")
        # Any open release pull request for this version blocks it, including a finalization.
        for name in ("release/v0.3.2", "release/v0.3.2-rc.7"):
            self.noop(self.promotion(open_prs=[name]), "already in flight")
        # Merged branches may persist; only the exact name of this promotion matters.
        for branches in (["release/v0.3.1", "other", "release/v0.3.2", "release/v0.3.2-rc.7"],):
            self.assertEqual(cut.decide(**self.promotion(branches=branches)).action, "PROMOTE")
        # Once main carries the final version, or the devel head is in main, the promotion is over.
        self.noop(self.promotion(main_version_text="0.3.2"), "already promoted")
        self.noop(self.promotion(devel_in_main=True), "already promoted")
        self.noop(self.promotion(main_version_text="0.4.0"), "newer")
        self.noop(self.promotion(main_version_text="0.4.0-rc.1"), "newer")

    def test_promotion_is_only_for_devel(self):
        for branch, version in (("main", "0.3.2"), ("main", "0.3.2-rc.1"), ("devel", "0.3.2")):
            decision = cut.decide(**self.promotion(branch=branch, version_text=version))
            self.assertNotEqual(decision.action, "PROMOTE")

    def finalization(self, **changes):
        """Main at 0.3.2-rc.1, tagged at its head, release published."""
        values = main_inputs(tags={"v0.3.2-rc.1": HEAD}, branches=[], open_prs=[],
                             releases=published("v0.3.2-rc.1"), main_version_text="0.3.2-rc.1",
                             devel_version_text="0.3.2-dev", devel_in_main=True)
        values.update(changes)
        return values

    def test_finalize_promotes_main_from_the_published_rc_to_the_final(self):
        decision = cut.decide(**self.finalization())
        self.assertEqual((decision.action, decision.tag, decision.sha), ("FINALIZE", "", HEAD))
        self.assertEqual((decision.branch, decision.base, decision.version), ("release/v0.3.2", "main", "0.3.2"))
        self.assertIn("v0.3.2-rc.1", decision.reason)

    def test_finalize_waits_for_same_core_changes_to_be_repromoted(self):
        values = self.finalization(devel_in_main=False)
        self.noop(values, "re-promotion as rc.N+1")
        for version in ("0.3.2", "0.3.2-rc.2"):
            with self.subTest(version=version):
                self.noop({**values, "devel_version_text": version}, "re-promotion as rc.N+1")
        # Model the workflow's first non-NOOP decision: it must reach devel.
        promotion = self.promotion(tags=values["tags"], main_version_text=values["version_text"])
        decisions = [cut.decide(**state) for state in (values, promotion)]
        first = next(decision for decision in decisions if decision.action != "NOOP")
        self.assertEqual((first.action, first.version), ("PROMOTE", "0.3.2-rc.2"))
        promotion["gates"]["results"]["release-gates"] = "fail"
        self.assertEqual([cut.decide(**state).action for state in (values, promotion)], ["NOOP", "NOOP"])

    def test_finalize_allows_same_core_already_in_main(self):
        self.assertEqual(cut.decide(**self.finalization(devel_in_main=True)).action, "FINALIZE")

    def test_finalize_allows_other_devel_cores(self):
        for version in ("0.3.1-dev", "0.3.3-dev\r\n", "0.4.0-dev", "0.10.0-dev", "1.0.0-dev"):
            for in_main in (False, True):
                with self.subTest(version=version, in_main=in_main):
                    self.assertEqual(cut.decide(**self.finalization(
                        devel_version_text=version, devel_in_main=in_main)).action, "FINALIZE")

    def test_finalize_refuses_missing_devel_version(self):
        values = self.finalization()
        del values["devel_version_text"]
        self.noop(values, "devel VERSION")

    def test_finalize_refuses_malformed_devel_version(self):
        for version in (None, "", "0.3", "0.3.2-de", "0.3.2-dev\n0.3.3-dev", "00.3.2-dev",
                        "0.3.2-rc.0", "garbage", 7, True, [], {}):
            for in_main in (False, True):
                with self.subTest(version=version, in_main=in_main):
                    self.noop(self.finalization(devel_version_text=version, devel_in_main=in_main),
                              "devel VERSION")

    def test_finalize_refuses_unknown_ancestry(self):
        for value in (None, "false", "true", 0, 1, [], {}):
            with self.subTest(value=value):
                self.noop(self.finalization(devel_in_main=value), "devel head is required")

    @from_1_0_rule
    def test_finalize_needs_a_published_release_and_green_gates(self):
        for releases in (None, "x", [None], [{"tagName": "v0.3.2-rc.1"}], [{"tagName": "v0.3.2-rc.1", "isDraft": "no"}]):
            self.noop(self.finalization(releases=releases), "release list is required")
        # An unpublished release resumes dispatch and publication instead of finalizing.
        for releases in ([], published("v0.3.2-rc.2", "v0.3.1"),
                         [dict(tagName="v0.3.2-rc.1", isDraft=True)]):
            decision = cut.decide(**self.finalization(releases=releases))
            self.assertEqual((decision.action, decision.tag, decision.sha), ("RESUME-CUT", "v0.3.2-rc.1", HEAD))
        values = self.finalization()
        values["gates"]["results"]["native-evidence"] = "fail"
        self.noop(values, "native-evidence")
        self.noop(self.finalization(gates={"commit": OTHER, "results": {n: "pass" for n in cut.REQUIRED_GATES}}), "stale")
        values = self.finalization()
        values["milestones"][0]["open_issues"] = 1
        self.noop(values, "open issues")

    def test_finalize_is_idempotent_and_fails_closed(self):
        for branches, open_prs in ((None, []), ([], None)):
            self.noop(self.finalization(branches=branches, open_prs=open_prs), "required")
        self.noop(self.finalization(branches=["release/v0.3.2"]), "already in flight")
        self.noop(self.finalization(open_prs=["release/v0.3.2"]), "already in flight")
        self.noop(self.finalization(open_prs=["release/v0.3.2-rc.2"]), "already in flight")
        self.assertEqual(cut.decide(**self.finalization(branches=["release/v0.3.2-rc.1"])).action, "FINALIZE")
        # Once main carries the final version the next decision is the final cut.
        final = main_inputs(version_text="0.3.2", tags={"v0.3.2-rc.1": OTHER})
        self.assertEqual((cut.decide(**final).action, cut.decide(**final).tag), ("CUT-FINAL", "v0.3.2"))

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

    def final_cut(self, **changes):
        """Main at 0.3.2, tagged v0.3.2 at its head, with no release yet."""
        values = main_inputs(version_text="0.3.2", tags={"v0.3.2": HEAD}, branches=[], open_prs=[], releases=[])
        values.update(changes)
        return values

    def test_resume_cut_covers_a_tag_whose_dispatch_failed(self):
        # The tag push succeeded and the release dispatch failed: no release exists for the tag.
        for values, tag in ((self.final_cut(), "v0.3.2"), (self.finalization(releases=[]), "v0.3.2-rc.1")):
            for releases in ([], published("v0.3.1"), [dict(tagName=tag, isDraft=True)]):
                with self.subTest(tag=tag, releases=releases):
                    decision = cut.decide(**{**values, "releases": releases})
                    self.assertEqual((decision.action, decision.tag, decision.sha), ("RESUME-CUT", tag, HEAD))
                    self.assertTrue(decision.reason)
        # A published release resumes nothing: the final is released, the RC finalizes.
        self.noop(self.final_cut(releases=published("v0.3.2")), "already released")
        self.assertEqual(cut.decide(**self.finalization()).action, "FINALIZE")

    @from_1_0_rule
    def test_resume_cut_verifies_the_tag_target_the_gates_and_the_release_list(self):
        self.noop(self.final_cut(tags={"v0.3.2": OTHER}), "already released")
        self.noop(self.finalization(tags={"v0.3.2-rc.1": OTHER}, releases=[]), "another commit")
        for values in (self.final_cut(), self.finalization(releases=[])):
            stale = {**values, "gates": {"commit": OTHER, "results": values["gates"]["results"]}}
            self.noop(stale, "stale")
            failed = copy.deepcopy(values)
            failed["gates"]["results"]["native-evidence"] = "fail"
            self.noop(failed, "native-evidence")
        # An unreadable or missing release list never resumes: it cannot tell a missing release from a hidden one.
        for releases in (None, "x", [None], [{"tagName": "v0.3.2"}], [{"tagName": "v0.3.2", "isDraft": "no"}]):
            self.noop(self.final_cut(releases=releases), "already released")
        # The final tag at a head other than main's version kind is no resumption.
        self.noop(main_inputs(tags={"v0.3.2": HEAD}, releases=[]), "already released")

    def test_resume_cut_does_not_depend_on_the_milestone_once_the_tag_exists(self):
        for values in (self.final_cut(), self.finalization(releases=[])):
            for milestones in ([], [dict(title="v0.3.2", state="closed", open_issues=2, closed_issues=0)]):
                with self.subTest(milestones=milestones):
                    self.assertEqual(cut.decide(**{**values, "milestones": milestones}).action, "RESUME-CUT")
        # Finalization still waits for an empty milestone.
        values = self.finalization()
        values["milestones"][0]["open_issues"] = 1
        self.noop(values, "open issues")

    def test_resume_cut_is_never_a_second_cut_or_a_devel_action(self):
        for action in (cut.decide(**self.final_cut()), cut.decide(**self.finalization(releases=[]))):
            self.assertNotIn(action.action, ("CUT-RC", "CUT-FINAL"))
        devel = cut.decide(**inputs(tags={"v0.3.2": HEAD}, branches=[], open_prs=[], releases=[], gates=None,
                                    milestones=[dict(title="v0.3.2", state="open", open_issues=0, closed_issues=1),
                                                dict(title="v0.3.3", state="open", open_issues=1, closed_issues=0)]))
        self.assertEqual(devel.action, "BUMP-DEVEL")

    def test_resume_pr_recovers_a_branch_pushed_without_its_pull_request(self):
        for name, build, action_version in (
                ("release/v0.3.2-rc.1", self.promotion, "0.3.2-rc.1"),
                ("release/v0.3.2", self.finalization, "0.3.2"),
                ("release/v0.3.3-dev", self.bump, "0.3.3-dev")):
            values = build(branches=[name], resumable_branches=[name])
            with self.subTest(branch=name):
                decision = cut.decide(**values)
                self.assertEqual((decision.action, decision.tag, decision.sha), ("RESUME-PR", "", HEAD))
                self.assertEqual((decision.branch, decision.version), (name, action_version))
                self.assertEqual(decision.base, "devel" if name.endswith("-dev") else "main")
                # Without the verified-match input the branch is still refused as in flight.
                self.noop({**values, "resumable_branches": None}, "already in flight")
                self.noop({**values, "resumable_branches": []}, "already in flight")
                self.noop({**values, "resumable_branches": ["release/v9.9.9"]}, "already in flight")
                self.noop({**values, "resumable_branches": "release"}, "already in flight")
                self.noop({**values, "resumable_branches": [name, 7]}, "already in flight")
                # An open pull request for the name, or for the same version, means it is in flight.
                self.noop({**values, "open_prs": [name]}, "already in flight")
        for values in (self.promotion(branches=["release/v0.3.2-rc.1"], resumable_branches=["release/v0.3.2-rc.1"],
                                      open_prs=["release/v0.3.2"]),
                       self.finalization(branches=["release/v0.3.2"], resumable_branches=["release/v0.3.2"],
                                         open_prs=["release/v0.3.2-rc.2"])):
            self.noop(values, "already in flight")
        # A branch that does not exist is never resumed, whatever the list says.
        self.assertEqual(cut.decide(**self.promotion(resumable_branches=["release/v0.3.2-rc.1"])).action, "PROMOTE")

    def test_resume_pr_keeps_the_other_refusals(self):
        values = self.promotion(branches=["release/v0.3.2-rc.1"], resumable_branches=["release/v0.3.2-rc.1"])
        values["gates"]["results"]["release-gates"] = "fail"
        self.noop(values, "release-gates")
        self.noop({**values, "gates": inputs()["gates"], "devel_in_main": True}, "already promoted")
        self.noop({**values, "gates": inputs()["gates"], "branches": None}, "required")

    def test_input_objects_are_unchanged(self):
        for values in (inputs(), main_inputs(), self.promotion(), self.finalization(), self.final_cut(),
                       self.promotion(branches=["release/v0.3.2-rc.1"], resumable_branches=["release/v0.3.2-rc.1"])):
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
                ("0.3.2-rc.1", "v0.3.2-rc.1", "0.3.2-rc.1"),
                ("0.3.2-rc.12\r\n", "v0.3.2-rc.12", "0.3.2-rc.12"),
                ("0.3.2", "v0.3.2", "0.3.2"), ("0.0.0", "v0.0.0", "0.0.0"),
                # devel's -dev VERSION is never taggable, whatever the tag.
                ("0.3.2-dev", "v0.3.2-rc.1", None), ("0.3.2-dev", "v0.3.2", None),
                ("0.3.2-dev", "v0.3.2-dev", None),
                ("0.3.2", "v0.3.2-rc.1", None), ("0.3.2-rc.1", "v0.3.2", None),
                ("0.3.2-rc.1", "v0.3.2-rc.2", None), ("0.3.2-rc.1", "v0.3.3-rc.1", None),
                ("0.3.2", "v0.3.3", None),
                ("0.3.2-rc.0", "v0.3.2-rc.0", None), ("0.3.2-rc.01", "v0.3.2-rc.01", None),
                ("0.3.2-rc.1", "v0.3.2-rc.1\n", None),
                ("00.3.2", "v00.3.2", None),
                (None, "v0.3.2", None), ("", "v0.3.2", None), ("0.3.2", None, None)):
            with self.subTest(version=version, tag=tag):
                self.assertEqual(cut.tag_matches_version(tag, version), expected)

    def test_candidate_version_is_the_main_version_only(self):
        for version, branch, expected in (
                ("0.3.2-rc.1\r\n", "main", "0.3.2-rc.1"), ("0.3.2", "main", "0.3.2"),
                ("0.3.2-dev", "devel", None), ("0.3.2-rc.1", "devel", None), ("0.3.2", "devel", None),
                ("0.3.2-dev", "main", None), ("garbage", "main", None), (None, "main", None),
                ("0.3.2", "feature", None)):
            with self.subTest(version=version, branch=branch):
                self.assertEqual(cut.candidate_version(version, branch, HEAD), expected)
        self.assertIsNone(cut.candidate_version("0.3.2", "main", HEAD[:-1]))


class WindowsEvidenceTests(unittest.TestCase):
    NOW = "2026-12-08T04:00:00Z"
    # Recorded schedule API snapshot from issue #2073 (before the first run):
    GAP_RUNS = json.loads('{"total_count":0,"workflow_runs":[]}')
    # Recorded API fields from the first scheduled run, December 7. Tests below
    # replay its shape with explicit green/red jobs and commit-bound artifacts.
    RUN = json.loads('''{"id":47947880951,"workflow_id":398983695,
      "path":".github/workflows/windows-daily.yml","event":"schedule",
      "head_branch":"main","head_sha":"5d2bdba72ad2f2f1ccf0a9279e4a187a445a8b57",
      "status":"completed","conclusion":"cancelled","run_attempt":1,
      "created_at":"2026-12-07T23:48:24Z"}''')

    def setUp(self):
        self.run = copy.deepcopy(self.RUN)
        self.jobs = [dict(id=index, name=name, status="completed", conclusion="success",
                          completed_at=self.NOW, labels=labels)
                     for index, (name, labels) in enumerate((
                         ("build / Windows / MSVC", ["self-hosted", "windows", "x64", "lum-windows"]),
                         ("build / Windows / MSYS2 UCRT64", ["self-hosted", "windows", "x64", "lum-windows"]),
                         ("Windows / Hosted MSVC compile", ["windows-2025"])), 1)]
        self.artifacts = [dict(id=index, name=name, expired=False) for index, name in enumerate([
            *(f"{lane}-junit-{HEAD}-{self.run['id']}-shard-{shard}-attempt-1"
              for lane in ("msvc", "ucrt64") for shard in (1, 2)),
            f"hosted-msvc-compile-{HEAD}-{self.run['id']}-1"], 1)]
        self.runs = [self.run]
        self.ancestors = {HEAD}
        self.trusted_workflows = {self.RUN["head_sha"]}
        self.trusted_refs = {"refs/remotes/origin/main"}
        self.calls = []

    @staticmethod
    def pages(field, rows):
        return [dict(total_count=len(rows), **{field: rows})]

    def api(self, endpoint):
        self.calls.append(endpoint)
        if "/workflows/" in endpoint:
            return self.pages("workflow_runs", self.runs)
        if endpoint.endswith("/attempts/1/jobs?per_page=100"):
            return self.pages("jobs", self.jobs)
        if endpoint.endswith("/artifacts?per_page=100"):
            return self.pages("artifacts", self.artifacts)
        self.fail(endpoint)

    def evaluate(self, api=None):
        def ancestor(sha, candidate):
            if candidate in ("refs/remotes/origin/main", "refs/remotes/origin/devel"):
                return sha in self.trusted_workflows and candidate in self.trusted_refs
            return sha in self.ancestors and candidate == HEAD
        return cut.windows_gates("d-addison/luminumbra", HEAD, self.NOW, api or self.api,
                                 ancestor)

    @from_1_0_rule
    def test_gap_snapshot_refuses_promotion_and_old_dispatch_is_outside_window(self):
        self.runs = []
        results = self.evaluate(lambda endpoint: [self.GAP_RUNS])
        self.assertEqual(results, {"windows-self-hosted": "fail", "windows-hosted": "fail"})
        values = DecisionTests().promotion()
        values["gates"]["results"].update(results)
        self.assertEqual(cut.decide(**values).action, "NOOP")
        # A successful November 17 dispatch cannot bridge the subsequent gap.
        self.run.update(event="workflow_dispatch", created_at="2026-11-17T10:17:00Z")
        self.runs = [self.run]
        for job in self.jobs:
            job["completed_at"] = "2026-11-17T20:00:00Z"
        self.assertEqual(set(self.evaluate().values()), {"fail"})
        values["gates"]["results"].update(self.evaluate())
        self.assertEqual(cut.decide(**values).action, "NOOP")

    def test_green_exact_commit_promotes_and_qualifies_main(self):
        results = self.evaluate()
        self.assertEqual(set(results.values()), {"pass"})
        values = DecisionTests().promotion()
        values["gates"]["results"].update(results)
        self.assertEqual(cut.decide(**values).action, "PROMOTE")
        values = main_inputs()
        values["gates"]["results"].update(results)
        self.assertEqual(cut.decide(**values).action, "CUT-RC")
        # A schedule's main head SHA differs from its devel checkout. Run SHA
        # alone is never evidence of the compiled commit.
        self.assertNotEqual(self.run["head_sha"], HEAD)

    @from_1_0_rule
    def test_hosted_missing_red_skipped_running_and_wrong_runner_are_refused(self):
        for mode in ("missing", "failure", "cancelled", "skipped", "neutral", "running", "runner", "self-hosted"):
            with self.subTest(mode=mode):
                self.setUp()
                if mode == "missing":
                    self.jobs.pop()
                elif mode == "running":
                    self.jobs[-1]["status"] = "in_progress"
                elif mode == "runner":
                    self.jobs[-1]["labels"] = ["self-hosted", "windows"]
                elif mode == "self-hosted":
                    self.jobs[-1]["labels"] = ["self-hosted", "windows-2025"]
                else:
                    self.jobs[-1]["conclusion"] = mode
                results = self.evaluate()
                self.assertEqual(results["windows-hosted"], "fail")
                for values in (DecisionTests().promotion(), main_inputs()):
                    values["gates"]["results"].update(results)
                    self.assertEqual(cut.decide(**values).action, "NOOP")

    def test_hosted_marker_missing_expired_wrong_commit_run_or_attempt(self):
        for mode in ("missing", "expired", "commit", "run", "attempt"):
            with self.subTest(mode=mode):
                self.setUp()
                marker = self.artifacts[-1]
                if mode == "missing":
                    self.artifacts.pop()
                elif mode == "expired":
                    marker["expired"] = True
                else:
                    marker["name"] = marker["name"].replace(
                        {"commit": HEAD, "run": str(self.run["id"]), "attempt": "-1"}[mode],
                        {"commit": OTHER, "run": "123", "attempt": "-2"}[mode])
                self.assertEqual(self.evaluate()["windows-hosted"], "fail")

    def test_self_hosted_ancestor_is_accepted_but_hosted_requires_exact_commit(self):
        for artifact in self.artifacts:
            artifact["name"] = artifact["name"].replace(HEAD, OTHER)
        self.ancestors = {OTHER}
        self.assertEqual(self.evaluate(), {"windows-self-hosted": "pass", "windows-hosted": "fail"})
        self.ancestors = set()
        self.assertEqual(set(self.evaluate().values()), {"fail"})

    def test_self_hosted_requires_both_green_aggregates_and_complete_shards(self):
        for lane in (0, 1):
            for mode in ("missing", "failure", "skipped", "runner", "artifact", "expired", "mixed-sha", "attempt"):
                with self.subTest(lane=lane, mode=mode):
                    self.setUp()
                    if mode == "missing":
                        self.jobs.pop(lane)
                    elif mode in ("failure", "skipped"):
                        self.jobs[lane]["conclusion"] = mode
                    elif mode == "runner":
                        self.jobs[lane]["labels"].remove("self-hosted")
                    elif mode == "artifact":
                        self.artifacts.pop(lane * 2)
                    elif mode == "expired":
                        self.artifacts[lane * 2]["expired"] = True
                    else:
                        artifact = self.artifacts[lane * 2]
                        artifact["name"] = artifact["name"].replace(HEAD, OTHER) if mode == "mixed-sha" else artifact["name"][:-1] + "2"
                    self.assertEqual(self.evaluate()["windows-self-hosted"], "fail")

    def test_full_qualification_and_dispatch_on_devel_are_accepted(self):
        self.run.update(event="workflow_dispatch", head_branch="devel")
        self.trusted_refs = {"refs/remotes/origin/devel"}
        self.artifacts = [artifact for artifact in self.artifacts if "shard-2" not in artifact["name"]]
        for artifact in self.artifacts:
            artifact["name"] = artifact["name"].replace("shard-1", "shard-0")
        self.assertEqual(set(self.evaluate().values()), {"pass"})

    def test_three_day_boundary_future_and_invalid_time(self):
        for stamp, accepted in (("2026-11-03T04:00:00Z", True), ("2026-11-03T03:59:59Z", False),
                                 ("2026-12-08T04:00:01Z", False), ("bad", False), (None, False)):
            with self.subTest(stamp=stamp):
                self.run["created_at"] = stamp
                if accepted:
                    self.assertEqual(set(self.evaluate().values()), {"pass"})
                else:
                    with self.assertRaises(ValueError):
                        self.evaluate()
        self.run["created_at"] = "2026-11-17T10:17:00Z"
        for stamp, expected in (("2026-12-05T04:00:00Z", "pass"), ("2026-12-05T03:59:59Z", "fail"),
                                ("2026-12-08T04:00:01Z", "fail")):
            for job in self.jobs:
                job["completed_at"] = stamp
            self.assertEqual(set(self.evaluate().values()), {expected})
        self.run["created_at"] = self.NOW
        for job in self.jobs:
            job["completed_at"] = "2026-12-07T23:59:59Z"
        self.assertEqual(set(self.evaluate().values()), {"fail"})

    def test_untrusted_events_refs_and_workflows_never_qualify(self):
        for key, value in (("event", "pull_request"), ("event", "push"), ("head_branch", "feature"),
                           ("path", "other.yml"), ("workflow_id", 123)):
            with self.subTest(key=key):
                self.run = {**self.RUN, key: value}
                self.runs = [self.run]
                self.assertEqual(set(self.evaluate().values()), {"fail"})
                self.assertNotIn("/jobs?", "".join(self.calls))
        self.setUp()
        self.run.update(event="workflow_dispatch", head_branch="devel")
        self.trusted_workflows = set()
        self.assertEqual(set(self.evaluate().values()), {"fail"})
        self.assertEqual(len(self.calls), 1)

    def test_every_page_is_read_and_partial_changed_duplicate_or_oversized_pages_refuse(self):
        original = self.api
        def paginated(endpoint):
            page, = original(endpoint)
            field = next(key for key in page if key != "total_count")
            rows = page[field]
            return [dict(total_count=len(rows), **{field: rows[:1]}),
                    dict(total_count=len(rows), **{field: rows[1:]})]
        self.assertEqual(set(self.evaluate(paginated).values()), {"pass"})
        for field, rows in (("workflow_runs", self.runs), ("jobs", self.jobs), ("artifacts", self.artifacts)):
            good = self.pages(field, rows)
            for pages in (None, [], [{}], [{"total_count": True, field: []}],
                          [{"total_count": len(rows)+1, field: rows}],
                          [{"total_count": 1001, field: rows}],
                          [{"total_count": 101, field: rows * 101}],
                          good * 11, good + [{"total_count": 0, field: []}],
                          [{"total_count": 2, field: [rows[0], rows[0]]}],
                          [{"total_count": 1, field: [None]}],
                          [{"total_count": 1, field: [{"id": True}]}]):
                with self.subTest(field=field, pages=pages):
                    with self.assertRaises(ValueError):
                        cut._windows_pages(lambda endpoint: pages, "endpoint", field)

    def test_malformed_metadata_refuses(self):
        for repository, head, now in ((None, HEAD, self.NOW), ("", HEAD, self.NOW),
                                      ("owner/../repo", HEAD, self.NOW),
                                      ("../repo", HEAD, self.NOW), ("owner/..", HEAD, self.NOW),
                                      ("owner/.", HEAD, self.NOW),
                                      ("owner/repo", None, self.NOW), ("owner/repo", "short", self.NOW),
                                      ("owner/repo", HEAD, "bad"), ("owner/repo", HEAD, "2026-13-01T00:00:00Z")):
            with self.subTest(repository=repository, head=head, now=now), self.assertRaises(ValueError):
                cut.windows_gates(repository, head, now, self.api, lambda sha, candidate: True)
        for target, key, value in (("run", "run_attempt", None), ("run", "run_attempt", True),
                                   ("run", "head_sha", None), ("run", "head_sha", "short"),
                                   ("job", "name", None), ("job", "labels", "windows"),
                                   ("job", "labels", [None]), ("job", "completed_at", None),
                                   ("artifact", "expired", None), ("artifact", "name", None)):
            with self.subTest(target=target, key=key):
                self.setUp()
                {"run": self.run, "job": self.jobs[0], "artifact": self.artifacts[0]}[target][key] = value
                with self.assertRaises(ValueError):
                    self.evaluate()
        self.setUp()
        self.jobs.append({**self.jobs[0], "id": 99})
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            self.evaluate()

    def test_capture_commands_pagination_crlf_deadline_and_failures(self):
        def command(arguments, **kwargs):
            self.assertGreater(kwargs["timeout"], 0)
            self.assertLessEqual(kwargs["timeout"], 120)
            if arguments[0] == "gh":
                self.assertEqual(arguments[1:5], ["api", "--paginate", "--slurp", arguments[4]])
                return subprocess.CompletedProcess(arguments, 0, json.dumps(self.api(arguments[-1])) + "\r\n", "")
            self.assertIn(arguments, (["git", "merge-base", "--is-ancestor", HEAD, HEAD],
                                     ["git", "merge-base", "--is-ancestor", self.RUN["head_sha"], "refs/remotes/origin/main"]))
            return subprocess.CompletedProcess(arguments, 0, "", "")
        with patch.object(cut.subprocess, "run", side_effect=command):
            self.assertEqual(set(cut.capture_windows_gates("d-addison/luminumbra", HEAD, self.NOW).values()), {"pass"})
        for status in (1, 128):
            def failed_ancestry(arguments, **kwargs):
                if arguments[0] == "git" and arguments[-1] == HEAD:
                    return subprocess.CompletedProcess(arguments, status, "", "")
                return command(arguments, **kwargs)
            with patch.object(cut.subprocess, "run", side_effect=failed_ancestry):
                if status == 1:
                    self.assertEqual(cut.capture_windows_gates("d-addison/luminumbra", HEAD, self.NOW),
                                     {"windows-self-hosted": "fail", "windows-hosted": "pass"})
                else:
                    with self.assertRaisesRegex(ValueError, "ancestry"):
                        cut.capture_windows_gates("d-addison/luminumbra", HEAD, self.NOW)
        for response in (subprocess.CompletedProcess([], 1, "", ""),
                         subprocess.CompletedProcess([], 0, "{partial", "")):
            with patch.object(cut.subprocess, "run", return_value=response), self.assertRaises(ValueError):
                cut.capture_windows_gates("d-addison/luminumbra", HEAD, self.NOW)
        for exception in (OSError("unreadable"), subprocess.TimeoutExpired("gh", 1)):
            with patch.object(cut.subprocess, "run", side_effect=exception), self.assertRaises(type(exception)):
                cut.capture_windows_gates("d-addison/luminumbra", HEAD, self.NOW)
        with patch.object(cut.time, "monotonic", side_effect=[0, 121]), self.assertRaisesRegex(ValueError, "deadline"):
            cut.capture_windows_gates("d-addison/luminumbra", HEAD, self.NOW)

    @from_1_0_rule
    def test_workflow_capture_preserves_red_on_failed_or_partial_capture(self):
        workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        shell = job_blocks(workflow)["decide"].split("        run: |\n", 1)[1]
        capture = shell.split('            windows_gates=', 1)[1].split('            if [[ "$version"', 1)[0]
        capture = textwrap.dedent('            windows_gates=' + capture)
        self.assertIn('--head "$head" --now "$(date -u +%Y-%m-%dT%H:%M:%SZ)"', capture)
        self.assertIn('--argjson windows "$windows_gates"', shell)
        self.assertIn('"native-evidence":$native} + $windows)', shell)
        stub = '''set -euo pipefail
python3() { printf '%s\\n' "$CAPTURE_JSON"; return "$CAPTURE_STATUS"; }
date() { printf '%s\\n' '2026-12-08T04:00:00Z'; }
'''
        for status, data, expected in ((0, self.evaluate(), "PROMOTE"),
                                       (0, {}, "NOOP"),
                                       (0, {"windows-hosted": "fail", "windows-self-hosted": "pass"}, "NOOP"),
                                       (1, self.evaluate(), "NOOP"), (1, "{partial", "NOOP")):
            with self.subTest(status=status, data=data):
                environment = dict(os.environ, CAPTURE_JSON=json.dumps(data), CAPTURE_STATUS=str(status),
                                   head=HEAD, GITHUB_REPOSITORY="d-addison/luminumbra")
                result = subprocess.run(
                    [BASH, "-c", stub + capture + 'printf "%s\\n" "$windows_gates"'],
                    capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS,
                    env=environment)
                self.assertTrue(Path(result.args[0]).is_absolute(), result.args[0])
                self.assertEqual(result.returncode, 0, result.stderr)
                values = DecisionTests().promotion()
                values["gates"]["results"] = {"release-gates": "pass", **json.loads(result.stdout)}
                self.assertEqual(cut.decide(**values).action, expected)

    def test_cli_fails_closed_without_partial_output(self):
        args = ["windows-ready", "--repository", "d-addison/luminumbra", "--head", HEAD, "--now", self.NOW]
        import io
        for error in (OSError("unreadable"), ValueError("partial"), subprocess.TimeoutExpired("gh", 1)):
            with patch.object(cut, "capture_windows_gates", side_effect=error), patch.object(sys, "stdout", new_callable=io.StringIO) as output, patch.object(sys, "stderr", new_callable=io.StringIO):
                self.assertEqual(cut.main(args), 1)
                self.assertEqual(output.getvalue(), "")
        with patch.object(cut, "capture_windows_gates", return_value=self.evaluate()), patch.object(sys, "stdout", new_callable=io.StringIO) as output:
            self.assertEqual(cut.main(args), 0)
            self.assertEqual(json.loads(output.getvalue()), self.evaluate())


class DevelReadinessTests(unittest.TestCase):
    RULES = [dict(type="deletion"),
             dict(type="required_status_checks",
                  parameters=dict(required_status_checks=[dict(context="build", integration_id=15368),
                                                          dict(context="lint")]))]

    @staticmethod
    def run_of(name, conclusion="success", status="completed", app_id=15368):
        return dict(name=name, status=status, conclusion=conclusion, app=dict(id=app_id))

    def ready(self, runs=None, status=None, rules=None, branch=None):
        runs = [self.run_of("build"), self.run_of("lint"), self.run_of("docs")] if runs is None else runs
        status = dict(state="success", total_count=0, statuses=[]) if status is None else status
        return cut.devel_ready(runs, status, self.RULES if rules is None else rules, branch)

    def test_green_head_is_ready(self):
        self.assertIsNone(self.ready())

    def test_app_bound_context_requires_the_bound_app_for_both_readers(self):
        for field in ("integration_id", "app_id"):
            check = dict(context="build", **{field: 15368})
            rules = [dict(type="required_status_checks", parameters=dict(required_status_checks=[check]))]
            branch = None
            if field == "app_id":
                rules = []
                branch = dict(protection=dict(required_status_checks=dict(contexts=["build"], checks=[check])))
            for app in (dict(id=15368), dict(id=999), {}, None, dict(id=True), dict(id="15368")):
                run = {**self.run_of("build"), "app": app}
                with self.subTest(field=field, app=app):
                    self.assertEqual(self.ready([run], rules=rules, branch=branch) is None,
                                     app == dict(id=15368))
            status = dict(state="success", total_count=1, statuses=[dict(context="build", state="success")])
            self.assertIsNotNone(self.ready([self.run_of("other")], status, rules, branch))
            # A same-named check from another App cannot turn a bound skip into success.
            self.assertIsNotNone(self.ready([self.run_of("build", "skipped"),
                                             self.run_of("build", app_id=999)], rules=rules, branch=branch))
            self.assertIsNone(self.ready([self.run_of("build"), self.run_of("build", "skipped", app_id=999)],
                                         rules=rules, branch=branch))
            # A truly absent pull-request-only check stays exempt when bound (the live ruleset
            # binds the pull-request-only context to GitHub Actions), but a commit status
            # or a same-named run from another App is present and cannot satisfy it.
            self.assertIsNone(cut.devel_ready([self.run_of("other")], status, rules, branch, {"build"}))
            self.assertIsNotNone(cut.devel_ready([self.run_of("other"), self.run_of("build", app_id=999)],
                                                 status, rules, branch, {"build"}))

    def test_unbound_contexts_keep_name_and_status_matching(self):
        for binding in ({}, {"integration_id": None}):
            rules = [dict(type="required_status_checks", parameters=dict(
                required_status_checks=[dict(context="build", **binding)]))]
            for app in (None, {}, dict(id=999)):
                self.assertIsNone(self.ready([{**self.run_of("build"), "app": app}], rules=rules))
            status = dict(state="success", total_count=1, statuses=[dict(context="build", state="success")])
            self.assertIsNone(self.ready([self.run_of("other")], status, rules))
        branch = dict(protection=dict(required_status_checks=dict(checks=[dict(context="build", app_id=-1)])))
        self.assertIsNone(self.ready([self.run_of("build", app_id=999)], rules=[], branch=branch))

    def test_classic_app_binding_cannot_use_another_app_or_a_commit_status(self):
        branch = dict(protection=dict(required_status_checks=dict(
            contexts=["build"], checks=[dict(context="build", app_id=15368)])))
        status = dict(state="success", total_count=1, statuses=[dict(context="build", state="success")])
        for runs in ([self.run_of("build", app_id=999)], [self.run_of("other")]):
            with self.subTest(runs=runs):
                self.assertIsNotNone(self.ready(runs, status, [], branch))
        self.assertEqual(cut.required_contexts([], branch), (("build", 15368),))

    def test_app_bindings_are_preserved_and_malformed_bindings_fail_closed(self):
        rules = [dict(type="required_status_checks", parameters=dict(required_status_checks=[
            dict(context="build", integration_id=15368), dict(context="build", integration_id=999)]))]
        self.assertEqual(cut.required_contexts(rules), (("build", 15368), ("build", 999)))
        self.assertIsNotNone(self.ready([self.run_of("build")], rules=rules))
        self.assertIsNone(self.ready([self.run_of("build"), self.run_of("build", app_id=999)], rules=rules))
        for field in ("integration_id", "app_id"):
            for invalid in (True, False, 0, -2, "15368", 1.5, {}, []):
                check = dict(context="build", **{field: invalid})
                rules = [dict(type="required_status_checks", parameters=dict(required_status_checks=[check]))]
                branch = None
                if field == "app_id":
                    rules = []
                    branch = dict(protection=dict(required_status_checks=dict(checks=[check])))
                with self.subTest(field=field, invalid=invalid):
                    self.assertIsNone(cut.required_contexts(rules, branch))
        rules = [dict(type="required_status_checks", parameters=dict(required_status_checks=[
            dict(context="build", integration_id=-1)]))]
        self.assertIsNone(cut.required_contexts(rules))
        for malformed in ({}, None, dict(context=""), dict(context=" "), dict(context=7)):
            with self.subTest(malformed=malformed):
                rules = [dict(type="required_status_checks", parameters=dict(required_status_checks=[malformed]))]
                self.assertIsNone(cut.required_contexts(rules))
                branch = dict(protection=dict(required_status_checks=dict(checks=[malformed])))
                self.assertIsNone(cut.required_contexts([], branch))

    def test_a_skipped_or_neutral_required_check_is_not_ready(self):
        for conclusion in ("skipped", "neutral", "failure", "cancelled", "timed_out", "action_required", None):
            for required in ("build", "lint"):
                runs = [self.run_of("build"), self.run_of("lint")]
                runs[0 if required == "build" else 1] = self.run_of(required, conclusion)
                with self.subTest(conclusion=conclusion, required=required):
                    self.assertIn(required, self.ready(runs) or "")

    def test_a_missing_or_unfinished_required_check_is_not_ready(self):
        self.assertIn("lint", self.ready([self.run_of("build")]))
        self.assertIn("build", self.ready([self.run_of("build", None, "in_progress"), self.run_of("lint")]))
        # Duplicate latest runs of the required App must all succeed.
        self.assertIn("build", self.ready([self.run_of("build"), self.run_of("build", "skipped"),
                                           self.run_of("lint")]))

    def test_a_skipped_optional_check_does_not_block_but_a_failed_one_does(self):
        runs = [self.run_of("build"), self.run_of("lint"), self.run_of("windows", "skipped"),
                self.run_of("extra", "neutral")]
        self.assertIsNone(self.ready(runs))
        self.assertIn("docs", self.ready(runs + [self.run_of("docs", "failure")]))
        self.assertIn("docs", self.ready(runs + [self.run_of("docs", None, "queued")]))

    def test_required_contexts_may_be_satisfied_by_commit_statuses(self):
        runs = [self.run_of("build")]
        status = dict(state="success", total_count=1, statuses=[dict(context="lint", state="success")])
        self.assertIsNone(self.ready(runs, status))
        status["statuses"] = [dict(context="lint", state="pending")]
        self.assertIsNotNone(self.ready(runs, status))
        self.assertIsNotNone(self.ready(runs, dict(state="failure", total_count=1, statuses=[])))
        self.assertIsNotNone(self.ready(runs, dict(state="pending", total_count=2, statuses=[])))

    def test_unreadable_inputs_are_never_ready(self):
        self.assertIsNotNone(self.ready(rules=[]))
        self.assertIsNotNone(self.ready(rules=[dict(type="deletion")]))
        self.assertIsNotNone(cut.devel_ready([self.run_of("build")], dict(state="success", total_count=0), None))
        self.assertIsNotNone(self.ready(rules={}))
        self.assertIsNotNone(self.ready(rules=[dict(type="required_status_checks", parameters={})]))
        self.assertIsNotNone(self.ready(rules=[dict(type="required_status_checks", parameters=dict(
            required_status_checks=[dict(context=7)]))]))
        for runs in ([], "x", [None]):
            self.assertIsNotNone(self.ready(runs))
        for status in ("x", dict(state="success", total_count=0, statuses="x"), dict(statuses=[1])):
            self.assertIsNotNone(self.ready(status=status))

    def test_classic_branch_protection_contexts_are_required_too(self):
        branch = dict(protection=dict(required_status_checks=dict(contexts=["lint"], checks=[dict(context="docs")])))
        self.assertEqual(cut.required_contexts([], branch), (("docs", None), ("lint", None)))
        runs = [self.run_of("build"), self.run_of("lint"), self.run_of("docs", "skipped")]
        self.assertIn("docs", self.ready(runs, branch=branch))
        runs[2] = self.run_of("docs")
        self.assertIsNone(self.ready(runs, branch=branch))
        for bad in (dict(protection=dict(required_status_checks=dict(contexts=[1]))),
                    dict(protection=dict(required_status_checks=dict(contexts="x")))):
            self.assertIsNone(cut.required_contexts([], bad))


class MainReadinessTests(unittest.TestCase):
    """main's own check runs gate new tags and finalization; identity comes from the workflow run."""
    PUSH_CI = (1, "ci.yml", "push", "main")
    CUT_RUN = (2, "release-cut.yml", "schedule", "main")
    WINDOWS = (3, "windows-daily.yml", "schedule", "main")
    STATUS = dict(state="pending", total_count=0, statuses=[])
    BRANCH = dict(name="main", protected=True, protection=dict(enabled=False))

    @staticmethod
    def pages(rows, field):
        return [{"total_count": len(rows), field: rows[start:start + 100]}
                for start in range(0, max(len(rows), 1), 100)]

    @classmethod
    def capture(cls, *entries, head=HEAD):
        """Check-run and workflow-run pages from ((suite, file, event, ref), name, status, conclusion)."""
        checks, runs = [], {}
        for number, (workflow, name, status, conclusion) in enumerate(entries, 1):
            suite, path, event, ref = workflow
            checks.append(dict(id=number, name=name, head_sha=head, status=status, conclusion=conclusion,
                               app=dict(id=15368), check_suite=dict(id=suite)))
            run = runs.setdefault(suite, dict(id=suite + 1000, name=path, path=".github/workflows/" + path, event=event,
                                              head_branch=ref, head_sha=head, check_suite_id=suite, status="completed"))
            if status != "completed":
                run["status"] = status
        return cls.pages(checks, "check_runs"), cls.pages(list(runs.values()), "workflow_runs")

    @classmethod
    def required(cls):
        return [(cls.PUSH_CI, "build", "completed", "success"), (cls.PUSH_CI, "lint", "completed", "success")]

    @classmethod
    def deciding(cls):
        """What this workflow's own run looks like while its decide job runs."""
        return [(cls.CUT_RUN, "dry-run-credentials", "completed", "skipped"),
                (cls.CUT_RUN, "decide", "in_progress", None)]

    @classmethod
    def incident(cls):
        """main on 2026-12-24 at 12:31Z: required checks green, two optional Windows shards red."""
        return [*cls.required(), *cls.deciding(),
                (cls.WINDOWS, "Windows / Hosted MSVC compile shard 1/3", "completed", "success"),
                (cls.WINDOWS, "Windows / Hosted MSVC compile shard 3/3", "completed", "failure"),
                (cls.WINDOWS, "build / Windows / MSYS2 UCRT64 shard 2/2", "completed", "failure"),
                (cls.WINDOWS, "build / Windows / MSYS2 UCRT64 shard 1/2", "in_progress", None)]

    def ready(self, *entries, **changes):
        checks, runs = self.capture(*entries)
        values = dict(check_pages=checks, status=self.STATUS, rules=DevelReadinessTests.RULES, branch=self.BRANCH,
                      run_pages=runs, head=HEAD)
        return cut.main_ready(**{**values, **changes})

    def test_only_the_deciding_run_in_progress_is_ready(self):
        self.assertIsNone(self.ready(*self.required(), *self.deciding()))

    def test_the_incident_is_refused_and_names_a_failed_check(self):
        reason = self.ready(*self.incident())
        self.assertEqual(reason, "Check run Windows / Hosted MSVC compile shard 3/3 concluded 'failure'.")

    def test_unfinished_checks_and_runs_refuse(self):
        waiting = (self.WINDOWS, "build / Windows / MSVC", "queued", None)
        self.assertIn("has not completed", self.ready(*self.required(), waiting))
        # Jobs that wait for others have no check run yet: the workflow run itself must be done.
        checks, runs = self.capture(*self.required(), (self.WINDOWS, "changes", "completed", "success"))
        runs[0]["workflow_runs"][1]["status"] = "in_progress"
        self.assertIn("windows-daily.yml", self.ready(check_pages=checks, run_pages=runs))

    def test_required_checks_must_succeed_and_messages_name_main(self):
        self.assertEqual(self.ready(self.required()[0]), "Required check lint did not succeed.")
        self.assertIsNotNone(self.ready(self.required()[0], (self.PUSH_CI, "lint", "completed", "skipped")))
        # The cut's own jobs cannot stand in for a required check.
        self.assertIn("lint", self.ready(self.required()[0], (self.CUT_RUN, "lint", "completed", "success")))
        self.assertIn("for main", self.ready(*self.required(), rules=None))
        self.assertIn("the main head", self.ready(*self.required(), status=None))
        self.assertIn("for devel", cut.devel_ready([], {}, None))

    def test_release_machinery_and_housekeeping_do_not_block(self):
        for workflow in ((9, "release-cut.yml", "schedule", "main"), (9, "release-cut.yml", "workflow_dispatch", "main"),
                         (9, "cache-cleanup.yml", "workflow_run", "main"), (9, "devel-issue-sync.yml", "schedule", "main"),
                         (9, "release.yml", "workflow_dispatch", "v0.3.2-rc.1")):
            for state in (("completed", "failure"), ("completed", "cancelled"), ("in_progress", None)):
                with self.subTest(workflow=workflow, state=state):
                    self.assertIsNone(self.ready(*self.required(), *self.deciding(), (workflow, "job", *state)))

    def test_the_exemption_is_never_by_name_alone(self):
        for workflow in ((9, "ci.yml", "push", "main"),                       # a job named like the cut's
                         (9, "release-cut.yml", "pull_request", "main"),      # the wrong trigger
                         (9, "release-cut.yml", "workflow_dispatch", "topic"),  # the wrong ref
                         (9, "other/release-cut.yml", "schedule", "main"),
                         (9, "release.yml", "workflow_dispatch", "main"),
                         (9, "verify-release.yml", "workflow_run", "main"),
                         (9, "release-records.yml", "push", "main")):
            for state in (("completed", "failure"), ("in_progress", None)):
                with self.subTest(workflow=workflow, state=state):
                    self.assertIsNotNone(self.ready(*self.required(), (workflow, "decide", *state)))
        # A run named "Release cut" from another workflow file, and a check of no known run.
        checks, runs = self.capture(*self.required(), ((9, "ci.yml", "push", "main"), "decide", "completed", "failure"))
        runs[0]["workflow_runs"][1]["name"] = "Release cut"
        self.assertIsNotNone(self.ready(check_pages=checks, run_pages=runs))
        checks, runs = self.capture(*self.required(), *self.deciding())
        for suite in (None, {}, dict(id=77), dict(id=True)):
            checks[0]["check_runs"][3]["check_suite"] = suite
            with self.subTest(suite=suite):
                self.assertIsNotNone(self.ready(check_pages=checks, run_pages=runs))

    def test_every_exempt_workflow_exists_with_its_triggers(self):
        for path, events in {**cut.NON_EVIDENCE_WORKFLOWS, cut.RELEASE_PATH: {"push", "workflow_dispatch"}}.items():
            with self.subTest(path=path):
                lines = (ROOT / path).read_text(encoding="utf-8").splitlines()
                self.assertLessEqual(set(events), cut._workflow_events(lines))

    def test_a_newer_scheduled_success_supersedes_only_the_same_scheduled_check(self):
        def day(number, conclusion, name="shard", path="windows-daily.yml", event="schedule"):
            return ((10 + number, path, event, "main"), name, "completed", conclusion)
        self.assertIsNone(self.ready(*self.required(), day(1, "failure"), day(2, "success")))
        for later in ((day(2, "success"), day(3, "failure")), (day(2, "skipped"),), (day(2, "success", name="other"),),
                      (day(2, "success", path="performance.yml"),), (day(2, "success", event="workflow_dispatch"),)):
            with self.subTest(later=later):
                self.assertIn("shard concluded 'failure'", self.ready(*self.required(), day(1, "failure"), *later))
        pushes = [day(number, conclusion, event="push") for number, conclusion in ((1, "failure"), (2, "success"))]
        self.assertIsNotNone(self.ready(*self.required(), *pushes))

    def test_unreadable_or_partial_captures_refuse(self):
        checks, runs = self.capture(*self.required())
        for changes in (dict(check_pages=None), dict(check_pages=[]), dict(check_pages=[{}]), dict(run_pages=None),
                        dict(run_pages=[{"message": "Not Found"}]), dict(head="abc"), dict(head=OTHER), dict(status=None),
                        dict(rules=[]), dict(branch=[])):
            with self.subTest(changes=changes):
                self.assertIsNotNone(self.ready(*self.required(), **changes))
        for pages, field in ((checks, "check_pages"), (runs, "run_pages")):
            partial = copy.deepcopy(pages)
            partial[0]["total_count"] += 1
            self.assertIn("could not be read", self.ready(*self.required(), **{field: partial}))
        for field, value in (("check_suite_id", None), ("path", None), ("event", 1), ("status", None)):
            broken = copy.deepcopy(runs)
            broken[0]["workflow_runs"][0][field] = value
            with self.subTest(field=field):
                self.assertIn("could not be read", self.ready(*self.required(), run_pages=broken))

    def test_many_check_runs_are_read_across_pages(self):
        extra = [(self.PUSH_CI, f"job {number}", "completed", "success") for number in range(1200)]
        self.assertIsNone(self.ready(*self.required(), *extra))

    def test_decision_refuses_every_new_tag_and_finalization_before_and_after_1_0(self):
        reason = "Check run Windows concluded 'failure'."
        for core in ("0.3.2", "1.0.0"):
            def values(version, **changes):
                base = main_inputs(version_text=version, **changes)
                base["milestones"][0]["title"] = "v" + core
                return base
            cases = (("CUT-RC", values(core + "-rc.1")), ("CUT-FINAL", values(core)),
                     ("FINALIZE", values(core + "-rc.1", tags={f"v{core}-rc.1": HEAD}, branches=[], open_prs=[],
                                         devel_in_main=True, devel_version_text=core + "-dev",
                                         releases=published(f"v{core}-rc.1"))))
            for action, green in cases:
                with self.subTest(core=core, action=action):
                    self.assertEqual(cut.decide(**green).action, action)
                    red = copy.deepcopy(green)
                    red["gates"]["results"]["main-checks"] = "fail"
                    red["gates"]["main-checks-reason"] = reason
                    decision = cut.decide(**red)
                    self.assertEqual((decision.action, decision.reason), ("NOOP", "Main checks are not ready: " + reason))
                    missing = copy.deepcopy(green)
                    del missing["gates"]["results"]["main-checks"]
                    self.assertEqual(cut.decide(**missing).action, "NOOP")

    def test_resume_cut_reports_but_does_not_need_main_checks(self):
        for version in ("0.3.2-rc.1", "0.3.2"):
            values = main_inputs(version_text=version, tags={"v" + version: HEAD}, releases=[])
            values["gates"]["results"]["main-checks"] = "fail"
            values["gates"]["main-checks-reason"] = "Check run Windows concluded 'failure'."
            with self.subTest(version=version):
                decision = cut.decide(**values)
                self.assertEqual(decision.action, "RESUME-CUT")
                self.assertIn("Check run Windows concluded 'failure'.", decision.reason)
                values["gates"]["results"]["release-gates"] = "fail"
                self.assertEqual(cut.decide(**values).action, "NOOP")

    def test_devel_decisions_do_not_depend_on_main_checks(self):
        promotion = DecisionTests().promotion()
        bump = inputs(tags={"v0.3.2": OTHER}, branches=[], open_prs=[])
        bump["milestones"].append(dict(title="v0.4.0", state="open", open_issues=1, closed_issues=0))
        for action, values in (("PROMOTE", promotion), ("BUMP-DEVEL", bump)):
            values["gates"]["results"].pop("main-checks")
            with self.subTest(action=action):
                self.assertEqual(cut.decide(**values).action, action)


@unittest.skipIf(sys.platform == "win32", "the decide job runs only on Ubuntu")
class DecideStepTests(unittest.TestCase):
    """Run the workflow's real decide shell against captured API fixtures."""
    TOOL = r"""
import json, os, subprocess, sys
from pathlib import Path
root = Path(os.environ["FIXTURES"])
tool, args = sys.argv[1], sys.argv[2:]
data = json.loads((root / "data.json").read_text(encoding="utf-8"))
MAIN, DEVEL = data["main"], data["devel"]
if tool == "python3":
    joined = " ".join(args)
    if "validate_release_gates.py" in joined:
        sys.exit(data["validator"])
    if "windows-ready" in args:
        sys.exit(1)
    args = [str(Path(os.environ["REPO_ROOT"]) / item) if item.startswith("tools/release/") else item for item in args]
    os.execv(sys.executable, [sys.executable, *args])
if tool == "git":
    if args[0] == "ls-remote":
        print(data["tags"] if "--tags" in args else "", end="")
    elif args[0] == "rev-parse":
        print(DEVEL if args[-1].endswith("/devel") else MAIN)
    elif args[0] == "show":
        ref, path = args[-1].split(":", 1)
        if path != "VERSION":
            print((Path(os.environ["REPO_ROOT"]) / path).read_text(encoding="utf-8"), end="")
        else:
            print(data["devel_version"] if ref in (DEVEL, "refs/remotes/origin/devel") else data["main_version"])
    elif args[0] not in ("fetch", "merge-base", "worktree", "cat-file", "ls-tree"):
        sys.exit("unexpected git " + " ".join(args))
    sys.exit(0)
if args[0] == "release":
    print(json.dumps(data["releases"]))
elif args[0] == "pr":
    print("[]")
else:
    endpoint = next(item for item in args[1:] if item.startswith("repos/"))
    assert "--slurp" not in args
    for part, value in data["api"]:
        if part in endpoint:
            break
    else:
        sys.exit("unexpected endpoint " + endpoint)
    if value is None:
        sys.exit("HTTP 502")
    # Paginated endpoints print one document per page.
    text = "\n".join(json.dumps(page) for page in (value if part in data["paged"] else [value]))
    if "--jq" in args:
        text = subprocess.run(["jq", "-c", args[args.index("--jq") + 1]], input=text, check=True,
                              capture_output=True, text=True).stdout
    print(text)
"""

    def decide(self, *entries, version="0.3.3", tags="", releases=(), lost=None, milestones=None, validator=0):
        checks, runs = MainReadinessTests.capture(*entries)
        paged = {f"commits/{HEAD}/check-runs": checks, f"actions/runs?head_sha={HEAD}": runs,
                 f"commits/{OTHER}/check-runs": [dict(total_count=0, check_runs=[])]}
        api = [*paged.items(),
               ("/milestones?", milestones or [dict(title="v0.3.3", state="open", open_issues=0, closed_issues=3)]),
               ("/statuses?", []), ("/status", MainReadinessTests.STATUS),
               ("/rules/branches/", DevelReadinessTests.RULES), ("/branches/", MainReadinessTests.BRANCH)]
        if lost:
            api.insert(0, (lost, None))
        data = dict(main=HEAD, devel=OTHER, main_version=version, devel_version="0.3.3-dev", tags=tags,
                    releases=list(releases), api=api, paged=list(paged), validator=validator)
        workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        shell = textwrap.dedent(job_blocks(workflow)["decide"].split("        run: |\n", 1)[1])
        with tempfile.TemporaryDirectory(prefix="release decide ") as directory:
            root = Path(directory)
            commands = root / "commands"
            commands.mkdir()
            (root / "data.json").write_text(json.dumps(data), encoding="utf-8")
            (root / "tool.py").write_text(self.TOOL, encoding="utf-8")
            for name in ("git", "gh", "python3"):
                stub = commands / name
                stub.write_text(f'#!/usr/bin/env bash\nexec {shlex.quote(sys.executable)} -I -B '
                                f'{shlex.quote(str(root / "tool.py"))} {name} "$@"\n', encoding="utf-8")
                stub.chmod(0o755)
            output, summary = root / "output", root / "summary"
            output.touch()
            env = {**os.environ, "FIXTURES": str(root), "REPO_ROOT": str(ROOT), "RUNNER_TEMP": str(root),
                   "GITHUB_OUTPUT": str(output), "GITHUB_STEP_SUMMARY": str(summary), "GITHUB_WORKSPACE": str(root),
                   "GITHUB_REPOSITORY": "owner/repo", "RELEASE_REPOSITORY_ID": "1", "GITHUB_EVENT_NAME": "schedule",
                   "GITHUB_EVENT_SCHEDULE": "23 */6 * * *", "INPUT_WEEKLY_RC": ""}
            script = root / "step.sh"
            script.write_text(stub_path_header(commands) + shell, encoding="utf-8")
            result = subprocess.run([BASH, "--noprofile", "--norc", str(script)], cwd=root, env=env, check=False,
                                    capture_output=True, text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 0, result.stderr)
            fields = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())
            return fields["action"], result.stdout + summary.read_text(encoding="utf-8")

    def test_the_2026_12_24_incident_is_not_cut(self):
        for version in ("0.3.3", "0.3.3-rc.1"):
            with self.subTest(version=version):
                action, log = self.decide(*MainReadinessTests.incident(), version=version)
                self.assertEqual(action, "NOOP", log)
                self.assertIn("Main checks are not ready: Check run Windows / Hosted MSVC compile shard 3/3 "
                              "concluded 'failure'.", log)

    def test_checks_still_running_are_not_cut(self):
        action, log = self.decide(*MainReadinessTests.required(), *MainReadinessTests.deciding(),
                                  (MainReadinessTests.WINDOWS, "build / Windows / MSVC", "in_progress", None))
        self.assertEqual(action, "NOOP", log)
        self.assertIn("Check run build / Windows / MSVC has not completed.", log)

    def test_the_cuts_own_run_and_an_earlier_failed_cut_do_not_block(self):
        earlier = ((8, "release-cut.yml", "schedule", "main"), "decide", "completed", "failure")
        green = [*MainReadinessTests.required(), *MainReadinessTests.deciding(), earlier]
        for version, expected in (("0.3.3", "CUT-FINAL"), ("0.3.3-rc.1", "CUT-RC")):
            with self.subTest(version=version):
                action, log = self.decide(*green, version=version)
                self.assertEqual(action, expected, log)
        # The existing release gate is still needed as well.
        self.assertEqual(self.decide(*green, validator=1)[0], "NOOP")

    def test_an_existing_tag_is_resumed_and_an_unreadable_capture_never_cuts(self):
        tags = f"{HEAD}\trefs/tags/v0.3.3\n"
        action, log = self.decide(*MainReadinessTests.incident(), tags=tags)
        self.assertEqual(action, "RESUME-CUT", log)
        self.assertIn("Not blocking an existing tag: Main checks are not ready", log)
        for lost in (f"commits/{HEAD}/check-runs?filter=latest", "actions/runs?head_sha=", f"commits/{HEAD}/status",
                     "/rules/branches/main", "/branches/main"):
            with self.subTest(lost=lost):
                green = (*MainReadinessTests.required(), *MainReadinessTests.deciding())
                self.assertEqual(self.decide(*green, lost=lost)[0], "NOOP")

    def test_red_main_checks_do_not_stop_the_devel_bump(self):
        milestones = [dict(title=title, state="open", open_issues=0, closed_issues=1) for title in ("v0.3.3", "v0.4.0")]
        action, log = self.decide(*MainReadinessTests.incident(), tags=f"{HEAD}\trefs/tags/v0.3.3\n",
                                  releases=published("v0.3.3"), milestones=milestones)
        self.assertEqual(action, "BUMP-DEVEL", log)


class PullRequestOnlyReadinessTests(unittest.TestCase):
    """Required contexts of pull-request-only workflows never run on a devel push commit."""
    DEVEL_CONTEXTS = ("Linux / GCC", "Public tree / inventory honesty", "Format changed files",
                      "Build Doxygen reference", "Runner contract / ubuntu-24.04",
                      "Runner contract / windows-2025", "Runner contract / macos-15",
                      "Preview frame / software OpenGL", "Static analysis / clang-tidy",
                      "GNS transport / compile probe", "Diligent RHI / software GL",
                      "Base retarget / fresh CI required")
    WORKFLOWS = ROOT / ".github/workflows"

    # The live devel ruleset binds every required context to GitHub Actions (App 15368).
    ACTIONS_APP = 15368

    @classmethod
    def devel_rules(cls):
        return [dict(type="required_status_checks", parameters=dict(
            required_status_checks=[dict(context=name, integration_id=cls.ACTIONS_APP)
                                    for name in cls.DEVEL_CONTEXTS]))]

    @classmethod
    def green(cls, names):
        return [dict(name=name, status="completed", conclusion="success", app=dict(id=cls.ACTIONS_APP))
                for name in names]

    def ready(self, runs, workflows=WORKFLOWS, rules=None, status=None):
        status = dict(state="success", total_count=0, statuses=[]) if status is None else status
        return cut.devel_ready(runs, status, self.devel_rules() if rules is None else rules, None,
                               cut.pull_request_only_contexts(workflows))

    def write(self, root, name, text):
        (root / name).write_text(text, encoding="utf-8")

    def test_real_devel_head_shape_is_ready(self):
        # Eleven required contexts succeeded on the push commit; the pull-request-only one is absent.
        runs = self.green(self.DEVEL_CONTEXTS[:-1] + ("Docs", "Windows"))
        self.assertIsNone(self.ready(runs))
        # The previous readiness rule, with no exemption, never promoted a real devel head.
        self.assertIn("Base retarget", cut.devel_ready(runs, dict(state="success", total_count=0, statuses=[]),
                                                       self.devel_rules()) or "")

    def test_a_present_pull_request_only_context_must_still_succeed(self):
        runs = self.green(self.DEVEL_CONTEXTS[:-1])
        for conclusion in ("failure", "skipped", "neutral", None):
            with self.subTest(conclusion=conclusion):
                run = dict(name="Base retarget / fresh CI required", status="completed", conclusion=conclusion)
                self.assertIn("Base retarget", self.ready(runs + [run]) or "")
        self.assertIsNone(self.ready(runs + self.green(["Base retarget / fresh CI required"])))

    def test_a_missing_context_of_a_push_workflow_is_still_not_ready(self):
        for missing in self.DEVEL_CONTEXTS[:-1]:
            runs = self.green([name for name in self.DEVEL_CONTEXTS[:-1] if name != missing])
            with self.subTest(missing=missing):
                self.assertIn(missing, self.ready(runs) or "")

    def test_a_context_with_no_workflow_fails_closed_unless_a_status_succeeded(self):
        runs = self.green(self.DEVEL_CONTEXTS[:-1])
        rules = self.devel_rules()
        rules[0]["parameters"]["required_status_checks"].append(dict(context="Third party / external"))
        self.assertIn("Third party / external", self.ready(runs, rules=rules) or "")
        status = dict(state="success", total_count=1,
                      statuses=[dict(context="Third party / external", state="success")])
        self.assertIsNone(self.ready(runs, rules=rules, status=status))
        status["statuses"][0]["state"] = "pending"
        status["state"] = "pending"
        self.assertIsNotNone(self.ready(runs, rules=rules, status=status))

    def test_exemption_needs_a_workflow_with_only_pull_request_triggers(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            self.write(root, "a.yml", "name: Only\non: pull_request\njobs:\n  one:\n    runs-on: x\n")
            self.write(root, "b.yml", "name: List\n'on': [pull_request, pull_request_target]\n"
                       "jobs:\n  two:\n    name: Named two # c\n    runs-on: x\n")
            self.write(root, "c.yml", "name: Mixed\non:\n  push:\n  pull_request:\njobs:\n  three:\n    runs-on: x\n")
            self.write(root, "d.yml", "name: Reusable\non:\n  workflow_call:\njobs:\n  four:\n    runs-on: x\n")
            self.write(root, "e.yml", "name: Dynamic\non:\n  pull_request_target:\n    types: [opened]\n"
                       "jobs:\n  five:\n    name: ${{ matrix.os }}\n    runs-on: x\n  six:\n    runs-on: x\n")
            self.write(root, "f.yml", "name: Flow\non: {pull_request: {}}\njobs:\n  seven:\n    runs-on: x\n")
            self.write(root, "g.yml", "name: Nothing\njobs:\n  eight:\n    runs-on: x\n")
            self.write(root, "h.yml", "name: Scheduled\non:\n  pull_request:\n  schedule:\n    - cron: '1 1 * * *'\n"
                       "jobs:\n  nine:\n    runs-on: x\n")
            self.write(root, "queue.yml", "name: Queue\non:\n  pull_request:\n  merge_group:\n"
                       "    types: [checks_requested]\njobs:\n  queued:\n    runs-on: x\n")
            self.write(root, "push.yml", "name: Push\non: [merge_group, push]\njobs:\n  pushed:\n    runs-on: x\n")
            found = cut.pull_request_only_contexts(root)
            self.assertEqual(found, {"one", "Only / one", "Named two", "List / Named two", "six", "Dynamic / six",
                                     "queued", "Queue / queued"})
            self.assertEqual(cut.pull_request_only_contexts(root / "missing"), frozenset())

    def test_every_exempted_context_maps_to_a_pull_request_only_workflow_in_the_repo(self):
        try:
            import yaml
        except ImportError:
            self.skipTest("PyYAML is unavailable")
        exempt = cut.pull_request_only_contexts(self.WORKFLOWS)
        self.assertIn("Base retarget / fresh CI required", exempt)
        mapped, pull_request_only = set(), set()
        for path in sorted(self.WORKFLOWS.glob("*.yml")):
            document = yaml.safe_load(path.read_text(encoding="utf-8"))
            triggers = document.get(True, document.get("on"))
            events = {triggers} if isinstance(triggers, str) else set(triggers)
            only = events <= {"pull_request", "pull_request_target", "merge_group"}
            for job_id, job in document["jobs"].items():
                name = job.get("name", job_id)
                if only:
                    pull_request_only.update((name, f"{document['name']} / {name}"))
                mapped.add(name)
        self.assertTrue(exempt <= pull_request_only, sorted(exempt - pull_request_only))
        # Nothing a push workflow produces may be exempt, and the parser misses no pull-request-only job.
        for path in sorted(self.WORKFLOWS.glob("*.yml")):
            document = yaml.safe_load(path.read_text(encoding="utf-8"))
            triggers = document.get(True, document.get("on"))
            events = {triggers} if isinstance(triggers, str) else set(triggers)
            if not events <= {"pull_request", "pull_request_target", "merge_group"}:
                for job_id, job in document["jobs"].items():
                    name = job.get("name", job_id)
                    if "${{" not in name:
                        self.assertNotIn(name, exempt, path.name)
        self.assertEqual({name for name in pull_request_only if "${{" not in name}, set(exempt))


class ResumeBuildTests(unittest.TestCase):
    TAG = "v0.3.2-rc.1"

    def test_release_state_validates_the_entire_list(self):
        draft = dict(tagName=self.TAG, isDraft=True)
        for releases, expected in (([], "absent"), (published("other"), "absent"),
                                   ([draft], "draft"), (published(self.TAG), "published"),
                                   ([draft, *published(self.TAG)], "published")):
            with self.subTest(releases=releases):
                self.assertEqual(cut.release_state(releases, self.TAG), expected)
        for invalid in (None, {}, "[]", [None], [dict(tagName=self.TAG)],
                        [dict(tagName=1, isDraft=True)], [dict(tagName=self.TAG, isDraft=1)],
                        [*published(self.TAG), {}]):
            with self.subTest(invalid=invalid):
                self.assertIsNone(cut.release_state(invalid, self.TAG))
                with self.assertRaisesRegex(ValueError, "release list"):
                    cut.resume_build(invalid, self.TAG, "completed", "success")

    def test_completed_success_requires_its_draft(self):
        for releases, expected in (([dict(tagName=self.TAG, isDraft=True)], "reuse"),
                                   ([], "dispatch"), (published(self.TAG), "published")):
            with self.subTest(releases=releases):
                self.assertEqual(cut.resume_build(releases, self.TAG, "completed", "success"), expected)

    def test_active_runs_need_no_draft(self):
        for status in ("queued", "in_progress", "waiting", "pending", "requested"):
            for releases in ([], [dict(tagName=self.TAG, isDraft=True)]):
                with self.subTest(status=status, releases=releases):
                    self.assertEqual(cut.resume_build(releases, self.TAG, status, None), "reuse")

    def test_unsuccessful_and_missing_runs_dispatch(self):
        for releases in ([], [dict(tagName=self.TAG, isDraft=True)]):
            self.assertEqual(cut.resume_build(releases, self.TAG, None, None), "dispatch")
            for conclusion in ("failure", "cancelled", "timed_out", "startup_failure", "action_required",
                               "stale", "neutral", "skipped", "unknown"):
                with self.subTest(releases=releases, conclusion=conclusion):
                    self.assertEqual(cut.resume_build(releases, self.TAG, "completed", conclusion), "dispatch")

    def test_unknown_and_incomplete_runs_refuse_unless_published(self):
        for status, conclusion in (("unexpected", "success"), ("", "success"),
                                   (None, "success"), ("completed", None), ("completed", "")):
            with self.subTest(status=status, conclusion=conclusion):
                with self.assertRaisesRegex(ValueError, "run"):
                    cut.resume_build([], self.TAG, status, conclusion)
                self.assertEqual(cut.resume_build(published(self.TAG), self.TAG, status, conclusion), "published")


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
                              cwd=self.root, capture_output=True, text=True, check=False, timeout=HANG_GUARD_SECONDS, encoding="utf-8")

    def test_resume_build_cli_outputs_and_refusals(self):
        releases = self.root / "releases.json"
        args = ("resume-build", "--tag", ResumeBuildTests.TAG, "--releases", str(releases))
        run = ("--run-status", "completed", "--run-conclusion", "success")
        for records, expected in ((published(ResumeBuildTests.TAG), "published"),
                                  ([dict(tagName=ResumeBuildTests.TAG, isDraft=True)], "reuse"),
                                  ([], "dispatch")):
            with self.subTest(expected=expected):
                releases.write_text(json.dumps(records), encoding="utf-8")
                result = self.run_cli(*args, *run)
                self.assertEqual((result.returncode, result.stdout, result.stderr), (0, expected + "\n", ""))
        self.assertEqual(self.run_cli(*args).stdout, "dispatch\n")
        for flags in (("--run-status", "completed"), ("--run-conclusion", "success"),
                      ("--run-status", "unexpected", "--run-conclusion", "success"),
                      ("--run-status", "completed", "--run-conclusion", "")):
            with self.subTest(flags=flags):
                result = self.run_cli(*args, *flags)
                self.assertEqual((result.returncode, result.stdout), (1, ""))
                self.assertTrue(result.stderr)
        for data in (b"{}", b"{broken", b"\xff", b'[{}]'):
            releases.write_bytes(data)
            result = self.run_cli(*args)
            self.assertEqual((result.returncode, result.stdout), (1, ""))
            self.assertTrue(result.stderr)
        releases.unlink()
        result = self.run_cli(*args)
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertTrue(result.stderr)

    def decide_cli(self, *extra, branch="devel"):
        return self.run_cli("decide", "--branch", branch, "--head", HEAD,
                            "--version-file", str(self.files["VERSION"]),
                            "--milestones", str(self.files["milestones"]),
                            "--gates", str(self.files["gates"]), "--tags", str(self.files["tags"]), *extra)

    def test_decide_appends_github_outputs(self):
        output = self.root / "output"
        output.write_text("existing=value\n", encoding="utf-8")
        self.files["VERSION"].write_text("0.3.2-rc.1\n", encoding="utf-8")
        result = self.decide_cli("--github-output", str(output), branch="main")
        self.assertEqual(result.returncode, 0, result.stderr)
        decision = json.loads(result.stdout)
        self.assertEqual(set(decision), {"action", "tag", "sha", "reason", "branch", "base", "version"})
        self.assertEqual(decision["action"], "CUT-RC")
        lines = output.read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines[0], "existing=value")
        self.assertEqual(dict(line.split("=", 1) for line in lines[1:]), decision)

    def candidate_cli(self, branch, head=HEAD):
        return self.run_cli("candidate", "--branch", branch, "--head", head,
                            "--version-file", str(self.files["VERSION"]))

    def test_candidate_is_the_main_version_the_gates_must_qualify(self):
        for version in ("0.3.2-rc.1", "0.3.2"):
            self.files["VERSION"].write_text(version + "\n", encoding="utf-8")
            result = self.candidate_cli("main")
            self.assertEqual((result.returncode, result.stdout), (0, version + "\n"))
            # devel qualifies nothing for tagging.
            result = self.candidate_cli("devel")
            self.assertEqual((result.returncode, result.stdout), (1, ""))
            self.assertTrue(result.stderr)

    def test_candidate_refuses_mismatches(self):
        self.files["VERSION"].write_text("0.3.2-dev\n", encoding="utf-8")
        self.assertEqual(self.candidate_cli("main").returncode, 1)
        self.assertEqual(self.candidate_cli("devel").returncode, 1)
        self.files["VERSION"].write_text("0.3.2-rc.1\n", encoding="utf-8")
        self.assertEqual(self.candidate_cli("main", "short").returncode, 1)
        self.files["VERSION"].write_text("garbage\n", encoding="utf-8")
        result = self.candidate_cli("main")
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.files["VERSION"].unlink()
        self.assertEqual(self.candidate_cli("main").returncode, 1)
        self.assertEqual(self.run_cli("candidate", "--branch", "main", "--head", HEAD).returncode, 2)

    def test_promote_refuses_a_previous_main_selection_that_would_defer(self):
        def git(*arguments):
            return subprocess.run(["git", *arguments], cwd=self.root, check=True,
                                  capture_output=True, text=True).stdout.strip()
        git("init", "--quiet", "-b", "main")
        git("config", "user.name", "Test")
        git("config", "user.email", "test@example.invalid")
        git("add", "VERSION")
        git("commit", "--quiet", "-m", "base")
        git("update-ref", "refs/remotes/origin/main", "HEAD")
        git("checkout", "--quiet", "-b", "devel")
        directory = self.root / "src/luminumbra_client/audio"
        directory.mkdir(parents=True)
        for index in range(41):
            (directory / f"Unit{index}.cpp").write_text("// ratcheted\n", encoding="utf-8")
        git("add", "src")
        git("commit", "--quiet", "-m", "ratcheted release")
        sha = git("rev-parse", "HEAD")
        git("update-ref", "refs/remotes/origin/devel", sha)
        gates = inputs()["gates"]
        gates["commit"] = sha
        self.files["gates"].write_text(json.dumps(gates), encoding="utf-8")
        main, branches, prs = (self.root / name for name in ("main-version", "branches", "prs"))
        main.write_text("0.3.1\n", encoding="utf-8")
        branches.write_text("", encoding="utf-8")
        prs.write_text("[]", encoding="utf-8")
        extra = ("--head", sha, "--main-version-file", str(main), "--branches", str(branches),
                 "--open-prs", str(prs), "--devel-in-main", "false")
        # Exercise the decision with the preflight wiring actually used by the
        # workflow; the original workflow admits the oversized main-only merge.
        workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        if '--promotion-repo-root "$GITHUB_WORKSPACE"' in workflow:
            extra += ("--promotion-repo-root", str(self.root))
        result = self.decide_cli(*extra)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["action"], "PROMOTE")
        # Previous main has acquired 41 unratcheted units (82 pairs). The release
        # merge would introduce them into the candidate and lose the zero-pair proof.
        git("checkout", "--quiet", "main")
        directory.mkdir(parents=True, exist_ok=True)
        for index in range(41):
            (directory / f"MainOnly{index}.cpp").write_text("// not on devel\n", encoding="utf-8")
        git("add", "src")
        git("commit", "--quiet", "-m", "main-only code")
        git("update-ref", "refs/remotes/origin/main", "HEAD")
        result = self.decide_cli(*extra)
        self.assertEqual(result.returncode, 0, result.stderr)
        decision = json.loads(result.stdout)
        self.assertEqual(decision["action"], "NOOP")
        self.assertIn("selection may defer above 40 pairs", decision["reason"])
        self.assertIn("through devel first", decision["reason"])

    def test_promotion_inputs_through_the_cli(self):
        self.files["tags"].write_text(f"{OTHER}\trefs/tags/v0.3.2-rc.1\n", encoding="utf-8")
        main = self.root / "main-version"
        branches = self.root / "branches"
        prs = self.root / "prs"
        main.write_text("0.3.2-rc.1\n", encoding="utf-8")
        branches.write_text(f"{HEAD}\trefs/heads/release/v0.3.1\n{HEAD}\trefs/heads/devel\n", encoding="utf-8")
        prs.write_text(json.dumps([{"headRefName": "feature/x"}]), encoding="utf-8")
        extra = ("--main-version-file", str(main), "--branches", str(branches), "--open-prs", str(prs),
                 "--devel-in-main", "false")
        decision = json.loads(self.decide_cli(*extra).stdout)
        self.assertEqual((decision["action"], decision["branch"], decision["base"], decision["version"]),
                         ("PROMOTE", "release/v0.3.2-rc.2", "main", "0.3.2-rc.2"))
        # Without the extra inputs the same state is a NOOP, never a promotion.
        self.assertEqual(json.loads(self.decide_cli().stdout)["action"], "NOOP")
        self.assertEqual(json.loads(self.decide_cli(*extra[:-1], "true").stdout)["action"], "NOOP")
        self.assertEqual(self.run_cli("decide", "--devel-in-main", "maybe").returncode, 2)
        prs.write_text(json.dumps([{"headRefName": "release/v0.3.2-rc.2"}]), encoding="utf-8")
        self.assertEqual(json.loads(self.decide_cli(*extra).stdout)["action"], "NOOP")
        prs.write_text("{garbage", encoding="utf-8")
        result = self.decide_cli(*extra)
        self.assertEqual(json.loads(result.stdout)["action"], "NOOP")
        self.assertIn("::warning::input unreadable:", result.stderr)
        self.assertEqual(cut.parse_ls_remote_heads(f"{HEAD}\trefs/heads/a/b\n{HEAD}\trefs/tags/t\njunk"), ["a/b"])

    def test_devel_ready_cli_requires_success_for_required_checks(self):
        runs, status, rules, branch = (self.root / name for name in ("runs", "status", "rules", "branch"))
        rules.write_text(json.dumps(DevelReadinessTests.RULES), encoding="utf-8")
        status.write_text(json.dumps(dict(state="success", total_count=0, statuses=[])), encoding="utf-8")
        branch.write_text(json.dumps(dict(name="devel")), encoding="utf-8")

        def ready(conclusion):
            runs.write_text(json.dumps([DevelReadinessTests.run_of("build"),
                                        dict(name="lint", status="completed", conclusion=conclusion)]),
                            encoding="utf-8")
            return self.run_cli("devel-ready", "--check-runs", str(runs), "--status", str(status),
                                "--rules", str(rules), "--branch", str(branch))

        result = ready("success")
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, "ready\n", ""))
        for conclusion in ("skipped", "neutral", "failure"):
            result = ready(conclusion)
            self.assertEqual((result.returncode, result.stdout), (1, ""))
            self.assertIn("lint", result.stderr)
        for path, garbage in ((runs, "{garbage"), (rules, "[]"), (status, "\xff")):
            original = path.read_bytes()
            path.write_bytes(garbage.encode("latin-1"))
            result = self.run_cli("devel-ready", "--check-runs", str(runs), "--status", str(status),
                                  "--rules", str(rules))
            self.assertEqual(result.returncode, 1, garbage)
            self.assertTrue(result.stderr)
            path.write_bytes(original)
        branch.unlink()
        self.assertEqual(self.run_cli("devel-ready", "--check-runs", str(runs), "--status", str(status),
                                      "--rules", str(rules), "--branch", str(branch)).returncode, 1)
        self.assertEqual(self.run_cli("devel-ready", "--check-runs", str(runs)).returncode, 2)

    def test_devel_ready_cli_exempts_only_pull_request_only_contexts(self):
        runs, status, rules, workflows = (self.root / name for name in ("runs", "status", "rules", "workflows"))
        workflows.mkdir()
        (workflows / "pr.yml").write_text(
            "name: PR gate\non:\n  pull_request:\njobs:\n  gate:\n    name: PR gate / fresh\n    runs-on: x\n",
            encoding="utf-8")
        (workflows / "push.yml").write_text(
            "name: Push\non:\n  push:\njobs:\n  build:\n    runs-on: x\n", encoding="utf-8")
        status.write_text(json.dumps(dict(state="success", total_count=0, statuses=[])), encoding="utf-8")
        rules.write_text(json.dumps([dict(type="required_status_checks", parameters=dict(required_status_checks=[
            dict(context="build"), dict(context="PR gate / fresh")]))]), encoding="utf-8")

        def ready(names, *extra):
            runs.write_text(json.dumps([dict(name=name, status="completed", conclusion="success")
                                        for name in names]), encoding="utf-8")
            return self.run_cli("devel-ready", "--check-runs", str(runs), "--status", str(status),
                                "--rules", str(rules), *extra)

        result = ready(["build"], "--workflows", str(workflows))
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, "ready\n", ""))
        self.assertEqual(ready(["build"]).returncode, 1)
        result = ready(["PR gate / fresh"], "--workflows", str(workflows))
        self.assertEqual(result.returncode, 1)
        self.assertIn("build", result.stderr)
        self.assertEqual(ready(["build"], "--workflows", str(workflows / "missing")).returncode, 1)

    def test_resumption_inputs_through_the_cli(self):
        self.files["tags"].write_text(f"{OTHER}\trefs/tags/v0.3.2-rc.1\n", encoding="utf-8")
        main, branches, prs, resumable = (self.root / name for name in ("main", "branches", "prs", "resumable"))
        main.write_text("0.3.2-rc.1\n", encoding="utf-8")
        branches.write_text(f"{HEAD}\trefs/heads/release/v0.3.2-rc.2\n", encoding="utf-8")
        prs.write_text("[]", encoding="utf-8")
        resumable.write_text("release/v0.3.2-rc.2\n\n", encoding="utf-8")
        extra = ("--main-version-file", str(main), "--branches", str(branches), "--open-prs", str(prs),
                 "--devel-in-main", "false")
        self.assertEqual(json.loads(self.decide_cli(*extra).stdout)["action"], "NOOP")
        decision = json.loads(self.decide_cli(*extra, "--resumable-branches", str(resumable)).stdout)
        self.assertEqual((decision["action"], decision["branch"], decision["base"], decision["version"]),
                         ("RESUME-PR", "release/v0.3.2-rc.2", "main", "0.3.2-rc.2"))
        resumable.write_text("release/v0.3.2-rc.3\n", encoding="utf-8")
        self.assertEqual(json.loads(self.decide_cli(*extra, "--resumable-branches", str(resumable)).stdout)["action"],
                         "NOOP")

    def test_finalization_inputs_through_the_cli(self):
        self.files["VERSION"].write_text("0.3.2-rc.1\n", encoding="utf-8")
        self.files["tags"].write_text(f"{HEAD}\trefs/tags/v0.3.2-rc.1\n", encoding="utf-8")
        branches, prs, releases, devel = (self.root / name for name in ("branches", "prs", "releases", "devel"))
        branches.write_text(f"{HEAD}\trefs/heads/release/v0.3.2-rc.1\n", encoding="utf-8")
        prs.write_text("[]", encoding="utf-8")
        releases.write_text(json.dumps([{"tagName": "v0.3.2-rc.1", "isDraft": False}]), encoding="utf-8")
        devel.write_bytes(b"0.3.2-dev\r\n")
        extra = ("--branches", str(branches), "--open-prs", str(prs), "--releases", str(releases),
                 "--devel-in-main", "true", "--devel-version-file", str(devel))
        decision = json.loads(self.decide_cli(*extra, branch="main").stdout)
        self.assertEqual((decision["action"], decision["branch"], decision["base"], decision["version"]),
                         ("FINALIZE", "release/v0.3.2", "main", "0.3.2"))
        self.assertEqual(json.loads(self.decide_cli(*extra[:-4], "--devel-in-main", "true",
                                                  branch="main").stdout)["action"], "NOOP")
        for invalid in (b"", b"0.3.2-de", b"\xff"):
            devel.write_bytes(invalid)
            self.assertEqual(json.loads(self.decide_cli(*extra, branch="main").stdout)["action"], "NOOP")
        devel.unlink()
        for directory in (False, True):
            if directory:
                devel.mkdir()
            result = self.decide_cli(*extra, branch="main")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)["action"], "NOOP")
            self.assertIn("::warning::input unreadable:", result.stderr)
        devel.rmdir()
        devel.write_text("0.3.2-dev", encoding="utf-8")
        releases.write_text(json.dumps([{"tagName": "v0.3.2-rc.1", "isDraft": True}]), encoding="utf-8")
        decision = json.loads(self.decide_cli(*extra, branch="main").stdout)
        self.assertEqual((decision["action"], decision["tag"], decision["sha"]), ("RESUME-CUT", "v0.3.2-rc.1", HEAD))
        self.assertEqual(json.loads(self.decide_cli(branch="main").stdout)["action"], "NOOP")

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
        if os.name == "posix":  # os.mkfifo exists only on POSIX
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
        for version, tag, status in (("0.3.2-rc.2", "v0.3.2-rc.2", 0),
                                     ("0.3.2", "v0.3.2", 0),
                                     ("0.3.2-dev", "v0.3.2-rc.2", 1),
                                     ("0.3.2-dev", "v0.3.2", 1),
                                     ("0.3.2-rc.2", "v0.3.2", 1),
                                     ("0.3.2", "v0.3.2-rc.2", 1),
                                     ("broken", "v0.3.2", 1)):
            self.files["VERSION"].write_text(version, encoding="utf-8")
            result = self.run_cli("check-tag", "--tag", tag, "--version-file", str(self.files["VERSION"]))
            self.assertEqual(result.returncode, status, result.stderr)
            self.assertEqual(result.stdout, version + "\n" if status == 0 else "")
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

    def test_workflow_drift_cli_warns_and_summarizes_without_failing(self):
        main, devel, summary = (self.root / name for name in ("main.yml", "devel.yml", "summary"))
        devel.write_bytes(b"name: Release cut\n")
        for content, status in ((None, "missing-on-main"), (b"old\n", "different"),
                                (devel.read_bytes(), "identical")):
            if content is not None:
                main.write_bytes(content)
            summary.write_text("", encoding="utf-8")
            result = self.run_cli("workflow-drift", "--main-file", str(main), "--devel-file", str(devel),
                                  "--github-summary", str(summary))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(status, result.stdout)
            if status == "identical":
                self.assertNotIn("::warning::", result.stdout)
                self.assertEqual(summary.read_text(encoding="utf-8"), "")
            else:
                self.assertIn("::warning::", result.stdout)
                self.assertIn(status, summary.read_text(encoding="utf-8"))
                self.assertIn("promotion", summary.read_text(encoding="utf-8"))
        devel.unlink()
        result = self.run_cli("workflow-drift", "--main-file", str(main), "--devel-file", str(devel),
                              "--github-summary", str(self.root))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("::warning::", result.stdout)
        self.assertIn("unreadable", result.stdout)
        self.assertIn("::warning::summary unwritable:", result.stderr)


class WorkflowDriftTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.main = self.root / "main.yml"
        self.devel = self.root / "devel.yml"
        self.main.write_bytes(b"name: Release cut\n")
        self.devel.write_bytes(self.main.read_bytes())

    def test_identical(self):
        self.assertEqual(cut.workflow_drift(self.main, self.devel), "identical")
        self.main.write_bytes(b"")
        self.devel.write_bytes(b"")
        self.assertEqual(cut.workflow_drift(self.main, self.devel), "identical")

    def test_differing_including_line_endings_and_partial_data(self):
        for data in (b"name: Other\n", b"name: Release cut\r\n", b"name:", b"", b"\xff"):
            with self.subTest(data=data):
                self.main.write_bytes(data)
                self.assertEqual(cut.workflow_drift(self.main, self.devel), "different")

    def test_missing_on_main(self):
        self.main.unlink()
        self.assertEqual(cut.workflow_drift(self.main, self.devel), "missing-on-main")

    def test_missing_devel_or_unreadable_files(self):
        self.devel.unlink()
        self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")
        self.devel.mkdir()
        self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")
        self.devel.rmdir()
        self.devel.write_bytes(b"name: Release cut\n")
        self.main.unlink()
        self.main.mkdir()
        self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")
        with patch.object(cut.os, "open", side_effect=PermissionError("denied")):
            self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")

    def test_oversize_and_special_files_are_bounded(self):
        for path in (self.main, self.devel):
            original = path.read_bytes()
            path.write_bytes(b"x" * (1024 * 1024 + 1))
            self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")
            path.unlink()
            if os.name == "posix":  # os.mkfifo exists only on POSIX
                os.mkfifo(path)
                self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")
                path.unlink()
            path.write_bytes(original)

    def test_growth_after_stat_is_bounded(self):
        metadata = self.main.stat()
        self.main.write_bytes(b"x" * (1024 * 1024 + 1))
        with patch.object(cut.os, "fstat", return_value=metadata):
            self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")

    def test_main_read_errors_are_drift(self):
        with patch.object(cut, "_read_workflow", side_effect=[b"workflow", PermissionError("denied")]):
            self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")
        with patch.object(cut, "_read_workflow", side_effect=[b"workflow", ValueError("invalid")]):
            self.assertEqual(cut.workflow_drift(self.main, self.devel), "unreadable")


class HistoryRuleTests(unittest.TestCase):
    """Every tag the cut would create must pass the validator's main-history rule.

    validate_git_record accepts a tag commit and a qualified commit only on
    origin/main's first-parent history. This walks a real repository through the whole
    release (promotion, RC, a fix and re-promotion, finalization, final) and feeds each
    state's VERSION, tags and heads to the decision tool for both branches, then runs
    the validator on every tag the decision would create.
    """

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        self.env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                        GIT_AUTHOR_NAME="Fixture", GIT_AUTHOR_EMAIL="fixture@example.org",
                        GIT_COMMITTER_NAME="Fixture", GIT_COMMITTER_EMAIL="fixture@example.org")
        self.git("init", "-q", "-b", "main", "--template=")
        self.write("VERSION", "0.3.1\n")
        self.git("add", "-A")
        self.commit("Release 0.3.1")
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")
        self.git("switch", "-q", "-c", "devel")
        self.write("VERSION", "0.3.2-dev\n")
        self.write("feature.txt", "feature\n")
        self.git("add", "-A")
        self.commit("Develop 0.3.2")
        self.decisions = []
        self.tags = {}

    def git(self, *args):
        result = subprocess.run(["git", "-C", str(self.root), *args], env=self.env, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, check=True)
        return result.stdout.decode().strip()

    def write(self, name, text):
        (self.root / name).write_text(text, encoding="utf-8")

    def commit(self, message):
        self.git("commit", "-q", "--allow-empty", "-m", message)
        return self.git("rev-parse", "HEAD")

    def head(self, branch):
        return self.git("rev-parse", "devel" if branch == "devel" else "refs/remotes/origin/main")

    def promote(self, version, fix=None):
        """Land a release branch on main the way the promote job's pull request does."""
        name = f"release/v{version}"
        self.git("switch", "-q", "devel")
        if fix:
            self.write("feature.txt", fix + "\n")
            self.git("add", "-A")
            self.commit(fix)
        self.git("switch", "-q", "-c", name)
        self.git("merge", "-q", "--no-edit", "refs/remotes/origin/main")
        self.write("VERSION", version + "\n")
        self.git("add", "VERSION")
        self.commit(f"Set VERSION to {version}")
        self.git("switch", "-q", "--detach", "refs/remotes/origin/main")
        self.git("merge", "-q", "--no-ff", "-m", f"Merge {name}", name)
        merged = self.git("rev-parse", "HEAD")
        self.git("update-ref", "refs/remotes/origin/main", merged)
        self.git("switch", "-q", "devel")
        return merged

    def decide_everywhere(self, label, **extra):
        """Run the decision for both branches at their current heads, as the workflow does."""
        found = {}
        main_version = self.git("show", "refs/remotes/origin/main:VERSION")
        devel_in_main = subprocess.run(["git", "-C", str(self.root), "merge-base", "--is-ancestor",
                                        "devel", "refs/remotes/origin/main"], env=self.env).returncode == 0
        for branch in ("main", "devel"):
            head = self.head(branch)
            version = self.git("show", f"{head}:VERSION")
            values = inputs(branch=branch, version_text=version, head_sha=head, tags=dict(self.tags),
                            gates=dict(commit=head, results={
                                name: "pass" for name in ("main-checks", *cut.REQUIRED_GATES, *cut.PROMOTE_GATES)}))
            values.update(main_version_text=main_version, branches=[], open_prs=[],
                          devel_in_main=devel_in_main, devel_version_text=self.git("show", "devel:VERSION"), **extra)
            decision = cut.decide(**values)
            self.decisions.append((label, branch, decision))
            found[branch] = decision
        return found

    def test_every_cut_tag_lies_on_main_first_parent_history(self):
        releases = []
        # 1. devel is green and unpromoted: a promotion, never a tag.
        found = self.decide_everywhere("devel ready", releases=releases)
        self.assertEqual(found["devel"].action, "PROMOTE")
        self.assertEqual(found["devel"].version, "0.3.2-rc.1")
        # 2. main carries 0.3.2-rc.1: it is cut at the main head.
        rc1 = self.promote("0.3.2-rc.1")
        found = self.decide_everywhere("rc.1 on main", releases=releases)
        self.assertEqual((found["main"].action, found["main"].tag, found["main"].sha),
                         ("CUT-RC", "v0.3.2-rc.1", rc1))
        # 3. rc.1 is cut and published; a fix lands on devel and is re-promoted as rc.2.
        self.tags["v0.3.2-rc.1"] = rc1
        releases.append(dict(tagName="v0.3.2-rc.1", isDraft=False))
        found = self.decide_everywhere("fix on devel", releases=releases)
        self.assertEqual(found["main"].action, "FINALIZE")
        self.write("feature.txt", "fix\n")
        self.git("add", "-A")
        self.commit("Fix after rc.1")
        found = self.decide_everywhere("fix on devel", releases=releases)
        self.assertEqual(found["main"].action, "NOOP")
        self.assertEqual((found["devel"].action, found["devel"].version), ("PROMOTE", "0.3.2-rc.2"))
        rc2 = self.promote("0.3.2-rc.2")
        found = self.decide_everywhere("rc.2 on main", releases=releases)
        self.assertEqual((found["main"].action, found["main"].tag, found["main"].sha),
                         ("CUT-RC", "v0.3.2-rc.2", rc2))
        # 4. rc.2 is published: main is finalized, then the final is cut at the main head.
        self.tags["v0.3.2-rc.2"] = rc2
        releases.append(dict(tagName="v0.3.2-rc.2", isDraft=False))
        found = self.decide_everywhere("rc.2 published", releases=releases)
        self.assertEqual((found["main"].action, found["main"].version), ("FINALIZE", "0.3.2"))
        final = self.promote("0.3.2")
        found = self.decide_everywhere("final on main", releases=releases)
        self.assertEqual((found["main"].action, found["main"].tag, found["main"].sha),
                         ("CUT-FINAL", "v0.3.2", final))
        # main only ever received VERSION changes beyond what devel promoted.
        self.assertEqual(self.git("diff", "--name-only", "devel", "refs/remotes/origin/main"), "VERSION")

        cuts = [(label, branch, decision) for label, branch, decision in self.decisions
                if decision.action in ("CUT-RC", "CUT-FINAL")]
        self.assertEqual([decision.tag for _, _, decision in cuts], ["v0.3.2-rc.1", "v0.3.2-rc.2", "v0.3.2"])
        history = gate.main_first_parent_history(self.root)
        for label, branch, decision in cuts:
            with self.subTest(label=label, branch=branch, tag=decision.tag):
                self.assertEqual(branch, "main")
                self.assertIn(decision.sha, history)
                # The validator's own history rule is the first refusal on a bad commit, and
                # the next one (the committed gate record) on a good one.
                self.git("switch", "-q", "--detach", decision.sha)
                with self.assertRaises(gate.GateError) as refused:
                    gate.validate_git_record(self.root, decision.tag[1:], decision.sha)
                self.assertNotIn("first-parent", str(refused.exception))
                self.assertIn("committed gate record", str(refused.exception))
                self.git("switch", "-q", "devel")
        # devel produced no cut at any step, and no devel commit is on main's history.
        self.assertFalse([1 for _, branch, decision in cuts if branch == "devel"])
        self.assertNotIn(self.head("devel"), history)


class WorkflowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflow = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        cls.release = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")

    def test_stub_path_header_quotes_apostrophes_in_both_shells(self):
        directory = Path("O'Brien profile") / "commands"
        for platform in ("linux", "win32"):
            with self.subTest(platform=platform):
                with patch.object(sys, "platform", platform):
                    header = stub_path_header(directory)
                script = ('cygpath() { [[ $# == 2 && $1 == -u ]] && printf "%s" "$2"; }\n'
                          'PATH=original\n' + header + 'printf "%s" "$PATH"\n')
                result = subprocess.run([BASH, "--noprofile", "--norc"], input=script, capture_output=True,
                                        text=True, encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, directory.as_posix() + ":original")

    def test_cut_triggers_and_top_level_permissions(self):
        triggers = self.workflow.split("on:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertEqual(re.findall(r"(?m)^  ([a-z_]+):", triggers), ["schedule", "workflow_dispatch"])
        self.assertIn('cron: "23 */6 * * *"', triggers)
        self.assertRegex(triggers, r"dry_run:\n(?:        .*\n)*        type: boolean\n        default: true")
        self.assertEqual(self.workflow.split("\npermissions:\n", 1)[1].split("\n\n", 1)[0], "  contents: read")
        self.assertIn("  group: release-cut\n  cancel-in-progress: false", self.workflow)

    def test_final_decision_is_logged_and_annotated_after_resume_selection(self):
        # Execute the real tail of the loop with offline decisions for each branch.
        shell = release_script(job_blocks(self.workflow)["decide"])
        tail = shell[shell.index('action=$(jq -r \'.action\' decision.json)'):]
        script = '''set -euo pipefail
resume_decision=
for branch in main devel; do
    cp "$branch.json" decision.json
''' + tail
        noop = dict(action="NOOP", reason="Milestone has 2 open issues.", branch="")
        resume = dict(action="RESUME-CUT", reason="Build missing.", branch="")
        for event, main, level, branch, decision in (
                ("schedule", noop, "notice", "devel", noop),
                ("workflow_dispatch", noop, "warning", "devel", noop),
                ("workflow_dispatch", resume, "notice", "main", resume)):
            with self.subTest(event=event, decision=decision), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                for name, data in (("main", main), ("devel", noop)):
                    (root / f"{name}.json").write_text(json.dumps(data) + "\n", encoding="utf-8")
                result = subprocess.run(
                    [BASH, "--noprofile", "--norc", "-c", script], cwd=root,
                    env={**os.environ, "GITHUB_EVENT_NAME": event, "GITHUB_OUTPUT": "output",
                         "GITHUB_STEP_SUMMARY": "summary"}, capture_output=True, text=True,
                    encoding="utf-8", timeout=HANG_GUARD_SECONDS)
                self.assertEqual(result.returncode, 0, result.stderr)
                message = f"action={decision['action']} reason={decision['reason']} branch={branch}"
                self.assertEqual([line for line in result.stdout.splitlines() if line.startswith("::")],
                                 [f"::{level}::{message}"])
                self.assertIn(message, result.stdout.splitlines())
                self.assertIn(decision["reason"], (root / "summary").read_text(encoding="utf-8"))

    def test_decision_is_read_only_and_trusted(self):
        jobs = job_blocks(self.workflow)
        self.assertEqual(set(jobs), {"dry-run-credentials", "decide", "resume-state", "resume", "cut", "promote", "publish"})
        decision = jobs["decide"]
        permissions = decision.split("    permissions:\n", 1)[1].split("    outputs:", 1)[0]
        self.assertEqual(dict(re.findall(r"      ([a-z-]+): ([a-z]+)", permissions)),
                         {"contents": "read", "issues": "read", "pull-requests": "read", "checks": "read", "statuses": "read",
                          "attestations": "read", "actions": "read"})  # the gate validator verifies native record attestations
        self.assertNotIn("secrets.", decision)
        self.assertIn("          ref: devel", decision)
        self.assertIn("          fetch-depth: 0", decision)
        self.assertIn("          persist-credentials: false", decision)
        self.assertIn("for branch in main devel; do", decision)
        # Gates qualify the candidate version (the RC or final in main's VERSION) in a checkout of the head.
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

    def test_native_evidence_passes_only_after_the_validator_run_succeeded(self):
        # native-evidence is a label for the same validate_release_gates.py run that sets
        # release-gates: record and verdict files alone must never mark it pass.
        shell = job_blocks(self.workflow)["decide"].split("        run: |\n", 1)[1]
        main = self.branch_blocks(shell)[0]
        self.assertEqual(main.count("native_gate=pass"), 1)
        success = re.search(r"(?m)^( +)release_gate=pass\n", main)
        self.assertIsNotNone(success, "main must set release_gate=pass when the validator succeeds")
        closing = re.search(rf"(?m)^{success[1][:-2]}fi\n", main[success.end():])
        self.assertIsNotNone(closing)
        success_body = main[success.end():success.end() + closing.start()]
        self.assertIn("native_gate=pass", success_body)
        self.assertEqual(main.count("validate_release_gates.py"), 1)

    def test_decide_passes_devel_version_and_ancestry_before_the_loop(self):
        shell = job_blocks(self.workflow)["decide"].split("        run: |\n", 1)[1]
        before, loop = shell.split("for branch in main devel; do", 1)
        self.assertIn('git show refs/remotes/origin/devel:VERSION > devel-version.txt || : > devel-version.txt', before)
        self.assertIn('--devel-version-file devel-version.txt', loop)
        self.assertIn('--devel-in-main "$devel_in_main"', loop)

    def test_decide_reports_workflow_drift_after_fetch_without_a_failure_guard(self):
        shell = job_blocks(self.workflow)["decide"].split("        run: |\n", 1)[1]
        capture = 'git show refs/remotes/origin/main:.github/workflows/release-cut.yml'
        compare = 'python3 -I -B tools/release/release_cut.py workflow-drift'
        self.assertLess(shell.index("git fetch"), shell.index(capture))
        self.assertLess(shell.index(capture), shell.index(compare))
        self.assertLess(shell.index(compare), shell.index("for branch in main devel; do"))
        self.assertIn('|| rm -f "$main_workflow"', shell)
        self.assertIn('--main-file "$main_workflow" --devel-file .github/workflows/release-cut.yml', shell)
        self.assertIn('--github-summary "$GITHUB_STEP_SUMMARY"', shell)

    @staticmethod
    def branch_blocks(shell):
        """Split the decide loop's branch test into its main block and its devel block."""
        opening = re.search(r'(?m)^( +)if test "\$branch" = main; then\n', shell)
        assert opening, "decide must treat main and devel differently"
        indent = opening[1]
        rest = shell[opening.end():]
        divider = re.search(rf"(?m)^{indent}else\n", rest)
        closing = re.search(rf"(?m)^{indent}fi\n", rest[divider.end():])
        return rest[:divider.start()], rest[divider.end():divider.end() + closing.start()], shell[:opening.start()], \
            rest[divider.end() + closing.end():]

    def test_decide_validates_only_main_candidates(self):
        # The validator trusts only main's first-parent history, so running it for a devel
        # commit can never qualify anything; devel only reports CI readiness for promotion.
        shell = job_blocks(self.workflow)["decide"].split("        run: |\n", 1)[1]
        main, devel, before, after = self.branch_blocks(shell)
        self.assertEqual(shell.count("validate_release_gates.py"), 1)
        self.assertIn("validate_release_gates.py", main)
        self.assertEqual(shell.count("release_cut.py candidate"), 1)
        self.assertIn('release_cut.py candidate --branch "$branch" --head "$head"', main)
        self.assertNotIn("--tags", main.split("release_cut.py candidate", 1)[1].split("\n", 2)[1])
        self.assertIn('git worktree add --detach "$tree" "$head"', main)
        for forbidden in ("validate_release_gates.py", "candidate", "git worktree", "--verdicts", "rules/branches/main"):
            self.assertNotIn(forbidden, devel)
            self.assertNotIn(forbidden, before)
            self.assertNotIn(forbidden, after)
        self.assertIn("commits/$head/check-runs?filter=latest", devel)
        # Required contexts come from devel's own rules and must succeed; skipped is not enough.
        self.assertIn("rules/branches/devel", devel)
        self.assertIn("release_cut.py devel-ready", devel)
        # Pull-request-only required contexts are derived from the checked-out workflows, never listed here.
        self.assertIn("--workflows .github/workflows", devel.split("release_cut.py devel-ready", 1)[1])
        self.assertNotIn("Base retarget", devel)
        self.assertNotIn("skipped", devel.split("release_cut.py devel-ready", 1)[1])
        self.assertNotIn('"skipped"', devel)
        self.assertNotIn("neutral", devel.replace("neutral required check", ""))
        self.assertIn("release_gate=pass", devel)
        self.assertNotIn("native_gate=pass", devel)
        self.assertIn("native_gate=pass", main)
        # main is decided first, and the devel head's promotion state is passed in.
        self.assertIn("for branch in main devel; do", shell)
        self.assertIn("git merge-base --is-ancestor refs/remotes/origin/devel refs/remotes/origin/main", before)
        self.assertIn("gh release list", before)

    def test_only_cut_can_write_and_dispatch(self):
        job = job_blocks(self.workflow)["cut"]
        permissions = job.split("    permissions:\n", 1)[1].split("    steps:", 1)[0]
        self.assertEqual(dict(re.findall(r"      ([a-z-]+): ([a-z]+)", permissions)),
                         {"contents": "write", "actions": "write"})
        # Write tokens: cut (signs, pushes, dispatches), publish (publishes), and the state job that
        # lists draft releases, which GitHub returns only to callers with push access. Only cut can
        # dispatch, and only cut has the environment that holds the signing key.
        self.assertEqual(len(re.findall(r"(?m)^      contents: write$", self.workflow)), 3)
        self.assertEqual(len(re.findall(r"(?m)^      actions: write$", self.workflow)), 1)
        state = job_blocks(self.workflow)["resume-state"]
        self.assertEqual(dict(re.findall(r"      ([a-z-]+): ([a-z]+)",
                                         state.split("    permissions:\n", 1)[1].split("    steps:", 1)[0])),
                         {"contents": "write", "actions": "read"})
        self.assertNotIn("environment:", state)
        self.assertNotIn("secrets.", state)
        self.assertIn("    environment: release-cut", job)
        self.assertIn("""contains(fromJSON('["CUT-RC","CUT-FINAL","RESUME-CUT"]'), needs.decide.outputs.action)""", job)
        self.assertIn("github.event_name == 'schedule' || inputs.dry_run == false", job)
        self.assertIn('actions/workflows/release.yml/dispatches', job)
        self.assertIn('-f "ref=$TAG" -F return_run_details=true', job)
        self.assertEqual(job.count("gh api --method POST"), 1)
        self.assertNotIn("publish=true", job)
        shell = release_script(job)
        self.assertNotIn("${{", shell)
        self.assertLess(shell.index("git ls-remote --exit-code"), shell.index("git tag -s"))
        self.assertIn('test "$status" -ne 2', shell)
        self.assertIn('git push origin "refs/tags/$TAG"', shell)
        self.assertEqual(shell.count("git push"), 1)
        self.assertEqual(shell.count("git tag -s"), 1)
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
        self.assertIn("""contains(fromJSON('["PROMOTE","FINALIZE","BUMP-DEVEL","RESUME-PR"]'), needs.decide.outputs.action)""", promote)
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
        # Devel-based branches take main first, so VERSION and the release record never conflict;
        # the main-based finalization is a VERSION-only commit.
        merge = shell.index('git merge --no-edit -m "Merge main into $BRANCH" refs/remotes/origin/main')
        self.assertIn('test "$ACTION" = PROMOTE || test "$ACTION" = BUMP-DEVEL', shell[:merge])
        self.assertLess(shell.index("git switch -c"), merge)
        self.assertLess(merge, shell.index('printf \'%s\\n\' "$NEW_VERSION" > VERSION'))
        self.assertNotIn("FINALIZE", shell[shell.index("git switch -c"):merge])
        self.assertIn("git config commit.gpgsign true", shell)
        self.assertIn("PROMOTE:main|FINALIZE:main|BUMP-DEVEL:devel|RESUME-PR:main|RESUME-PR:devel", shell)
        self.assertIn('"$BRANCH" == "release/v$NEW_VERSION"', shell)
        for pattern in ("BRANCH", "NEW_VERSION"):
            self.assertIn(r"(-dev|-rc\.[1-9][0-9]*)?$", shell.split(f'[[ "${pattern}" =~', 1)[1].split("\n", 1)[0])
        for outputs in ("branch", "base", "version"):
            self.assertIn(f"{outputs}: ${{{{ steps.decide.outputs.{outputs} }}}}", self.workflow)
        self.assertIn("--main-version-file main-version.txt --branches branches.txt --open-prs open-prs.json", self.workflow)
        self.assertIn('--releases releases.json --resumable-branches resumable.txt --devel-in-main "$devel_in_main"',
                      self.workflow)

    def test_cut_job_resumes_an_existing_tag_only_after_verifying_its_target(self):
        shell = release_script(job_blocks(self.workflow)["cut"])
        self.assertIn("ACTION: ${{ needs.decide.outputs.action }}", job_blocks(self.workflow)["cut"])
        # A plain cut still refuses to replace a tag; only RESUME-CUT may reuse one.
        refusal = shell.index('echo "Refusing to replace existing tag $TAG."')
        self.assertIn('test "$ACTION" != RESUME-CUT', shell[:refusal])
        verify = shell.index('git rev-parse --verify "refs/tags/$TAG^{commit}"')
        self.assertIn('test "$target" != "$SHA"', shell[verify:])
        self.assertLess(refusal, verify)
        self.assertLess(verify, shell.index("resume=true"))
        # Tagging and pushing happen only when not resuming; the dispatch is separate and guarded.
        self.assertLess(shell.index('if test "$resume" = false; then\n            git tag -s'),
                        shell.index("git push origin"))
        self.assertLess(shell.index("git push origin"), shell.index("gh api --method POST"))
        guard = shell[shell.index('if test "$resume" = true; then'):shell.index("gh api --method POST")]
        # The cut job takes the decision from the resume job and runs no helper and no lookup itself.
        for name in ("BUILD_ACTION", "RESUME_RUN_ID", "MISSING_DRAFT"):
            self.assertIn(f"{name}: ${{{{ needs.resume.outputs.", job_blocks(self.workflow)["cut"])
        self.assertIn("needs: [decide, resume]", job_blocks(self.workflow)["cut"])
        for forbidden in ("gh run list", "gh api --paginate", "gh release", "git fetch --no-tags origin +refs/heads/devel",
                          "release_cut.py", "python3", "env -i"):
            self.assertNotIn(forbidden, shell)
        self.assertIn('case "$BUILD_ACTION" in', guard)
        self.assertIn('case "$MISSING_DRAFT" in', guard)
        self.assertEqual(guard.count("Invalid release build decision; refusing to dispatch."), 2)
        # The decision jobs: state with the write token (workflow shell only), then the isolated helper job.
        blocks = job_blocks(self.workflow)
        state = blocks["resume-state"]
        self.assertIn('gh api --paginate "repos/${GITHUB_REPOSITORY}/releases?per_page=100"', state)
        self.assertIn("gh run list --workflow release.yml --branch \"$TAG\"", state)
        self.assertNotIn("gh release list", state)
        self.assertNotIn("--limit 200", state)
        resume = blocks["resume"]
        self.assertIn("needs: [decide, resume-state]", resume)
        self.assertIn("contents/tools/release/release_cut.py?ref=refs/heads/devel", resume)
        self.assertIn('env -i PATH="$PATH" python3 -I -B "$helper" resume-build', resume)
        self.assertNotIn("gh release view", self.workflow.split("  cut:\n", 1)[0])
        self.assertIn('Tag $TAG to resume is missing', shell)

    def test_promotion_job_resumes_a_branch_without_a_pull_request(self):
        shell = job_blocks(self.workflow)["promote"].split("        run: |\n", 1)[1]
        self.assertIn("SHA: ${{ needs.decide.outputs.sha }}", job_blocks(self.workflow)["promote"])
        existing = shell[shell.index("git ls-remote --exit-code --heads"):shell.index("git switch -c")]
        # An existing branch resumes only with no pull request of any state, this version and this head.
        self.assertIn('gh pr list --state all --head "$BRANCH"', existing)
        self.assertIn('test "$tip_version" != "$NEW_VERSION"', existing)
        self.assertIn('git merge-base --is-ancestor "$SHA" "refs/remotes/origin/$BRANCH"', existing)
        self.assertIn("resume=true", existing)
        refusal = existing.index('Branch $BRANCH to resume is missing; refusing to recreate it.')
        self.assertIn('test "$ACTION" = RESUME-PR', existing[:refusal])
        self.assertIn("exit 1", existing[refusal:])
        self.assertEqual(shell.count("exit 0"), 3)
        # A resumed branch is neither re-created nor re-pushed: only the pull request follows.
        self.assertLess(shell.index('if test "$resume" = false; then'), shell.index("git switch -c"))
        self.assertLess(shell.index("git push origin"), shell.index("gh pr create"))
        self.assertEqual(shell.count("git push"), 1)
        self.assertEqual(shell.count("gh pr create"), 1)
        self.assertNotIn("--force", shell)

    def run_resume_step(self, job, **changes):
        """Execute the actual workflow shell with argv-logging command stubs."""
        stub = r'''#!/usr/bin/env bash
set -euo pipefail
tool=${0##*/}
printf '%s\t' "$tool" "$@" >> "$CALLS"
printf '\n' >> "$CALLS"
case "$tool:$1" in
  git:ls-remote) exit "$REMOTE_STATUS" ;;
  git:rev-parse) printf '%s\n' "$SHA" ;;
  git:fetch|git:config|git:switch|git:merge|git:add|git:commit|git:push) ;;
  gh:release)
    case "$2" in
      view) echo true ;;
      *) exit 2 ;;
    esac ;;
  gh:run)
    test "$2" = list || exit 2
    test "$RUN_ERROR" = false || exit 1
    if test -n "$RUN_JSON"; then
      # The real CLI output shape: gh applies the --jq expression to this JSON.
      query=
      while test "$#" -gt 0; do
        if test "$1" = --jq; then query=$2; fi
        shift
      done
      printf '%s\n' "$RUN_JSON" | jq -r "$query"
    else
      printf '%s\n' "$EXISTING"
    fi ;;
  gh:api)
    if test "$2" = -H; then
      # The helper download: the devel branch, through the contents API, written to stdout.
      test "$HELPER_FAILURE" != fetch || exit 1
      [[ "$4" == "repos/owner/repo/contents/tools/release/release_cut.py?ref=refs/heads/devel" ]] || exit 2
      if test "$HELPER_FAILURE" = invalid; then echo 'raise ValueError("invalid helper")'
      elif test "$HELPER_FAILURE" = answer; then echo 'print("unexpected")'
      elif test "$HELPER_FAILURE" = env; then
        echo 'import os, sys; print("ENV:" + ",".join(sorted(os.environ)), file=sys.stderr); print("dispatch")'
      else cat "$REAL_HELPER"; fi
      exit 0
    fi
    if test "$2" = --paginate; then
      # The complete release listing: emulates gh applying its --jq to the REST pages.
      test "$RELEASE_ERROR" = false || exit 1
      [[ "$3" == "repos/owner/repo/releases?per_page=100" ]] || exit 2
      printf '%s\n' "$LISTED_RELEASES" | jq -c '.[]'
      exit 0
    fi
    test "$2" = --method && test "$3" = POST || exit 2
    [[ "$4" == */actions/workflows/release.yml/dispatches ]] || exit 2
    echo 303 ;;
  gh:pr)
    case "$2" in list) echo 0 ;; create|merge) ;; *) exit 2 ;; esac ;;
  *) echo "Unexpected command: $tool $*" >&2; exit 2 ;;
esac
'''
        with tempfile.TemporaryDirectory(prefix="release resume ") as directory:
            root = Path(directory)
            commands = root / "commands"
            commands.mkdir()
            for name in ("git", "gh"):
                executable = commands / name
                executable.write_bytes(stub.encode("utf-8"))
                executable.chmod(0o755)
            # The steps run python3, which a Windows Python install does not provide: use this interpreter.
            # The shim drops the variables its own Bash exports, so env -i still reaches the helper scrubbed.
            python3 = commands / "python3"
            python3.write_bytes(('#!/usr/bin/env bash\n'
                                 f'exec env -u PWD -u SHLVL "{Path(sys.executable).as_posix()}" "$@"\n').encode("utf-8"))
            python3.chmod(0o755)
            calls, output, summary = (root / name for name in ("calls", "output", "summary"))
            for path in (calls, output, summary):
                path.touch()
            env = {**os.environ, "PATH": str(commands) + os.pathsep + os.environ["PATH"],
                   "CALLS": calls.as_posix(), "REAL_HELPER": SCRIPT.as_posix(), "RUNNER_TEMP": root.as_posix(),
                   "GITHUB_OUTPUT": output.as_posix(), "GITHUB_STEP_SUMMARY": summary.as_posix(),
                   "GITHUB_REPOSITORY": "owner/repo", "ACTION": "RESUME-CUT", "SHA": HEAD,
                   "TAG": ResumeBuildTests.TAG, "BRANCH": "release/v0.3.2-rc.1", "BASE": "main",
                   "NEW_VERSION": "0.3.2-rc.1", "RELEASE_PR_TOKEN": "configured",
                   "RELEASE_SIGNING_KEY": "configured", "SIGNER_NAME": "Release signer",
                   "SIGNER_EMAIL": "release@example.invalid", "GH_TOKEN": "configured",
                   "REMOTE_STATUS": "0", "RELEASE_ERROR": "false", "RUN_ERROR": "false",
                   "HELPER_FAILURE": "", "RUN_JSON": "", "EXISTING": "101\tcompleted\tsuccess",
                   "RELEASES": json.dumps([dict(tagName=ResumeBuildTests.TAG, isDraft=True)]), **changes}
            env["LISTED_RELEASES"] = env["RELEASES"]
            if job == "cut":
                # The cut decision spans three jobs. Each step gets only the environment its job
                # declares (plus stub controls), with earlier jobs' outputs passed as job outputs.
                result = self.chain(root, env, calls, output, [
                    ("resume-state", "state"), ("resume", "download"), ("resume", "build"), ("cut", "sign")])
            else:
                shell = job_blocks(self.workflow)[job].split("        run: |\n", 1)[1]
                script = root / "step.sh"
                script.write_bytes((stub_path_header(commands) + textwrap.dedent(shell)).encode("utf-8"))
                result = subprocess.run([BASH, "--noprofile", "--norc", script.as_posix()], cwd=root, env=env,
                                        capture_output=True, text=True, encoding="utf-8", check=False, timeout=HANG_GUARD_SECONDS)
            argv = [line.rstrip("\t").split("\t") for line in calls.read_text(encoding="utf-8").splitlines()]
            return result, argv, output.read_text(encoding="utf-8"), summary.read_text(encoding="utf-8")

    def chain(self, root, env, calls, output, sequence):
        """Run the named steps in order; the cut step writes the returned output file."""
        secrets = {"GH_TOKEN", "RELEASE_PR_TOKEN", "RELEASE_SIGNING_KEY"}
        controls = {key: value for key, value in env.items() if key not in secrets and key not in {
            "TAG", "RELEASES", "ACTION", "BRANCH", "BASE", "NEW_VERSION", "SIGNER_NAME", "SIGNER_EMAIL",
            "GITHUB_OUTPUT"}}
        state_output = {}
        build_output = {}
        result = None
        stderr = ""
        for job, step_id in sequence:
            blocks = job_blocks(self.workflow)
            parts = blocks[job].split("\n      - name:")[1:]
            part = next(item for item in parts if (step_id == "sign" and "Sign" in item.split("\n", 1)[0]
                        or f"id: {step_id}" in item or step_id == "download" and "Download" in item.split("\n", 1)[0]))
            declared = re.findall(r"(?m)^          ([A-Z_]+):", part.split("        run: |\n", 1)[0])
            values = {"GH_REPO": "owner/repo", "TAG": env["TAG"], "RELEASES": state_output.get("releases", ""),
                      "EXISTING_RUN": state_output.get("existing", ""),
                      "RUN_LIST_FAILED": state_output.get("run_list_failed", ""),
                      "BUILD_ACTION": build_output.get("build_action", ""),
                      "RESUME_RUN_ID": build_output.get("run_id", ""),
                      "MISSING_DRAFT": build_output.get("missing_draft", "")}
            step_env = dict(controls)
            for name in declared:
                step_env[name] = values[name] if name in values and name != "TAG" else env[name]
            if step_id == "sign":
                step_env.update({name: env[name] for name in ("BRANCH", "BASE", "NEW_VERSION", "SIGNER_NAME",
                                                              "SIGNER_EMAIL", "ACTION")})
            step_output = root / f"{step_id}-output"
            step_output.touch()
            step_env["GITHUB_OUTPUT"] = step_output.as_posix()
            script = root / f"{step_id}.sh"
            script.write_bytes((stub_path_header(root / "commands") + "PHASE=cut\n"
                                + textwrap.dedent(part.split("        run: |\n", 1)[1])).encode("utf-8"))
            result = subprocess.run([BASH, "--noprofile", "--norc", script.as_posix()], cwd=root, env=step_env,
                                    capture_output=True, text=True, encoding="utf-8", check=False, timeout=HANG_GUARD_SECONDS)
            stderr += result.stderr
            fields = dict(line.split("=", 1) for line in step_output.read_text(encoding="utf-8").splitlines() if "=" in line)
            if step_id == "state":
                state_output = fields
            elif step_id == "build":
                build_output = fields
            elif step_id == "sign":
                output.write_text(step_output.read_text(encoding="utf-8"), encoding="utf-8")
            if result.returncode != 0:
                break
        return subprocess.CompletedProcess(result.args, result.returncode, result.stdout, stderr)

    def test_resume_pr_refuses_a_branch_deleted_after_decision(self):
        for base in ("main", "devel"):
            with self.subTest(base=base):
                result, calls, output, _ = self.run_resume_step(
                    "promote", ACTION="RESUME-PR", REMOTE_STATUS="2", BASE=base)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Branch release/v0.3.2-rc.1 to resume is missing; refusing to recreate it.", result.stderr)
                self.assertEqual(output, "")
                self.assertFalse([call for call in calls if call[:2] in (
                    ["git", "push"], ["git", "switch"], ["git", "commit"])
                    or call[:3] == ["gh", "pr", "create"]], calls)

    def test_promote_still_creates_an_absent_branch(self):
        result, calls, _, _ = self.run_resume_step("promote", ACTION="PROMOTE", REMOTE_STATUS="2")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(["git", "push", "origin", "refs/heads/release/v0.3.2-rc.1"], calls)
        self.assertTrue(any(call[:3] == ["gh", "pr", "create"] for call in calls), calls)
        self.assertTrue(any(call[:2] == ["git", "merge"] for call in calls), calls)

    def test_resume_cut_rebuilds_only_when_successful_runs_draft_is_missing(self):
        for releases, expected in (([dict(tagName=ResumeBuildTests.TAG, isDraft=True)], "101"), ([], "303")):
            with self.subTest(releases=releases):
                result, calls, output, summary = self.run_resume_step("cut", RELEASES=json.dumps(releases))
                self.assertEqual(result.returncode, 0, result.stderr)
                dispatches = [call for call in calls if call[:4] == ["gh", "api", "--method", "POST"]]
                self.assertEqual(len(dispatches), int(expected == "303"), calls)
                self.assertEqual(output, f"run_id={expected}\n")
                self.assertFalse(any(call[:2] in (["git", "tag"], ["git", "push"]) for call in calls), calls)
                if expected == "303":
                    self.assertIn("draft is missing", summary)
                    self.assertIn("fresh build was dispatched", summary)

    def test_resume_cut_refuses_unreadable_or_partial_inputs_before_dispatch(self):
        for change in (dict(RELEASE_ERROR="true"), dict(RELEASES='{"tagName":"x","isDraft":true}'),
                       dict(RELEASES="[{"),
                       dict(RELEASES='[{"tagName":"v0.3.2-rc.1"}]'),
                       dict(HELPER_FAILURE="fetch"),
                       dict(HELPER_FAILURE="invalid"), dict(HELPER_FAILURE="answer"), dict(RUN_ERROR="true"),
                       dict(EXISTING="101\tcompleted\t"), dict(EXISTING="101\tunknown\tsuccess"),
                       dict(EXISTING="101\tcompleted\tsuccess\textra"),
                       dict(EXISTING="null\tcompleted\tsuccess")):
            with self.subTest(change=change):
                result, calls, output, _ = self.run_resume_step("cut", **change)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(output, "")
                self.assertFalse(any(call[:4] == ["gh", "api", "--method", "POST"] for call in calls), calls)

    def test_resume_helper_runs_with_a_scrubbed_environment(self):
        # The helper comes from the mutable devel branch: it must not see the signing key or
        # any token, and gets nothing but PATH (plus the locale Python itself coerces).
        result, calls, output, _ = self.run_resume_step("cut", HELPER_FAILURE="env", RELEASE_PR_TOKEN="secret-pr",
                                                        RELEASE_SIGNING_KEY="secret-key", GH_TOKEN="secret-gh")
        self.assertEqual(result.returncode, 0, result.stderr)
        seen = [line[len("ENV:"):].split(",") for line in result.stderr.splitlines() if line.startswith("ENV:")]
        self.assertEqual(len(seen), 2, result.stderr)
        allowed = {"PATH", "LC_CTYPE"}
        if sys.platform == "win32":
            # The MSYS runtime adds these whenever it starts a native program; none carries a secret.
            allowed |= {"MSYSTEM", "SYSTEMROOT", "WINDIR"}
        for names in seen:
            self.assertIn("PATH", names)
            self.assertLessEqual(set(names), allowed, names)
        for secret in ("secret-pr", "secret-key", "secret-gh"):
            self.assertNotIn(secret, result.stderr)

    def test_cut_job_never_runs_devel_code_with_secrets(self):
        blocks = job_blocks(self.workflow)
        # The devel helper runs in exactly one job: the one with a read-only token, no environment
        # and no secret. The jobs that hold the signing key or a write token run no such code.
        for name in ("resume-state", "cut", "promote", "publish"):
            self.assertNotIn("python3", blocks[name], name)
        for line in blocks["resume"].splitlines():
            if "python3" in line and not line.lstrip().startswith("#"):
                self.assertIn('env -i PATH="$PATH" python3 -I -B', line)
        self.assertEqual(blocks["resume"].count("python3 -I -B"), 2)
        self.assertNotIn("secrets.", blocks["resume"])
        self.assertNotIn("environment:", blocks["resume"])
        self.assertIn("      contents: read\n", blocks["resume"])
        self.assertNotIn("contents: write", blocks["resume"])

    def test_resume_cut_finds_a_release_listed_after_many_others(self):
        others = [dict(tagName=f"v0.1.{number}", isDraft=False) for number in range(250)]
        for target, expected in ((True, "101"), (False, "")):
            with self.subTest(draft=target):
                releases = others + [dict(tagName=ResumeBuildTests.TAG, isDraft=target)]
                result, calls, output, summary = self.run_resume_step("cut", RELEASES=json.dumps(releases))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertFalse(any(call[:4] == ["gh", "api", "--method", "POST"] for call in calls), calls)
                self.assertEqual(output, f"run_id={expected}\n" if expected else "")

    @staticmethod
    def cli_run_list(status, conclusion):
        """The JSON gh run list prints: unfinished runs carry conclusion "" (a string), never null."""
        return json.dumps([dict(conclusion=conclusion, databaseId=101, status=status)])

    def test_resume_cut_reuses_an_active_run_with_the_cli_empty_conclusion(self):
        for status in ("queued", "in_progress", "waiting", "pending", "requested"):
            for conclusion in ("", None):
                with self.subTest(status=status, conclusion=conclusion):
                    result, calls, output, _ = self.run_resume_step(
                        "cut", RELEASES="[]", RUN_JSON=self.cli_run_list(status, conclusion))
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(output, "run_id=101\n")
                    self.assertFalse(any(call[:4] == ["gh", "api", "--method", "POST"] for call in calls), calls)

    def test_resume_cut_still_refuses_a_completed_run_without_a_conclusion(self):
        for conclusion in ("", None):
            with self.subTest(conclusion=conclusion):
                result, calls, output, _ = self.run_resume_step(
                    "cut", RELEASES="[]", RUN_JSON=self.cli_run_list("completed", conclusion))
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(output, "")
                self.assertFalse(any(call[:4] == ["gh", "api", "--method", "POST"] for call in calls), calls)

    def test_resume_cut_cli_shape_keeps_completed_conclusions(self):
        for conclusion, releases, expected in (
                ("success", [dict(tagName=ResumeBuildTests.TAG, isDraft=True)], "101"),
                ("success", [], "303"), ("failure", [], "303"), ("cancelled", [], "303")):
            with self.subTest(conclusion=conclusion, releases=releases):
                result, calls, output, _ = self.run_resume_step(
                    "cut", RELEASES=json.dumps(releases), RUN_JSON=self.cli_run_list("completed", conclusion))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(output, f"run_id={expected}\n")

    def test_resume_cut_active_absent_and_published_states(self):
        for changes, expected in ((dict(RELEASES="[]", EXISTING="101\tin_progress\tunknown"), "101"),
                                  (dict(RELEASES="[]", EXISTING=""), "303"),
                                  (dict(RELEASES="[]", EXISTING="101\tcompleted\tfailure"), "303"),
                                  (dict(RELEASES=json.dumps(published(ResumeBuildTests.TAG)), RUN_ERROR="true"), "")):
            with self.subTest(changes=changes):
                result, calls, output, summary = self.run_resume_step("cut", **changes)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(output, f"run_id={expected}\n" if expected else "")
                self.assertEqual(sum(call[:4] == ["gh", "api", "--method", "POST"] for call in calls),
                                 int(expected == "303"))
                if not expected:
                    self.assertIn("already published", summary)

    def test_decide_lists_only_verified_resumable_branches(self):
        shell = job_blocks(self.workflow)["decide"].split("        run: |\n", 1)[1]
        loop = shell[shell.index(": > resumable.txt"):shell.index("jq -n --arg head")]
        self.assertIn('git show "$tip:VERSION"', loop)
        self.assertIn('test "$tip_version" = "${name#release/v}"', loop)
        self.assertIn('git merge-base --is-ancestor "$head" "$tip"', loop)
        self.assertIn('gh pr list --state all --head "$name"', loop)
        self.assertIn('test "$pulls" = 0', loop)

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
        for job in self.JOBS.values():
            self.assertIn(job, shell)
        self.assertIn('test "$is_draft" = true', shell)
        # A release that a resumed cut finds already published is not republished or failed.
        self.assertLess(shell.index('test "$state" = false'), shell.index("gh run watch"))
        self.assertIn('gh release edit "$TAG" --draft=false --prerelease', shell)
        self.assertIn('gh release edit "$TAG" --draft=false --latest', shell)

    JOBS = {"source": "Signed source release", "linux": "Dormant binary package / Linux",
            "windows": "Dormant binary package / Windows", "upload": "Publish enabled binary packages"}

    def run_publish_job_check(self, **conclusions):
        """Run the publish job's per-job conclusion loop against stubbed job conclusions."""
        shell = job_blocks(self.workflow)["publish"].split("        run: |\n", 1)[1]
        start = shell.index("for job in ")
        loop = shell[start:shell.index("\n          done\n", start) + len("\n          done\n")]
        stub = "".join(f'    *"{name}"*) printf \'%s\\n\' "${key.upper()}_CONCLUSION" ;;\n'
                       for key, name in self.JOBS.items())
        script = textwrap.dedent("""\
            set -euo pipefail
            gh() {
              case "$*" in
            """) + stub + textwrap.dedent("""\
                *) echo "unexpected gh call: $*" >&2; exit 2 ;;
              esac
            }
            GITHUB_REPOSITORY=owner/repo
            run_id=1
            """) + textwrap.dedent(loop) + "echo ALLOWED\n"
        env = {"PATH": os.environ["PATH"], "GITHUB_STEP_SUMMARY": os.devnull}
        env.update({f"{key.upper()}_CONCLUSION": value for key, value in conclusions.items()})
        return subprocess.run([BASH, "-c", script], env=env, capture_output=True, text=True, encoding="utf-8")

    def test_publish_requires_source_both_binary_packages_and_upload_to_succeed(self):
        publish = job_blocks(self.workflow)["publish"]
        everything = dict(source="success", linux="success", windows="success", upload="success")
        result = self.run_publish_job_check(**everything)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("ALLOWED", result.stdout)
        # No other conclusion for any one job publishes: skipped (the old variable-off path),
        # failure, cancelled and missing all keep the draft.
        for job in everything:
            for bad in ("skipped", "failure", "cancelled", "neutral", ""):
                with self.subTest(job=job, conclusion=bad):
                    result = self.run_publish_job_check(**{**everything, job: bad})
                    self.assertNotEqual(result.returncode, 0)
                    self.assertNotIn("ALLOWED", result.stdout)
                    self.assertIn("the release stays a draft", result.stderr)
        # The old source-only shape: binary jobs skipped together.
        result = self.run_publish_job_check(source="success", linux="skipped", windows="skipped", upload="skipped")
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn("ENABLE_BINARY_RELEASES", publish)

    def test_ci_registrations(self):
        source = (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8")
        self.assertIn('"tools/release/test_release_cut.py"', source.split("PYTHON_MODULES", 1)[0])
        self.assertIn('"tools/release/release_cut.py"', source.split("PYTHON_MODULES", 1)[1].split("AUTHORING_", 1)[0])
        self.assertIn('"tools/release/release_cut.py"', source.split("CI_ENTRYPOINTS =", 1)[1])



class WeeklyAutomatedReleaseTests(unittest.TestCase):
    def test_weekly_rc_promotes_devel_and_cuts_main_rc_with_open_issues(self):
        open_milestone = [{
            "title": "v0.3.4 — Distant-world verification and hardening",
            "state": "open",
            "open_issues": 14,
            "closed_issues": 260,
        }]
        devel_gates = {
            "commit": HEAD,
            "results": {
                "release-gates": "pass",
                "windows-self-hosted": "pass",
                "windows-hosted": "pass",
            },
        }
        # Without weekly_rc, open issues refuse promotion (red-before control).
        regular = cut.decide(
            "0.3.4-dev", "devel", HEAD, open_milestone, devel_gates, {},
            main_version_text="0.3.3", branches=[], open_prs=[], devel_in_main=False,
        )
        self.assertEqual(regular.action, "NOOP")
        self.assertIn("14 open issues", regular.reason)

        # With weekly_rc=True, devel promotes to main as 0.3.4-rc.1.
        weekly_promote = cut.decide(
            "0.3.4-dev", "devel", HEAD, open_milestone, devel_gates, {},
            main_version_text="0.3.3", branches=[], open_prs=[], devel_in_main=False,
            weekly_rc=True,
        )
        self.assertEqual(weekly_promote.action, "PROMOTE")
        self.assertEqual(weekly_promote.version, "0.3.4-rc.1")
        self.assertEqual(weekly_promote.branch, "release/v0.3.4-rc.1")

        # Noop when devel has no new commits since last weekly promotion.
        weekly_noop = cut.decide(
            "0.3.4-dev", "devel", HEAD, open_milestone, devel_gates, {},
            main_version_text="0.3.4-rc.1", branches=[], open_prs=[], devel_in_main=True,
            weekly_rc=True,
        )
        self.assertEqual(weekly_noop.action, "NOOP")

        # On main with 0.3.4-rc.1, weekly_rc=True cuts v0.3.4-rc.1 when required gates pass.
        main_gates = {
            "commit": HEAD,
            "results": {
                "main-checks": "pass",
                "release-gates": "pass",
                "native-evidence": "pass",
                "windows-hosted": "pass",
            },
        }
        weekly_cut = cut.decide(
            "0.3.4-rc.1", "main", HEAD, open_milestone, main_gates, {},
            weekly_rc=True,
        )
        self.assertEqual(weekly_cut.action, "CUT-RC")
        self.assertEqual(weekly_cut.tag, "v0.3.4-rc.1")

        # Finalization STILL strictly requires open_issues == 0 even when weekly_rc=True.
        weekly_finalize = cut.decide(
            "0.3.4-rc.1", "main", HEAD, open_milestone, main_gates, {"v0.3.4-rc.1": HEAD},
            branches=[], open_prs=[], devel_in_main=True,
            releases=[{"tagName": "v0.3.4-rc.1", "isDraft": False}],
            devel_version_text="0.3.4-dev",
            weekly_rc=True,
        )
        self.assertEqual(weekly_finalize.action, "NOOP")
        self.assertIn("14 open issues", weekly_finalize.reason)

        weekly_final_cut = cut.decide(
            "0.3.4", "main", HEAD, open_milestone, main_gates, {},
            weekly_rc=True,
        )
        self.assertEqual(weekly_final_cut.action, "NOOP")
        self.assertIn("14 open issues", weekly_final_cut.reason)

    def test_release_cut_workflow_wires_weekly_tuesday_schedule(self):
        wf = (ROOT / ".github/workflows/release-cut.yml").read_text(encoding="utf-8")
        self.assertIn('cron: "0 17 * * 2"', wf)
        self.assertIn('cron: "0 19 * * 2"', wf)
        self.assertIn("weekly_rc:", wf)
        self.assertIn("--weekly-rc", wf)


if __name__ == "__main__":
    unittest.main()
