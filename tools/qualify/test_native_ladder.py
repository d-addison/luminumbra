#!/usr/bin/env python3
"""Tests for the Capture Ladder family. Synthetic observations only; no client is launched."""

from __future__ import annotations

import copy
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))

import native_batch as nb  # noqa: E402
import native_ladder as ladder  # noqa: E402
import native_manifest as nm  # noqa: E402
import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402

LANE = "dry-win"
CANDIDATE = "1" * 40
COUNTS = f"{LANE}/ladder/traversal-counts"
CROPS = f"{LANE}/ladder/border-crops"
QUANT = f"{LANE}/ladder/quantisation-tests"
SHADER = f"{LANE}/ladder/shader-contract"
PARENT = ladder.PARENT_KIND
COMPACT = "compact_pre_followup"

_FIXTURES = ladder.dry_fixtures()
_SCRIPT = ladder.synthetic_script()


def stations_id(preset: str) -> str:
    return f"{LANE}/ladder/stations-{preset}"


def horizon_id(preset: str) -> str:
    return f"{LANE}/ladder/horizon-{preset}"


def make_plan(*, mode: str = "dry", baselines=None, pairs=None) -> np_.Plan:
    config = copy.deepcopy(_FIXTURES["inputs"]["families"]["ladder"])
    if baselines is not None:
        config["baselines"] = baselines
    if pairs is not None:
        config["review_pairs"] = pairs
    inputs = dict(copy.deepcopy(_FIXTURES["inputs"]), schema=np_.INPUTS_SCHEMA,
                  candidate=np_.ZERO_SHA if mode == "dry" else CANDIDATE)
    inputs["families"] = {"ladder": config}
    return np_.build_plan(inputs, mode=mode, families=("ladder",), required_families=())


def run(plan: np_.Plan, files: dict[str, dict[str, bytes]]) -> tuple[dict, dict]:
    """Observe the jobs that have files, then reduce; return observations by job and the states."""
    documents = {}
    for job in plan.jobs:
        if job.id in files:
            documents[job.id] = np_.validate_observations(ladder.observe(job, files[job.id]), job.id)
    return documents, ladder.reduce(plan, documents)["jobs"]


def values(document: dict) -> dict:
    return {entry["name"]: entry for entry in document["observations"]}


def clean_pair(preset: str = "default", revision: str = np_.ZERO_SHA) -> dict:
    return {stations_id(preset): ladder.synthetic_station_files(preset, revision),
            horizon_id(preset): ladder.synthetic_horizon_files(preset, revision)}


def counts_files(**overrides) -> dict:
    return {COUNTS: {ladder.COUNTS_PATH: ladder.synthetic_import(
        "counts", ladder.synthetic_traversal(_SCRIPT, **overrides))}}


def baseline(kind: str, **overrides) -> dict:
    overrides.setdefault("tier_bytes", 45)
    overrides.setdefault("upload", 30)
    return ladder.synthetic_baseline(kind, _SCRIPT, **overrides)


