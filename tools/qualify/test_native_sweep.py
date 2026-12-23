#!/usr/bin/env python3
"""Headless checks for the sweep family: findings become portable, linked capture jobs."""

from __future__ import annotations

import copy
import dataclasses
import json
import os
import struct
import sys
import unittest
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import native_batch  # noqa: E402
import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402
import native_sweep as sw  # noqa: E402

LANE = "dry-linux"
CONTROL = f"{LANE}/sweep/atlas-424242.thin-roof-8"
CLEAN = f"{LANE}/sweep/atlas-424242.clean"
FLAT = f"{LANE}/sweep/flat_lands.seed-66"
CHILD0 = f"{CONTROL}.finding-00000"
CHILD1 = f"{CONTROL}.finding-00001"


def encode_png(width: int, height: int, raw: bytes) -> bytes:
    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def paint(png: bytes, x: int, y: int, colour: bytes) -> bytes:
    width, height, raw = sw.decode_png(png)
    edited = bytearray(raw)
    start = y * (3 * width + 1) + 1 + 3 * x
    edited[start:start + 3] = colour
    return encode_png(width, height, bytes(edited))


def value(document: dict, name: str):
    for item in document["observations"]:
        if item["name"] == name:
            return item["value"] if item["status"] == "observed" else None
    raise AssertionError(f"no observation {name}")


class Fixture:
    """The dry plan of the family and its positive fixture files."""

    def __init__(self) -> None:
        inputs, fixtures = native_batch.merged_dry_inputs(["sweep"])
        self.fixture = fixtures["sweep"]
        with np_.no_processes():
            self.plan = np_.build_plan(inputs, mode="dry", families=("sweep",),
                                       required_families=("sweep",))
        self.jobs = {job.id: job for job in self.plan.jobs}
        self.files = {job_id: dict(files) for job_id, files in self.fixture["files"].items()}

    def observe(self, job_id: str, files: dict | None = None) -> dict:
        document = sw.observe(self.jobs[job_id], self.files[job_id] if files is None else files)
        return np_.validate_observations(document, job_id)

    def states(self, files: dict[str, dict]) -> dict:
        observed = {job_id: self.observe(job_id, content) for job_id, content in files.items()}
        return sw.reduce(self.plan, observed)["jobs"]

    def judge(self, job_id: str, files: dict) -> str:
        return self.states({job_id: files})[job_id]


class ReportModelTests(unittest.TestCase):
    def test_regions_use_floor_division_for_negative_coordinates(self):
        self.assertEqual(sw.region_of(-1, -1), (-1, -1))
        self.assertEqual(sw.region_of(-512_000, 0), (-1, 0))
        self.assertEqual(sw.region_of(-512_001, 0), (-2, 0))
        self.assertEqual(sw.region_of(511_999, 512_000), (0, 1))
        reporter = sw.reporter()
        for point in ((-1, 0), (-512_001, 3), (515_000, -512_001), (0, 0), (-1_024_000, 1_024_000)):
            self.assertEqual(tuple(reporter.region({"x_mm": point[0], "z_mm": point[1]})),
                             sw.region_of(*point))

    def test_severity_matches_the_reporter(self):
        reporter = sw.reporter()
        for check, measured, threshold, ground in (
                ("thin_roof", 500, 2000, False), ("thin_roof", 1900, 2000, False),
                ("thin_roof", 1700, 2000, False), ("steep_slope", 9000, 8000, False),
                ("steep_slope", -8300, 8000, False), ("steep_slope", 8100, 8000, True)):
            finding = {"check_id": check, "measured_mm": measured, "threshold_mm": threshold,
                       "no_ground_found": ground}
            self.assertEqual(sw.severity_of(finding), reporter.severity(finding), finding)

    def test_malformed_reports_are_refused(self):
        good = json.loads(self.raw())
        for name, mutate in (
                ("bool seed", lambda r: r["options"].__setitem__("seed", True)),
                ("float target", lambda r: r["findings"][0].__setitem__("x_mm", 1.5)),
                ("unknown class", lambda r: r["findings"][0].__setitem__("class", "tower")),
                ("count drift", lambda r: r["classes"][1].__setitem__("finding_count", 9)),
                ("no hash", lambda r: r.pop("preset_content_hash"))):
            broken = copy.deepcopy(good)
            mutate(broken)
            with self.assertRaises(sw.SweepError, msg=name) as caught:
                sw.parse_report(json.dumps(broken).encode())
            self.assertEqual(caught.exception.reason, "report-invalid", name)
        with self.assertRaises(sw.SweepError):
            sw.parse_report(b'{"schema": "luminumbra.world_anomaly_sweep.v1", "schema": "x"}')

    @staticmethod
    def raw() -> bytes:
        cell = sw.CELLS[4]
        return np_.canonical_bytes(sw._fixture_report(cell, [sw._fixture_finding(0, -1, 0)]))


class PlanTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.fx = Fixture()

    def test_recipes_cover_the_inventory_and_only_the_control_is_diagnostic(self):
        parents = [job for job in self.fx.plan.jobs if job.attributes["kind"] == "shard"]
        self.assertEqual(sorted(job.attributes["cell"] for job in parents), sorted(
            ["flat_lands.seed-66", "flat_lands.seed-145", "flat_lands.seed-153",
             "atlas-424242.clean", "atlas-424242.thin-roof-8"]))
        kinds = {job.attributes["cell"]: (job.kind, job.attributes["expect"]["findings"])
                 for job in parents}
        for cell, (kind, expect) in kinds.items():
            if cell.endswith("thin-roof-8"):
                self.assertEqual((kind, expect), ("diagnostic", "nonempty"))
            else:
                self.assertEqual((kind, expect), ("native", "zero"))
        seeds = {job.attributes["cell"]: (job.seed, job.sampling_seed) for job in parents}
        for seed in (66, 145, 153):
            self.assertEqual(seeds[f"flat_lands.seed-{seed}"], (seed, seed))
        self.assertEqual(seeds["atlas-424242.clean"], (424242, 1057593446))
        argv = self.fx.jobs[CLEAN].argv
        self.assertNotIn("--sampling-seed", argv)          # the CLI default pool is kept
        self.assertIn("--thin-roof-voxels", self.fx.jobs[CONTROL].argv)
        self.assertNotIn("--thin-roof-voxels", argv)
        self.assertIn("--samples-per-class", self.fx.jobs[FLAT].argv)

    def test_children_are_independent_portable_hidden_captures(self):
        first, second = self.fx.jobs[CHILD0], self.fx.jobs[CHILD1]
        self.assertEqual(second.depends, (CONTROL,))
        self.assertEqual(first.kind, "diagnostic")
        np_.validate_job_id(first.id)
        proc.check_client_argv(list(first.argv))
        self.assertEqual(first.argv[0], "{executable}")
        for flag in ("--hidden-window", "--no-audio", "--no-ui", "--no-menu-backdrop",
                     "--auto-create-world", "--auto-enter-world"):
            self.assertEqual(first.argv.count(flag), 1, flag)
        for text in first.argv:
            self.assertNotIn(" ", text)
            self.assertFalse(text.startswith("/"))
        self.assertNotEqual(first.argv[-1], second.argv[-1])              # own scene file
        self.assertEqual(first.attributes["scene"]["screenshot"], sw.SCREENSHOT)
        self.assertEqual(sorted(o.path for o in first.outputs), sorted([sw.SCREENSHOT, sw.MANIFEST]))
        self.assertTrue(set(first.attributes["watch_files"]) <= {
            first.attributes["scene_file"], "sweep_preset_default"})
        scene = first.attributes["scene"]
        self.assertEqual(scene["time_of_day"], 0.25)
        self.assertEqual(scene["weather"], {"type": "none", "intensity": 0})
        self.assertEqual(scene["camera"]["pos"], [3.0 - 0.001, 7.0, 4.0])
        self.assertEqual(scene["world_seed"], 424242)

    def test_expansion_is_bounded_and_oversize_blocks(self):
        parent = self.fx.jobs[CONTROL]
        many = sw._fixture_report(sw.CELLS[4], [sw._fixture_finding(i, 1000 * i, 0)
                                                for i in range(parent.attributes["max_findings"] + 1)])
        with self.assertRaises(sw.SweepError) as caught:
            sw.child_jobs(parent, np_.canonical_bytes(many))
        self.assertEqual(caught.exception.reason, "expansion-oversized")
        inputs = copy.deepcopy(native_batch.merged_dry_inputs(["sweep"])[0])
        inputs["families"]["sweep"]["max_findings"] = sw.HARD_MAX_FINDINGS + 1
        with self.assertRaises(np_.PlanError):
            sw.recipes(inputs)

    def test_dry_contract_positive_passes_and_broken_cases_do_not(self):
        report = native_batch.check_dry_contracts(self.fx.plan, {"sweep": self.fx.fixture})
        self.assertTrue(report["sweep"]["ok"], report)
        self.assertEqual(report["sweep"]["broken"]["absent-report"], "blocked")


class DetectorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.fx = Fixture()

    def files(self, job_id: str) -> dict:
        return dict(self.fx.files[job_id])

    def test_clean_shard_has_no_jobs_and_a_severity_free_map(self):
        document = self.fx.observe(FLAT)
        self.assertEqual(value(document, "finding_count"), 0)
        self.assertEqual(value(document, "child_count"), 0)
        self.assertEqual(self.fx.plan.jobs and [j for j in self.fx.plan.jobs
                                                  if j.attributes.get("parent") == FLAT], [])
        self.assertEqual(self.fx.judge(FLAT, self.files(FLAT)), "pass")
        width, height, raw = sw.decode_png(self.files(FLAT)["heatmap.png"])
        pixels = {raw[i:i + 3] for i in range(0, len(raw), 3)}
        for colour in sw.SEVERITY_COLOURS:
            self.assertNotIn(colour, pixels)
        self.assertGreater(value(document, "sampled_regions"), 0)
        self.assertEqual(value(document, "finding_regions"), 0)

    def test_control_expects_findings_and_a_clean_empty_control_fails(self):
        self.assertEqual(self.fx.judge(CONTROL, self.files(CONTROL)), "pass")
        empty = sw.shard_files(sw.CELLS[4], sw._fixture_report(sw.CELLS[4]))
        document = self.fx.observe(CONTROL, empty)
        self.assertEqual(value(document, "expectation_met"), 0)
        self.assertIn("positive-control-found-nothing", document["evidence"]["expectation_failed"])
        self.assertEqual(self.fx.judge(CONTROL, empty), "fail")

    def test_seeded_defect_stays_red_for_the_clean_policy_and_links_one_shot_per_finding(self):
        cell = sw.CELLS[0]
        findings = [sw._fixture_finding(0, 3000, 2000), sw._fixture_finding(1, -2000, 5000)]
        files = sw.shard_files(cell, sw._fixture_report(cell, findings))
        document = self.fx.observe(FLAT.replace("seed-66", "seed-66"), files)
        self.assertEqual(value(document, "finding_count"), 2)
        self.assertEqual(value(document, "expectation_met"), 0)
        self.assertEqual(self.fx.judge(FLAT, files), "fail")
        # The failing clean gate still expands every valid finding, once each.
        self.assertEqual(value(document, "child_count"), 2)
        parent = self.fx.jobs[FLAT]
        children = sw.child_jobs(parent, files["run-a.json"])
        self.assertEqual([c.attributes["index"] for c in children], [0, 1])
        self.assertEqual(len({c.id for c in children}), 2)
        self.assertEqual(len({c.argv[-1] for c in children}), 2)
        for child, finding in zip(children, findings):
            self.assertEqual(child.attributes["finding"], finding)
            self.assertEqual(child.attributes["report_sha256"], sw.sha256_hex(files["run-a.json"]))
            self.assertEqual(child.attributes["scene"]["world_seed"], 66)
        self.assertEqual(sorted(document["evidence"]["children"]), sorted(c.id for c in children))

    def test_seeded_finding_to_image_and_heatmap(self):
        # Green first: the whole control chain passes.
        positive = {job_id: dict(content) for job_id, content in self.fx.files.items()
                    if job_id.startswith(CONTROL)}
        states = self.fx.states(positive)
        self.assertEqual({states[job_id] for job_id in positive}, {"pass"})

        def red(job_id: str, mutate, flag: str, reason: str | None = None) -> str:
            files = dict(self.fx.files[job_id])
            mutate(files)
            document = self.fx.observe(job_id, files)
            self.assertEqual(value(document, flag), 0, flag)
            if reason is not None:
                self.assertIn(reason, json.dumps(document["evidence"]), flag)
            self.assertEqual(self.fx.judge(job_id, files), "fail", flag)
            return flag

        # 1. a target: the report names another point than the retained report did
        def move_target(files):
            report = json.loads(files["run-a.json"])
            report["findings"][0]["x_mm"] += 1
            report["findings"][0]["review_camera"]["target_mm"][0] += 1
            files["run-a.json"] = files["run-b.json"] = np_.canonical_bytes(report)
        red(CONTROL, move_target, "matches_retained")
        # 1b. the capture aims at another target than the finding
        def aim_elsewhere(files):
            manifest = json.loads(files[sw.MANIFEST])
            manifest["camera"]["forward"] = [0.0, -1.0, 0.0]
            files[sw.MANIFEST] = np_.canonical_bytes(manifest)
        red(CHILD0, aim_elsewhere, "manifest_forward_matches")
        # 2. the camera position
        def move_camera(files):
            manifest = json.loads(files[sw.MANIFEST])
            manifest["camera"]["position"][1] += 1.0
            files[sw.MANIFEST] = np_.canonical_bytes(manifest)
        red(CHILD1, move_camera, "manifest_position_matches")
        # 2b. the field of view and the seed
        def other_fov(files):
            manifest = json.loads(files[sw.MANIFEST])
            manifest["camera"]["vertical_fov_degrees"] = 75.0
            files[sw.MANIFEST] = np_.canonical_bytes(manifest)
        red(CHILD0, other_fov, "manifest_fov_matches")

        def other_seed(files):
            manifest = json.loads(files[sw.MANIFEST])
            manifest["world_seed"] += 1
            files[sw.MANIFEST] = np_.canonical_bytes(manifest)
        red(CHILD0, other_seed, "manifest_seed_matches")
        # 3. the preset hash, in the report and so in every scene derived from it
        def other_hash(files):
            report = json.loads(files["run-a.json"])
            report["preset_content_hash"] = "another-preset"
            files["run-a.json"] = files["run-b.json"] = np_.canonical_bytes(report)
        red(CONTROL, other_hash, "preset_hash_binds")
        child = self.fx.jobs[CHILD0]
        forged = dataclasses.replace(child, attributes={
            **child.attributes, "preset_content_hash": "another-preset"})
        document = sw.observe(forged, self.fx.files[CHILD0])
        self.assertEqual(value(document, "scene_binds_finding"), 0)
        # 4. a negative region's colour: region (-1, 0) is column 0, row 2 of a 3x3 map
        def recolour(files):
            files["heatmap.png"] = paint(files["heatmap.png"], 22, 2 * sw.TILE + 12, sw.SEVERITY_COLOURS[0])
        red(CONTROL, recolour, "heatmap_matches_model", "heatmap-cell-colour")
        # 5. one byte of the duplicate run
        def flip_byte(files):
            data = bytearray(files["run-b.json"])
            data[-3] ^= 0x01
            files["run-b.json"] = bytes(data)
        red(CONTROL, flip_byte, "runs_identical")

    def test_heatmap_mutations_and_stale_claims_are_refused(self):
        control = self.files(CONTROL)
        report = json.loads(control["run-a.json"])
        sw.check_heatmap(report, control["heatmap.png"])
        # origin marker and a class mark are checked, not only the cell colour
        for x, y, reason in ((0, 2 * sw.TILE + 12, "heatmap-cell-colour"),):
            with self.assertRaises(sw.SweepError) as caught:
                sw.check_heatmap(report, paint(control["heatmap.png"], x, y, b"\x00\x00\x00"))
            self.assertEqual(caught.exception.reason, reason)
        with self.assertRaises(sw.SweepError) as caught:
            sw.check_heatmap(report, control["heatmap.png"][:-3])
        self.assertIn("heatmap", caught.exception.reason)
        other = sw.shard_files(sw.CELLS[0], sw._fixture_report(sw.CELLS[0]))["heatmap.png"]
        with self.assertRaises(sw.SweepError):
            sw.check_heatmap(report, other)

    def test_summary_must_bind_the_raw_files(self):
        files = self.files(FLAT)
        summary = json.loads(files["summary.json"])
        summary["runs"][1]["sha256"] = "0" * 64
        files["summary.json"] = np_.canonical_bytes(summary)
        document = self.fx.observe(FLAT, files)
        self.assertEqual(value(document, "summary_binds_files"), 0)
        self.assertEqual(self.fx.judge(FLAT, files), "fail")
        summary["runs"][1]["sha256"] = summary["runs"][0]["sha256"]
        summary["runs"][0]["exit_code"] = 1
        files["summary.json"] = np_.canonical_bytes(summary)
        self.assertEqual(self.fx.judge(FLAT, files), "fail")

    def test_tampered_children_fail_even_if_their_pictures_are_fine(self):
        states = self.fx.states({job_id: dict(content) for job_id, content in self.fx.files.items()
                                 if job_id.startswith(CONTROL)})
        self.assertEqual(states[CHILD0], "pass")
        document = self.fx.observe(CONTROL)
        observed = {CONTROL: document, CHILD0: self.fx.observe(CHILD0), CHILD1: self.fx.observe(CHILD1)}
        forged = copy.deepcopy(observed)
        forged[CONTROL]["evidence"]["children"][CHILD0] = "0" * 64
        self.assertEqual(sw.reduce(self.fx.plan, forged)["jobs"][CHILD0], "fail")
        forged = copy.deepcopy(observed)
        for item in forged[CONTROL]["observations"]:
            if item["name"] == "child_set_digest":
                item["value"] = "1" * 64
        self.assertEqual(sw.reduce(self.fx.plan, forged)["jobs"][CONTROL], "fail")

    def test_truncated_or_padded_images_and_incomplete_manifests_fail(self):
        for name, change in (("truncated", lambda d: d[:-1]), ("padded", lambda d: d + b"\x00")):
            files = self.files(CHILD0)
            files[sw.SCREENSHOT] = change(files[sw.SCREENSHOT])
            self.assertEqual(value(self.fx.observe(CHILD0, files), "image_valid"), 0, name)
            self.assertEqual(self.fx.judge(CHILD0, files), "fail", name)
        files = self.files(CHILD0)
        manifest = json.loads(files[sw.MANIFEST])
        manifest["status"] = "failed"
        files[sw.MANIFEST] = np_.canonical_bytes(manifest)
        self.assertEqual(self.fx.judge(CHILD0, files), "fail")
        files = self.files(CHILD0)
        del files[sw.MANIFEST]
        self.assertEqual(self.fx.judge(CHILD0, files), "blocked")

    def test_capture_carries_a_singleton_image_key(self):
        key = self.fx.observe(CHILD1)["evidence"]["image_key"]
        self.assertEqual((key["issue"], key["seed"], key["weather"], key["time"]),
                         (2432, 424242, "none", "0.25"))
        self.assertEqual(key["station"], "finding-00001")


