#!/usr/bin/env python3
"""Deterministic contract tests for the 1.0 milestone gate, RC cadence, release notes, and patch dry-run planner."""

from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

# Resolve sibling tooling from this trusted script directory even under python -I.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import v1_milestone_gate as gate
from test_cross_platform_determinism import make_bundles


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = Path(__file__).with_name("v1_milestone_gate.py")
SAMPLE_SHA = "a" * 40
OTHER_SHA = "b" * 40


def make_clean_milestones(*, suffixed: bool = False) -> dict:
    milestones = []
    for index, name in enumerate(gate.REQUIRED_MILESTONES):
        title = f"{name} — Scope {index}" if suffixed else name
        milestones.append({
            "title": title,
            "state": "closed",
            "open_issues": 0,
            "closed_issues": 10 + index,
        })
    return {"schema_version": 1, "milestones": milestones}


def make_valid_waiver(*, milestone: str | None = None, approved_at: str = "2026-12-21T16:00:00Z") -> dict:
    waiver = {
        "owner_approval": "@owner-handle",
        "rationale": "Scope consolidated into a successor milestone after owner review.",
        "approved_at": approved_at,
    }
    if milestone is not None:
        waiver["milestone"] = milestone
    return waiver


def make_green_gate_receipts(*, commit: str | None = SAMPLE_SHA) -> list[dict]:
    receipts = []
    for index, gate_id in enumerate(gate.REQUIRED_RC_GATES):
        entry = {
            "id": gate_id,
            "status": "passed",
            "evidence": f"{SAMPLE_SHA} https://github.com/d-addison/luminumbra/actions/runs/{1000 + index}",
        }
        if gate_id == "cross-platform-determinism":
            entry["evidence"] = make_bundles(commit or SAMPLE_SHA)
        if commit is not None:
            entry["commit"] = commit
        receipts.append(entry)
    return receipts


def make_clean_rc_spec(
    *,
    target_version: str = "1.0.0-rc.1",
    previous_tags: list[str] | None = None,
    blockers: list[dict] | None = None,
    gate_receipts: list[dict] | None = None,
    commit: str | None = SAMPLE_SHA,
) -> dict:
    spec = {
        "schema_version": 1,
        "target_version": target_version,
        "previous_tags": [] if previous_tags is None else previous_tags,
        "blockers": [] if blockers is None else blockers,
        "gate_receipts": make_green_gate_receipts(commit=commit) if gate_receipts is None else gate_receipts,
    }
    if commit is not None:
        spec["commit"] = commit
    return spec


def make_changes_spec(*, changes: list[dict] | None = None, compatibility: dict | None = None) -> dict:
    default_changes = [
        {
            "id": "entry_c",
            "milestone": "v0.9.0",
            "category": "Features",
            "summary": "Add bounded field-to-render effect extension hooks.",
            "verified": True,
        },
        {
            "id": "entry_a",
            "milestone": "v0.3.3",
            "category": "Fixes",
            "summary": "Preserve edited terrain authority across streaming eviction.",
            "verified": True,
        },
        {
            "id": "entry_b",
            "milestone": "Body controller A",
            "category": "Features",
            "summary": "Deliver deterministic biped intent core and prediction.",
            "verified": True,
        },
        {
            "id": "entry_d",
            "milestone": "v0.5.0",
            "category": "Breaking",
            "summary": "Require explicit device-independent audio graph validation.",
            "verified": True,
        },
        {
            "id": "CHG-UNVERIFIED",
            "milestone": "v0.8.0",
            "category": "Performance",
            "summary": "Unverified draft entry that must not appear in release notes.",
            "verified": False,
        },
    ]
    default_compat = {
        "world_format": "LMR1 v2 / indexed metadata v3",
        "save_migration": "No automatic migration from obsolete pre-v0.3 formats",
        "network_protocol": "Hello v4 and authority rules revision 25",
    }
    return {
        "schema_version": 1,
        "version": "1.0.0",
        "release_date": "2026-12-21",
        "compatibility": default_compat if compatibility is None else compatibility,
        "changes": default_changes if changes is None else changes,
    }


def run_cli(argv: list[str]) -> tuple[int, str, str]:
    stdout = io.StringIO()
    stderr = io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        code = gate.main(argv)
    return code, stdout.getvalue(), stderr.getvalue()