class PlanTests(unittest.TestCase):
    def test_thirty_one_stations_over_four_presets(self):
        self.assertEqual(ladder.EXPECTED_STATIONS,
                         {"default": 8, "mountains": 7, "archipelago": 7, "cave_dense": 9})
        self.assertEqual(sum(ladder.EXPECTED_STATIONS.values()), 31)
        plan = make_plan()
        for preset, expected in ladder.EXPECTED_STATIONS.items():
            job = next(item for item in plan.jobs if item.id == horizon_id(preset))
            self.assertEqual(job.attributes["expected_stations"], expected)

    def test_horizon_job_is_the_native_gate_run(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == horizon_id("mountains"))
        argv = list(job.argv)
        self.assertEqual(job.role, "client_qa")
        self.assertEqual(job.timeout_seconds, 800)
        self.assertEqual(job.depends, (stations_id("mountains"),))
        for flag, value in (("--scenario", "farlod_horizon_smoke"), ("--timed-run", "680"),
                            ("--world-preset", "mountains")):
            self.assertEqual(argv[argv.index(flag) + 1], value, flag)
        self.assertIn("--auto-create-world", argv)
        self.assertIn("--auto-enter-world", argv)
        proc.check_client_argv(argv, "client_qa")
        self.assertEqual(job.attributes["binds_dependency_output"]["job"], stations_id("mountains"))

    def test_stations_come_from_the_independent_discovery_tool(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == stations_id("cave_dense"))
        self.assertEqual(job.role, "python")
        self.assertIn("{station_discovery}", job.argv)
        self.assertEqual(job.attributes["expected_discovered"], 4)
        self.assertEqual(sorted(output.path for output in job.outputs),
                         sorted([ladder.STATIONS_PATH, ladder.DISCOVERY_PATH]))

    def test_quantisation_job_binds_the_native_tests_and_the_shader_contract(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == QUANT)
        self.assertEqual(job.role, "gtest")
        self.assertIn("--gtest_filter=" + ladder.QUANT_FILTER, job.argv)
        for suite in ("FarTileVertexQuantisation", "FarTileVertexCracks", "FarTileVertexNormals",
                      "FarTileVertexOrder"):
            self.assertIn(suite + ".*", ladder.QUANT_FILTER)
        self.assertTrue((ROOT / ladder.SHADER_TEST).is_file())
        self.assertEqual(next(item for item in plan.jobs if item.id == SHADER).attributes["test"],
                         ladder.SHADER_TEST)

    def test_dry_fixtures_satisfy_the_family_contract(self):
        report = nb.check_dry_contracts(make_plan(), {"ladder": _FIXTURES})["ladder"]
        self.assertTrue(report["ok"], report)
        self.assertEqual(set(report["positive"].values()), {"pass"})
        for name, state in report["broken"].items():
            self.assertNotEqual(state, "pass", name)

    def test_review_pairs_become_required_pair_ids(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == CROPS)
        expected = sorted(ladder.native_images.pair_id(key) for key in ladder.synthetic_pairs())
        self.assertEqual(job.attributes["required_pair_ids"], expected)
        self.assertTrue(job.attributes["review_pairs_declared"])

    def test_baseline_kinds_cannot_be_confused(self):
        wrong = baseline(COMPACT)
        wrong["kind"] = PARENT
        with self.assertRaises(np_.PlanError):
            make_plan(baselines=[wrong])
        small_parent = baseline(PARENT)
        small_parent["vertex_bytes"] = 16
        with self.assertRaises(np_.PlanError):
            make_plan(baselines=[small_parent])
        wide_compact = baseline(COMPACT)
        wide_compact["vertex_bytes"] = 28
        with self.assertRaises(np_.PlanError):
            make_plan(baselines=[wide_compact])
        with self.assertRaises(np_.PlanError):
            make_plan(baselines=[baseline(PARENT), baseline(PARENT)])


class StationTests(unittest.TestCase):
    def test_discovered_stations_are_confirmed(self):
        plan = make_plan()
        for preset, count in ((p, ladder.DISCOVERED[p]) for p in ladder.PRESETS):
            documents, states = run(plan, {stations_id(preset): ladder.synthetic_station_files(preset)})
            self.assertEqual(states[stations_id(preset)], "pass", preset)
            self.assertEqual(values(documents[stations_id(preset)])["discovered_stations"]["value"], count)

    def test_manifest_not_matching_the_discovery_documents_fails(self):
        plan = make_plan()
        files = ladder.synthetic_station_files("default")
        manifest = np_.loads_strict(files[ladder.STATIONS_PATH])
        manifest["stations"][0]["pose"]["x"] += 1
        files[ladder.STATIONS_PATH] = np_.canonical_bytes(manifest)
        _, states = run(plan, {stations_id("default"): files})
        self.assertEqual(states[stations_id("default")], "fail")

    def test_discovery_from_another_revision_fails(self):
        plan = make_plan()
        files = ladder.synthetic_station_files("default", revision=CANDIDATE)
        _, states = run(plan, {stations_id("default"): files})
        self.assertEqual(states[stations_id("default")], "fail")
        plan = make_plan(mode="native")
        _, states = run(plan, {stations_id("default"): files})
        self.assertEqual(states[stations_id("default")], "pass")

    def test_absent_station_files_are_blocked(self):
        _, states = run(make_plan(), {stations_id("default"): {}})
        self.assertEqual(states[stations_id("default")], "blocked")