class ShardDriverTests(unittest.TestCase):
    def test_driver_runs_the_tool_twice_without_a_shell_and_keeps_findings(self):
        import tempfile
        with tempfile.TemporaryDirectory(prefix="sweep shard ") as tmp:
            root = Path(tmp)
            tool = root / "fake_sweep.py"
            report = sw._fixture_report(sw.CELLS[4], [sw._fixture_finding(0, -1, 0)])
            tool.write_text(
                "import sys\nargs = sys.argv\n"
                f"open(args[args.index('--out') + 1], 'wb').write({np_.canonical_bytes(report)!r})\n"
                "sys.exit(1)\n", encoding="utf-8")
            if os.name == "nt":
                wrapper = root / "tool.cmd"
                wrapper.write_text(f'@"{sys.executable}" "{tool}" %*\r\n', encoding="utf-8")
            else:
                wrapper = root / "tool"
                wrapper.write_text(f"#!/bin/sh\nexec '{sys.executable}' '{tool}' \"$@\"\n", encoding="utf-8")
                wrapper.chmod(0o755)
            out = root / "out"
            out.mkdir()
            code = sw.main(["shard", "--tool", str(wrapper),
                            "--reporter", str(HERE.parent / "world_anomaly_report.py"),
                            "--preset", "p.json", "--seed", "424242", "--run-timeout", "30",
                            "--out", str(out)])
            self.assertEqual(code, 1)        # the tool exits non-zero when it finds something
            summary = json.loads((out / "summary.json").read_text(encoding="utf-8"))
            self.assertEqual([run["exit_code"] for run in summary["runs"]], [1, 1])
            self.assertEqual(summary["runs"][0]["sha256"], summary["runs"][1]["sha256"])
            self.assertTrue((out / "run-b.json").is_file())
            self.assertTrue((out / "heatmap.png").is_file())
            sw.check_heatmap(report, (out / "heatmap.png").read_bytes())


if __name__ == "__main__":
    unittest.main()