class MilestoneGateTests(unittest.TestCase):
    def test_required_milestones_cover_every_prerequisite_through_v090_and_body_controllers(self):
        expected = (
            "v0.3.3",
            "v0.3.4",
            "v0.3.5",
            "v0.4.0",
            "v0.4.5",
            "v0.5.0",
            "v0.6.0",
            "v0.7.0",
            "v0.8.0",
            "v0.9.0",
            "Body controller A",
            "Body controller B",
        )
        self.assertEqual(gate.REQUIRED_MILESTONES, expected)

    def test_passes_when_every_required_milestone_is_closed_with_zero_open_issues(self):
        for suffixed in (False, True):
            with self.subTest(suffixed=suffixed):
                snapshot = make_clean_milestones(suffixed=suffixed)
                result = gate.validate_milestones(snapshot)
                self.assertTrue(result["passed"])
                self.assertEqual(result["required_count"], len(gate.REQUIRED_MILESTONES))
                self.assertEqual(result["closed_count"], len(gate.REQUIRED_MILESTONES))
                self.assertEqual(result["waived_count"], 0)
                self.assertEqual(
                    [item["name"] for item in result["milestones"]],
                    list(gate.REQUIRED_MILESTONES),
                )

    def test_accepts_bare_milestone_list_snapshot(self):
        milestones = make_clean_milestones()["milestones"]
        result = gate.validate_milestones(milestones)
        self.assertTrue(result["passed"])
        self.assertEqual(result["closed_count"], len(gate.REQUIRED_MILESTONES))

    def test_refuses_when_any_required_milestone_is_missing(self):
        for missing in gate.REQUIRED_MILESTONES:
            with self.subTest(missing=missing):
                snapshot = make_clean_milestones()
                snapshot["milestones"] = [
                    entry for entry in snapshot["milestones"] if entry["title"] != missing
                ]
                with self.assertRaisesRegex(gate.GateError, "missing required milestone"):
                    gate.validate_milestones(snapshot)

    def test_refuses_open_milestone_without_waiver_and_passes_with_complete_waiver(self):
        snapshot = make_clean_milestones()
        for entry in snapshot["milestones"]:
            if entry["title"] == "Body controller B":
                entry["state"] = "open"
                entry["open_issues"] = 0
        with self.assertRaisesRegex(gate.GateError, "Body controller B"):
            gate.validate_milestones(snapshot)

        # Inline waiver unlocks it cleanly.
        for entry in snapshot["milestones"]:
            if entry["title"] == "Body controller B":
                entry["exception"] = make_valid_waiver(approved_at="2026-12-21")
        result = gate.validate_milestones(snapshot)
        self.assertTrue(result["passed"])
        self.assertEqual(result["closed_count"], len(gate.REQUIRED_MILESTONES) - 1)
        self.assertEqual(result["waived_count"], 1)

    def test_refuses_milestone_with_open_issues_without_waiver_and_passes_with_top_level_waiver(self):
        snapshot = make_clean_milestones()
        for entry in snapshot["milestones"]:
            if entry["title"] == "v0.4.5":
                entry["state"] = "closed"
                entry["open_issues"] = 2
        with self.assertRaisesRegex(gate.GateError, "v0.4.5"):
            gate.validate_milestones(snapshot)

        # Top-level map waiver unlocks it.
        snapshot["exceptions"] = {"v0.4.5": make_valid_waiver()}
        result = gate.validate_milestones(snapshot)
        self.assertTrue(result["passed"])
        self.assertEqual(result["waived_count"], 1)

        # Top-level list waiver also unlocks it.
        snapshot["exceptions"] = [make_valid_waiver(milestone="v0.4.5")]
        result_list = gate.validate_milestones(snapshot)
        self.assertTrue(result_list["passed"])
        self.assertEqual(result_list["waived_count"], 1)

    def test_refuses_incomplete_or_invalid_owner_waivers(self):
        bad_waivers = {
            "missing owner_approval": {"rationale": "Consolidated.", "approved_at": "2026-12-21"},
            "empty owner_approval": {"owner_approval": "   ", "rationale": "Consolidated.", "approved_at": "2026-12-21"},
            "placeholder owner_approval": {"owner_approval": "T" + "BD", "rationale": "Consolidated.", "approved_at": "2026-12-21"},
            "missing rationale": {"owner_approval": "@owner", "approved_at": "2026-12-21"},
            "empty rationale": {"owner_approval": "@owner", "rationale": "", "approved_at": "2026-12-21"},
            "placeholder rationale": {"owner_approval": "@owner", "rationale": "pending", "approved_at": "2026-12-21"},
            "missing approved_at": {"owner_approval": "@owner", "rationale": "Consolidated."},
            "invalid calendar date": {"owner_approval": "@owner", "rationale": "Consolidated.", "approved_at": "2026-02-30"},
            "non-iso approved_at": {"owner_approval": "@owner", "rationale": "Consolidated.", "approved_at": "yesterday"},
            "unknown waiver key": {
                "owner_approval": "@owner",
                "rationale": "Consolidated.",
                "approved_at": "2026-12-21",
                "extra": "nope",
            },
            "mismatched milestone key": {
                "milestone": "v0.5.0",
                "owner_approval": "@owner",
                "rationale": "Consolidated.",
                "approved_at": "2026-12-21",
            },
        }
        for label, waiver in bad_waivers.items():
            with self.subTest(label=label):
                snapshot = make_clean_milestones()
                for entry in snapshot["milestones"]:
                    if entry["title"] == "v0.7.0":
                        entry["state"] = "open"
                        entry["open_issues"] = 1
                        entry["exception"] = waiver
                with self.assertRaises(gate.GateError):
                    gate.validate_milestones(snapshot)

    def test_refuses_ambiguous_titles_duplicates_and_invalid_types(self):
        # Prefix-collision titles must NOT satisfy required milestones.
        snapshot = make_clean_milestones()
        for entry in snapshot["milestones"]:
            if entry["title"] == "v0.3.3":
                entry["title"] = "v0.3.30"
        with self.assertRaisesRegex(gate.GateError, "missing required milestone: v0.3.3"):
            gate.validate_milestones(snapshot)

        # Body controller AB must NOT satisfy Body controller A.
        snapshot = make_clean_milestones()
        for entry in snapshot["milestones"]:
            if entry["title"] == "Body controller A":
                entry["title"] = "Body controller AB"
        with self.assertRaisesRegex(gate.GateError, "missing required milestone: Body controller A"):
            gate.validate_milestones(snapshot)

        # Duplicate required milestone entry.
        snapshot = make_clean_milestones()
        snapshot["milestones"].append({"title": "v0.9.0", "state": "closed", "open_issues": 0})
        with self.assertRaisesRegex(gate.GateError, "duplicate required milestone"):
            gate.validate_milestones(snapshot)

        # Boolean open_issues must be rejected.
        snapshot = make_clean_milestones()
        snapshot["milestones"][0]["open_issues"] = False
        with self.assertRaisesRegex(gate.GateError, "open_issues"):
            gate.validate_milestones(snapshot)

        # Duplicate waiver (both inline and top-level) must be rejected.
        snapshot = make_clean_milestones()
        snapshot["milestones"][0]["state"] = "open"
        snapshot["milestones"][0]["exception"] = make_valid_waiver()
        snapshot["exceptions"] = {"v0.3.3": make_valid_waiver()}
        with self.assertRaisesRegex(gate.GateError, "duplicate waiver"):
            gate.validate_milestones(snapshot)