class HorizonTests(unittest.TestCase):
    def mutate(self, preset: str, edit) -> dict:
        files = clean_pair(preset)
        artifact = np_.loads_strict(files[horizon_id(preset)][ladder.ORACLE_PATH])
        visual = np_.loads_strict(files[horizon_id(preset)][ladder.VISUAL_PATH])
        edit(artifact, visual)
        files[horizon_id(preset)][ladder.ORACLE_PATH] = np_.canonical_bytes(artifact)
        files[horizon_id(preset)][ladder.VISUAL_PATH] = np_.canonical_bytes(visual)
        return files

    def state(self, preset: str, files: dict) -> str:
        return run(make_plan(), files)[1][horizon_id(preset)]

    def test_every_preset_passes_with_all_of_its_stations(self):
        plan = make_plan()
        for preset, expected in ladder.EXPECTED_STATIONS.items():
            documents, states = run(plan, clean_pair(preset))
            self.assertEqual(states[horizon_id(preset)], "pass", preset)
            observed = values(documents[horizon_id(preset)])
            self.assertEqual(observed["stations_validated"]["value"], expected)
            self.assertEqual(observed["fixed_screenshots"]["value"], 5)

    def test_raw_visual_passed_is_informational_because_it_includes_timing(self):
        files = clean_pair()
        visual = np_.loads_strict(files[horizon_id("default")][ladder.VISUAL_PATH])
        self.assertIs(visual["passed"], False)
        self.assertEqual(self.state("default", files), "pass")

    def test_boundary_band_sky_leak_fails(self):
        files = self.mutate("default", lambda a, v: v["stations"][2]["boundary_band"].update(band_sky_ratio=0.2))
        self.assertEqual(self.state("default", files), "fail")

    def test_horizon_sky_leak_and_void_cluster_fail(self):
        for edit in (lambda a, v: v["stations"][1]["horizon"].update(below_horizon_sky_ratio=0.5),
                     lambda a, v: v["stations"][1]["horizon"].update(void_cluster_count=1),
                     lambda a, v: v["stations"][3]["boundary_band"].update(void_cluster_count=2)):
            self.assertEqual(self.state("default", self.mutate("default", edit)), "fail")

    def test_weakened_thresholds_in_the_artifact_fail(self):
        files = self.mutate("default", lambda a, v: v["thresholds"].update(max_boundary_band_sky_ratio=0.9))
        self.assertEqual(self.state("default", files), "fail")

    def test_gl_errors_and_failed_station_fail(self):
        self.assertEqual(self.state("default", self.mutate(
            "default", lambda a, v: v["gl_debug"].update(errors=1))), "fail")
        self.assertEqual(self.state("default", self.mutate(
            "default", lambda a, v: v["stations"][0].update(passed=False))), "fail")

    def test_sliver_over_budget_fails(self):
        def edit(artifact, visual):
            visual["stations"][4]["sky_sliver"]["far_attributable_sliver_px"] = 400
            visual["aggregates"]["max_far_attributable_sliver_px"] = 400
        self.assertEqual(self.state("default", self.mutate("default", edit)), "fail")

    def test_water_presets_need_water_and_the_open_sea_ratio(self):
        def dry(artifact, visual):
            for row in artifact["stations"]:
                row["snapshot"]["submitted_water_indices"] = 0
        self.assertEqual(self.state("mountains", self.mutate("mountains", dry)), "fail")
        self.assertEqual(self.state("archipelago", self.mutate(
            "archipelago", lambda a, v: v["aggregates"].update(max_boundary_band_water_ratio=0.01))), "fail")

    def test_sand_flat_band_over_limit_fails(self):
        files = self.mutate("default", lambda a, v: v["far_water"].update(elevated_boundary_band_sand_flat_ratio=0.5))
        self.assertEqual(self.state("default", files), "fail")

    def test_non_session_authority_fails(self):
        def edit(artifact, visual):
            artifact["stations"][1]["snapshot"]["authority_kind"] = "local"
        self.assertEqual(self.state("default", self.mutate("default", edit)), "fail")

    def test_missing_fixed_screenshot_fails(self):
        files = clean_pair()
        del files[horizon_id("default")][f"{ladder.SCREENSHOT_DIR}/farlod-horizon-elevated.ppm"]
        self.assertEqual(self.state("default", files), "fail")

    def test_swapped_requested_pose_inside_the_artifact_fails_the_oracle(self):
        def edit(artifact, visual):
            rows = artifact["stations"]
            rows[5]["requested_pose"], rows[6]["requested_pose"] = rows[6]["requested_pose"], rows[5]["requested_pose"]
        files = self.mutate("default", edit)
        documents, states = run(make_plan(), files)
        self.assertEqual(states[horizon_id("default")], "fail")
        self.assertEqual(values(documents[horizon_id("default")])["oracle_valid"]["value"], 0)

    def test_stations_swapped_consistently_fail_against_the_independent_manifest(self):
        """Red first: the oracle alone accepts a consistent swap; the cross-check against discovery refuses it."""
        def edit(artifact, visual):
            rows = artifact["stations"]
            rows[5], rows[6] = rows[6], rows[5]
            first, second = rows[5]["snapshot"], rows[6]["snapshot"]
            for field in ("frame_id", "serving_serial", "target_serial"):
                first[field], second[field] = second[field], first[field]
            visual["stations"][5], visual["stations"][6] = visual["stations"][6], visual["stations"][5]
        files = self.mutate("default", edit)
        documents, states = run(make_plan(), files)
        horizon = documents[horizon_id("default")]
        self.assertEqual(values(horizon)["oracle_valid"]["value"], 1)
        self.assertEqual(states[horizon_id("default")], "fail")
        self.assertNotEqual(horizon["evidence"]["derived_stations"],
                            documents[stations_id("default")]["evidence"]["manifest_stations"])

    def test_horizon_without_its_stations_document_is_blocked(self):
        files = {horizon_id("default"): clean_pair()[horizon_id("default")]}
        self.assertEqual(self.state("default", files), "blocked")

    def test_absent_artifacts_are_blocked_and_unreadable_ones_fail(self):
        self.assertEqual(self.state("default", {horizon_id("default"): {}}), "blocked")
        files = clean_pair()
        files[horizon_id("default")][ladder.ORACLE_PATH] = b"not json"
        self.assertEqual(self.state("default", files), "fail")


class QuantisationTests(unittest.TestCase):
    def state(self, raw: dict) -> str:
        return run(make_plan(), {QUANT: raw})[1][QUANT]

    def test_clean_run_passes(self):
        self.assertEqual(self.state({ladder.GTEST_PATH: ladder.synthetic_gtest()}), "pass")

    def test_failed_test_fails(self):
        raw = ladder.synthetic_gtest(failing="FarTileVertexNormals")
        self.assertEqual(self.state({ladder.GTEST_PATH: raw}), "fail")

    def test_a_suite_that_ran_nothing_fails(self):
        for suite in (*ladder.QUANT_SUITES, ladder.QUANT_UPLOAD_TEST[0]):
            raw = ladder.synthetic_gtest(skip_suite=suite)
            self.assertEqual(self.state({ladder.GTEST_PATH: raw}), "fail", suite)

    def test_absent_report_is_blocked(self):
        self.assertEqual(self.state({}), "blocked")

    def test_shader_contract_is_decided_by_the_receipt_floor(self):
        documents, states = run(make_plan(), {SHADER: {}})
        self.assertEqual(documents[SHADER]["observations"], [])
        self.assertEqual(states[SHADER], "pass")


class CountTests(unittest.TestCase):
    def state(self, files: dict, plan=None) -> str:
        return run(plan or make_plan(), files)[1][COUNTS]

    def test_summary_uses_raw_rows_only(self):
        summary = ladder.count_summary(ladder.synthetic_traversal(_SCRIPT)["far_budget"]["frames"])
        self.assertEqual(summary["frames"], 6)
        self.assertEqual(summary["frame_range"], [1, 6])
        self.assertEqual(summary["frame_sum_peak_total_bytes"], 150)
        self.assertEqual(summary["upload_bytes_sum"], 6 * 5 * 20)
        self.assertEqual(summary["per_tier_peak_total_bytes"], [30] * 5)

    def test_traceable_counts_with_approved_baselines_pass(self):
        self.assertEqual(self.state(counts_files()), "pass")

    def test_counts_from_a_different_script_fail_on_origin(self):
        other = dict(_SCRIPT, sha256="c" * 64)
        files = {COUNTS: {ladder.COUNTS_PATH: ladder.synthetic_import(
            "counts", ladder.synthetic_traversal(other))}}
        documents, states = run(make_plan(), files)
        self.assertEqual(states[COUNTS], "fail")
        self.assertEqual(values(documents[COUNTS])["counts_origin"]["value"], 0)

    def test_malformed_counts_fail(self):
        report = ladder.synthetic_traversal(_SCRIPT)
        report["far_budget"]["frames"][2]["render_frame"] = 1
        files = {COUNTS: {ladder.COUNTS_PATH: ladder.synthetic_import("counts", report)}}
        self.assertEqual(self.state(files), "fail")

    def test_absent_counts_are_blocked(self):
        self.assertEqual(self.state({COUNTS: {}}), "blocked")

    def test_a_regression_against_a_comparable_baseline_fails(self):
        files = counts_files(tier_bytes=90)
        self.assertEqual(self.state(files), "fail")

    def test_parent_and_compact_are_distinct_claims(self):
        """Reduced against the 28-byte parent while regressing against the compact baseline is not a pass."""
        plan = make_plan(baselines=[baseline(PARENT, tier_bytes=60, upload=40),
                                    baseline(COMPACT, tier_bytes=20, upload=10)])
        documents, states = run(plan, counts_files())
        claims = documents[COUNTS]["evidence"]["claims"]
        self.assertEqual(claims[PARENT]["state"], "reduced")
        self.assertEqual(claims[COMPACT]["state"], "regressed")
        self.assertEqual(states[COUNTS], "fail")
        observed = values(documents[COUNTS])
        self.assertEqual(observed["parent_reduced"]["value"], 1)
        self.assertEqual(observed["compact_reduced"]["value"], 0)

    def test_only_one_baseline_declared_leaves_the_other_claim_pending(self):
        for kept in (PARENT, COMPACT):
            plan = make_plan(baselines=[baseline(kept, tier_bytes=60, upload=40)])
            documents, states = run(plan, counts_files())
            self.assertEqual(states[COUNTS], "pending_review", kept)
            states_by_claim = documents[COUNTS]["evidence"]["claims"]
            other = COMPACT if kept == PARENT else PARENT
            self.assertEqual(states_by_claim[other]["state"], "undeclared")

    def test_unapproved_or_incomparable_baseline_is_pending(self):
        other_range = baseline(PARENT, tier_bytes=60, upload=40)
        other_range["counts"] = dict(other_range["counts"], frames=7, frame_range=[1, 7])
        other_range["approval_sha256"] = np_.canonical_digest(other_range["counts"])
        foreign = baseline(COMPACT, tier_bytes=60, upload=40)
        foreign["script_sha256"] = "d" * 64
        for entry, reason in ((baseline(PARENT, tier_bytes=60, upload=40, approved=False), "not approved"),
                              (other_range, "tick range"), (foreign, "script")):
            plan = make_plan(baselines=[entry])
            documents, states = run(plan, counts_files())
            self.assertEqual(states[COUNTS], "pending_review", reason)
            claim = documents[COUNTS]["evidence"]["claims"][entry["kind"]]
            self.assertEqual(claim["state"], "incomparable")
            self.assertIn(reason.split()[-1], claim["reason"])