class RcCadenceAndBlockerTests(unittest.TestCase):
    def test_passes_on_clean_monotonic_rc_progression_to_final(self):
        cases = (
            ([], "1.0.0-rc.1", "rc"),
            (["1.0.0-rc.1"], "1.0.0-rc.2", "rc"),
            (["v1.0.0-rc.1", "v1.0.0-rc.2"], "v1.0.0-rc.3", "rc"),
            (["1.0.0-rc.1", "1.0.0-rc.2"], "1.0.0", "final"),
        )
        blockers = [
            {"id": "B-1", "severity": "P0", "state": "closed"},
            {"id": "B-2", "severity": "P1", "state": "closed"},
            {"id": "B-3", "severity": "P2", "state": "open"},
            {"id": "B-4", "severity": "P3", "state": "open"},
        ]
        for previous, target, expected_kind in cases:
            with self.subTest(previous=previous, target=target):
                result = gate.validate_rc_cadence(
                    make_clean_rc_spec(
                        target_version=target,
                        previous_tags=previous,
                        blockers=blockers,
                    )
                )
                self.assertTrue(result["passed"])
                self.assertEqual(result["cut_kind"], expected_kind)
                self.assertEqual(result["open_p0_count"], 0)
                self.assertEqual(result["open_p1_count"], 0)
                self.assertEqual(result["open_non_blocker_count"], 2)
                self.assertEqual(result["verified_gates"], list(gate.REQUIRED_RC_GATES))

    def test_refuses_rc_and_final_cuts_with_open_p0_or_p1_blockers(self):
        for target, previous in (("1.0.0-rc.1", []), ("1.0.0", ["1.0.0-rc.1"])):
            for severity in ("P0", "P1"):
                with self.subTest(target=target, severity=severity):
                    spec = make_clean_rc_spec(
                        target_version=target,
                        previous_tags=previous,
                        blockers=[{"id": "BLK-9", "severity": severity, "state": "open"}],
                    )
                    with self.assertRaisesRegex(gate.GateError, f"open {severity} blockers"):
                        gate.validate_rc_cadence(spec)

    def test_refuses_non_monotonic_or_invalid_rc_tags(self):
        bad_progressions = (
            ("start at rc.2", [], "1.0.0-rc.2"),
            ("duplicate rc.1", ["1.0.0-rc.1"], "1.0.0-rc.1"),
            ("regressing rc.2 -> rc.1", ["1.0.0-rc.1", "1.0.0-rc.2"], "1.0.0-rc.1"),
            ("gap rc.1 -> rc.3", ["1.0.0-rc.1"], "1.0.0-rc.3"),
            ("out of order history", ["1.0.0-rc.2", "1.0.0-rc.1"], "1.0.0-rc.3"),
            ("final without prior rc", [], "1.0.0"),
            ("rc after final", ["1.0.0"], "1.0.0-rc.1"),
            ("cross-core mismatch", ["0.9.0-rc.1"], "1.0.0-rc.2"),
            ("rc.0 invalid", [], "1.0.0-rc.0"),
            ("leading zero rc.01", [], "1.0.0-rc.01"),
            ("dev suffix invalid", [], "1.0.0-dev"),
        )
        for label, previous, target in bad_progressions:
            with self.subTest(label=label):
                spec = make_clean_rc_spec(target_version=target, previous_tags=previous)
                with self.assertRaises(gate.GateError):
                    gate.validate_rc_cadence(spec)

    def test_refuses_missing_non_green_or_mismatched_gate_receipts(self):
        # Missing a required gate receipt.
        spec = make_clean_rc_spec()
        spec["gate_receipts"].pop()
        with self.assertRaisesRegex(gate.GateError, "missing required gate receipt"):
            gate.validate_rc_cadence(spec)

        # Non-green status on a gate receipt.
        for bad_status in ("pending", "failed", "fail", "skipped", "waived"):
            with self.subTest(status=bad_status):
                spec = make_clean_rc_spec()
                spec["gate_receipts"][0]["status"] = bad_status
                with self.assertRaisesRegex(gate.GateError, "expected 'passed'"):
                    gate.validate_rc_cadence(spec)

        # Empty evidence on a gate receipt.
        spec = make_clean_rc_spec()
        spec["gate_receipts"][0]["evidence"] = "   "
        with self.assertRaisesRegex(gate.GateError, "non-empty evidence"):
            gate.validate_rc_cadence(spec)

        # Commit mismatch on a gate receipt.
        spec = make_clean_rc_spec(commit=SAMPLE_SHA)
        spec["gate_receipts"][0]["commit"] = OTHER_SHA
        with self.assertRaisesRegex(gate.GateError, "does not match candidate commit"):
            gate.validate_rc_cadence(spec)

        # Unknown gate ID.
        spec = make_clean_rc_spec()
        spec["gate_receipts"].append({"id": "unknown-gate", "status": "passed", "evidence": "ok"})
        with self.assertRaisesRegex(gate.GateError, "unknown gate receipts"):
            gate.validate_rc_cadence(spec)