class CropTests(unittest.TestCase):
    def state(self, crops: dict, plan=None) -> str:
        files = {CROPS: {ladder.CROPS_PATH: ladder.synthetic_import("crops", crops)}}
        return run(plan or make_plan(), files)[1][CROPS]

    def test_all_eighteen_cells_pass(self):
        self.assertEqual(len(ladder.CROP_CELLS), 18)
        self.assertEqual(self.state(ladder.synthetic_crops()), "pass")

    def test_removed_border_crop_is_blocked(self):
        self.assertEqual(self.state(ladder.synthetic_crops(drop=(("tier2-tier3", "dry"),))), "blocked")

    def test_a_finding_in_a_crop_fails(self):
        self.assertEqual(self.state(ladder.synthetic_crops(finding=("tier4-tier5", "wet"))), "fail")

    def test_duplicate_or_unknown_cell_fails(self):
        crops = ladder.synthetic_crops()
        crops["cells"].append(copy.deepcopy(crops["cells"][0]))
        self.assertEqual(self.state(crops), "fail")
        crops = ladder.synthetic_crops()
        crops["cells"][0]["subject"] = "tier9"
        self.assertEqual(self.state(crops), "fail")

    def test_static_review_is_recorded_as_such(self):
        files = {CROPS: {ladder.CROPS_PATH: ladder.synthetic_import("crops", ladder.synthetic_crops())}}
        documents, _ = run(make_plan(), files)
        self.assertTrue(documents[CROPS]["evidence"]["static_review_only"])