class ReleaseNotesGeneratorTests(unittest.TestCase):
    def test_release_notes_are_byte_identical_across_repeats_and_input_permutations(self):
        first = gate.generate_release_notes(make_changes_spec())
        second = gate.generate_release_notes(make_changes_spec())
        self.assertEqual(first.encode("utf-8"), second.encode("utf-8"))

        permuted = make_changes_spec()
        permuted["changes"] = list(reversed(permuted["changes"]))
        permuted["compatibility"] = {
            "network_protocol": permuted["compatibility"]["network_protocol"],
            "world_format": permuted["compatibility"]["world_format"],
            "save_migration": permuted["compatibility"]["save_migration"],
        }
        third = gate.generate_release_notes(permuted)
        self.assertEqual(first.encode("utf-8"), third.encode("utf-8"))

        # Check structure, canonical ordering, and exclusion of unverified entries.
        self.assertIn("# Luminumbra v1.0.0\n", first)
        self.assertIn("## Compatibility summary\n", first)
        self.assertIn("- **Verified changes:** 4\n", first)
        self.assertNotIn("CHG-UNVERIFIED", first)
        self.assertLess(first.index("### Breaking"), first.index("### Features"))
        self.assertLess(first.index("### Features"), first.index("### Fixes"))
        self.assertLess(first.index("#### v0.9.0"), first.index("#### Body controller A"))
        self.assertNotIn("\r", first)

    def test_refuses_unverified_only_duplicate_ids_or_missing_compatibility(self):
        spec = make_changes_spec(
            changes=[{
                "id": "CHG-1",
                "milestone": "v0.9.0",
                "category": "Fixes",
                "summary": "Not verified yet.",
                "verified": False,
            }]
        )
        with self.assertRaisesRegex(gate.GateError, "at least one verified change"):
            gate.generate_release_notes(spec)

        dup = make_changes_spec()
        dup["changes"].append(dict(dup["changes"][0]))
        with self.assertRaisesRegex(gate.GateError, "duplicate change id"):
            gate.generate_release_notes(dup)

        no_compat = make_changes_spec()
        no_compat["compatibility"] = {}
        with self.assertRaisesRegex(gate.GateError, "compatibility"):
            gate.generate_release_notes(no_compat)

        bad_verified = make_changes_spec()
        bad_verified["changes"][0]["verified"] = "yes"
        with self.assertRaisesRegex(gate.GateError, "verified must be a boolean"):
            gate.generate_release_notes(bad_verified)

    def test_refuses_oversized_generated_notes(self):
        spec = make_changes_spec(
            changes=[{
                "id": "CHG-BIG",
                "milestone": "v0.9.0",
                "category": "Features",
                "summary": "x" * (gate.NOTES_BODY_LIMIT + 1),
                "verified": True,
            }]
        )
        with self.assertRaisesRegex(gate.GateError, str(gate.NOTES_BODY_LIMIT)):
            gate.generate_release_notes(spec)