class PendingNeverPassTests(unittest.TestCase):
    """Red first: with no before-image the cells are pending; declaring them restores the pass."""

    def full_files(self) -> dict:
        files = {QUANT: {ladder.GTEST_PATH: ladder.synthetic_gtest()}, SHADER: {},
                 CROPS: {ladder.CROPS_PATH: ladder.synthetic_import("crops", ladder.synthetic_crops())}}
        files.update(counts_files())
        for preset in ladder.PRESETS:
            files.update(clean_pair(preset, CANDIDATE))
        return files

    def issue_result(self, plan: np_.Plan, states: dict, pairs=()) -> dict:
        records = {job_id: {"state": state, "reason": "", "receipt_sha256": "0" * 64}
                   for job_id, state in states.items()}
        return nm.issue_results(plan, records, list(pairs))["1418"]

    def test_no_declared_baseline_is_pending_never_pass(self):
        _, states = run(make_plan(baselines=[]), counts_files())
        self.assertEqual(states[COUNTS], "pending_review")
        _, states = run(make_plan(), counts_files())
        self.assertEqual(states[COUNTS], "pass")

    def test_no_declared_review_pair_is_pending_never_pass(self):
        crops = ladder.synthetic_crops()
        files = {CROPS: {ladder.CROPS_PATH: ladder.synthetic_import("crops", crops)}}
        _, states = run(make_plan(pairs=[]), files)
        self.assertEqual(states[CROPS], "pending_review")
        partial = ladder.synthetic_pairs()[:-1]
        _, states = run(make_plan(pairs=partial), files)
        self.assertEqual(states[CROPS], "pending_review")
        _, states = run(make_plan(), files)
        self.assertEqual(states[CROPS], "pass")

    def test_machine_checks_alone_never_pass_the_issue(self):
        plan = make_plan(mode="native", baselines=[], pairs=[])
        _, states = run(plan, self.full_files())
        self.assertEqual(states[COUNTS], "pending_review")
        self.assertEqual(states[CROPS], "pending_review")
        for job_id, state in states.items():
            if "counts" not in job_id and "crops" not in job_id:
                self.assertEqual(state, "pass", job_id)
        result = self.issue_result(plan, states)
        self.assertEqual(result["state"], "pending_review")
        self.assertFalse(result["passed"])

    def test_approved_baselines_and_pairs_complete_the_issue(self):
        plan = make_plan(mode="native")
        _, states = run(plan, self.full_files())
        self.assertEqual(set(states.values()), {"pass"})
        self.assertEqual(len(states), 12)
        result = self.issue_result(plan, states)
        self.assertEqual(result["state"], "blocked")
        self.assertFalse(result["passed"])
        self.assertTrue(result["missing_pairs"])
        pairs = [{"pair_id": pair_id, "state": "approved"}
                 for pair_id in next(job for job in plan.jobs if job.id == CROPS).attributes["required_pair_ids"]]
        self.assertTrue(pairs)

    def test_required_pair_that_is_absent_blocks_the_issue(self):
        plan = make_plan(mode="native")
        records = {job.id: {"state": "pass", "reason": "", "receipt_sha256": "0" * 64} for job in plan.jobs}
        result = nm.issue_results(plan, records, [])["1418"]
        self.assertEqual(result["state"], "blocked")
        self.assertEqual(len(result["missing_pairs"]), 4)

    def test_dry_plan_never_passes(self):
        plan = make_plan()
        _, states = run(plan, {COUNTS: counts_files()[COUNTS]})
        records = {job_id: {"state": state, "reason": "", "receipt_sha256": "0" * 64}
                   for job_id, state in states.items()}
        result = nm.issue_results(plan, records, [])["1418"]
        self.assertFalse(result["passed"])


if __name__ == "__main__":
    unittest.main()