class PatchDryRunPlannerTests(unittest.TestCase):
    def test_valid_patch_increment_produces_deterministic_non_mutating_plan(self):
        with mock.patch.object(subprocess, "run", side_effect=AssertionError("must not invoke subprocess")):
            first = gate.plan_patch_release("v1.0.0", "1.0.1")
            second = gate.plan_patch_release("v1.0.0", "1.0.1")
        self.assertEqual(first, second)
        self.assertTrue(first["dry_run"])
        self.assertFalse(first["mutates_git"])
        self.assertFalse(first["mutates_remotes"])
        self.assertEqual(first["base_tag"], "v1.0.0")
        self.assertEqual(first["base_version"], "1.0.0")
        self.assertEqual(first["next_tag"], "v1.0.1")
        self.assertEqual(first["next_version"], "1.0.1")
        self.assertEqual(first["release_branch"], "release/v1.0.1")
        self.assertEqual(first["release_gate_record"], "docs/release-gates/v1.0.1.json")
        self.assertEqual(first["release_notes_path"], "docs/release-notes-v1.0.1.md")
        self.assertEqual(first["verdicts_dir"], "docs/release-gates/verdicts/v1.0.1")
        self.assertTrue(all(step["mutates_remote"] is False for step in first["steps"]))

    def test_refuses_invalid_version_jumps_and_unclean_tags(self):
        invalid_cases = (
            ("minor jump", "v1.0.0", "1.1.0"),
            ("major jump", "v1.0.0", "2.0.0"),
            ("same version", "v1.0.0", "1.0.0"),
            ("decrement", "v1.0.1", "1.0.0"),
            ("skipped patch", "v1.0.0", "1.0.2"),
            ("missing v on base tag", "1.0.0", "1.0.1"),
            ("rc base tag", "v1.0.0-rc.1", "1.0.1"),
            ("dev base tag", "v1.0.0-dev", "1.0.1"),
            ("leading v on next version", "v1.0.0", "v1.0.1"),
            ("rc next version", "v1.0.0", "1.0.1-rc.1"),
            ("leading zero base", "v01.0.0", "1.0.1"),
            ("leading zero next", "v1.0.0", "1.0.01"),
            ("whitespace in base tag", "v1.0.0 ", "1.0.1"),
        )
        for label, base_tag, next_version in invalid_cases:
            with self.subTest(label=label, base_tag=base_tag, next_version=next_version):
                with self.assertRaises(gate.GateError):
                    gate.plan_patch_release(base_tag, next_version)


class CliAndContractTests(unittest.TestCase):
    def test_cli_modes_in_process_and_isolated_subprocess(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            milestones_path = root / "milestones.json"
            rc_path = root / "rc.json"
            changes_path = root / "changes.json"
            notes_out = root / "notes.md"
            milestones_path.write_text(json.dumps(make_clean_milestones()), encoding="utf-8")
            rc_path.write_text(json.dumps(make_clean_rc_spec()), encoding="utf-8")
            changes_path.write_text(json.dumps(make_changes_spec()), encoding="utf-8")

            code, out, err = run_cli(["--check-milestones", str(milestones_path)])
            self.assertEqual((code, err), (0, ""))
            self.assertTrue(json.loads(out)["passed"])

            code, out, err = run_cli(["--check-rc", str(rc_path)])
            self.assertEqual((code, err), (0, ""))
            self.assertTrue(json.loads(out)["passed"])

            code, out, err = run_cli(["--generate-notes", str(changes_path), "--output", str(notes_out)])
            self.assertEqual((code, out, err), (0, "", ""))
            self.assertEqual(notes_out.read_bytes(), gate.generate_release_notes(make_changes_spec()).encode("utf-8"))

            code, out, err = run_cli(["--dry-run-patch", "--base-tag", "v1.0.0", "--next-version", "1.0.1"])
            self.assertEqual((code, err), (0, ""))
            self.assertEqual(json.loads(out)["next_tag"], "v1.0.1")

            # Negative CLI refusal returns exit code 1 with diagnostic on stderr.
            code, out, err = run_cli(["--dry-run-patch", "--base-tag", "v1.0.0", "--next-version", "1.1.0"])
            self.assertEqual(code, 1)
            self.assertEqual(out, "")
            self.assertIn("FAIL:", err)

            # Verify isolated python3 -I -B invocation end-to-end.
            proc = subprocess.run(
                [sys.executable, "-I", "-B", str(SCRIPT), "--dry-run-patch", "--base-tag", "v1.0.0", "--next-version", "1.0.1"],
                capture_output=True,
                text=True,
                encoding="utf-8",
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(json.loads(proc.stdout)["release_branch"], "release/v1.0.1")

    def test_refuses_duplicate_json_keys_and_non_finite_constants_from_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            dup_path = root / "dup.json"
            dup_path.write_text('{"milestones": [], "milestones": []}', encoding="utf-8")
            code, _, err = run_cli(["--check-milestones", str(dup_path)])
            self.assertEqual(code, 1)
            self.assertIn("duplicate JSON key", err)

            nan_path = root / "nan.json"
            nan_path.write_text('{"milestones": [{"title": "v0.3.3", "state": "closed", "open_issues": NaN}]}', encoding="utf-8")
            code, _, err = run_cli(["--check-milestones", str(nan_path)])
            self.assertEqual(code, 1)
            self.assertIn("invalid JSON constant", err)

    def test_documentation_and_engine_guide_link_exist(self):
        doc_path = ROOT / "docs/v1-release-candidate-process.md"
        self.assertTrue(doc_path.is_file())
        guide = (ROOT / "docs/engine-guide.md").read_text(encoding="utf-8")
        self.assertIn("(v1-release-candidate-process.md)", guide)


if __name__ == "__main__":
    unittest.main()
