#!/usr/bin/env python3
"""Deterministic unit tests and negative controls for frozen reference workloads (#2659)."""

from __future__ import annotations

import contextlib
import copy
import io
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
CLIENT_SRC = REPO_ROOT / "src" / "luminumbra_client"
COMMON_SRC = REPO_ROOT / "src" / "luminumbra_common"

sys.dont_write_bytecode = True
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import reference_workloads as rw  # noqa: E402
import render_contract  # noqa: E402


QUOTED_FLAG = re.compile(r'"(--[a-z0-9-]+)"')


def _client_flag_literals() -> set[str]:
    sources = [CLIENT_SRC / "main_client.cpp"]
    sources += sorted(CLIENT_SRC.glob("**/RuntimeScenarioConfig.cpp"))
    found: set[str] = set()
    for path in sources:
        found.update(QUOTED_FLAG.findall(path.read_text(encoding="utf-8")))
    return found


def _load_checked_in() -> dict:
    return rw.load_reference_workloads(rw.DEFAULT_MANIFEST, repo_root=REPO_ROOT)


def _run_cli(argv: list[str]) -> tuple[int, str, str]:
    stdout = io.StringIO()
    stderr = io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        code = rw.main(argv)
    return code, stdout.getvalue(), stderr.getvalue()


def _synthetic_gpu_timing_report(contract: dict) -> dict:
    warmup = contract["gpu_timings"]["warmup_frames"]
    measured = contract["gpu_timings"]["measured_frames"]
    passes = contract["gpu_timings"]["required_passes"]
    renderer = contract["renderer"]["qualified_renderer"]
    rows = []
    for idx in range(measured):
        frame = warmup + idx
        pass_map = {name: {"issued": True, "ms": 0.4} for name in passes}
        pass_sum = round(0.4 * len(passes), 6)
        rows.append({
            "frame": frame,
            "gpu_frame": frame,
            "frame_wall_ms": 8.5,
            "cpu_submit_ms": 3.1,
            "present_ms": 0.2,
            "gpu_frame_ms": pass_sum + 0.5,
            "gpu_pass_sum_ms": pass_sum,
            "passes": pass_map,
        })
    dist_entry = {
        "unit": "ms",
        "sample_count": measured,
        "unavailable_count": 0,
        "p50": 8.5,
        "p95": 9.0,
        "p99": 9.2,
        "max": 9.5,
        "mad": 0.1,
    }
    return {
        "schema": contract["gpu_timings"]["benchmark_schema"],
        "gl_renderer": {
            "vendor": "NVIDIA Corporation",
            "renderer": renderer,
            "version": "4.5.0 NVIDIA 595.97",
            "software": False,
        },
        "adapter": {
            "vendor": "NVIDIA Corporation",
            "renderer": renderer,
            "version": "4.5.0 NVIDIA 595.97",
        },
        "gpu_timers_supported": True,
        "warmup_frames": warmup,
        "frames": measured,
        "width": contract["settings"]["framebuffer"][0],
        "height": contract["settings"]["framebuffer"][1],
        "render_scale": contract["settings"]["render_scale"],
        "frame_samples": rows,
        "distribution": {metric: dict(dist_entry) for metric in render_contract.METRICS},
    }


def _synthetic_overdraw_receipt(contract: dict) -> dict:
    spec = contract["oblique_foliage_overdraw"]
    pose = contract["poses"][spec["pose"]]
    camera = {
        "pos": list(pose["pos"]),
        "yaw": pose["yaw"],
        "pitch": pose["pitch"],
        "fov": pose["fov"],
    }
    return {
        "workload": "forest",
        "pose_name": "elevated",
        "separate_from_timing_run": True,
        "captures": [
            {
                "event_id": 412,
                "target": "ground_cover",
                "pose": dict(camera),
                "overlay_legend": "RenderDoc Quad Overdraw (Draw) 0..16+ quads",
                "screenshot": "forest/01_oblique_forest_overdraw/overdraw_ground_cover.png",
                "method": spec["method"],
                "units": "quads_per_pixel_overlay",
            },
            {
                "event_id": 518,
                "target": "instanced_trees",
                "pose": dict(camera),
                "overlay_legend": "RenderDoc Quad Overdraw (Draw) 0..16+ quads",
                "screenshot": "forest/01_oblique_forest_overdraw/overdraw_instanced_trees.png",
                "method": spec["method"],
                "units": "quads_per_pixel_overlay",
            },
        ],
    }


class FrozenReferenceWorkloadsTests(unittest.TestCase):
    def test_checked_in_manifest_and_schema_are_valid_and_digest_pinned(self):
        schema_doc = json.loads(rw.DEFAULT_SCHEMA.read_text(encoding="utf-8"))
        self.assertEqual(schema_doc["properties"]["schema"]["const"], rw.SCHEMA)

        data = _load_checked_in()
        expected_digest = "b44381a9638609a9dca0057b3c09fd468870800ab2c978c26ba2f12090dd8a83"
        self.assertEqual(
            rw.PINNED_DIGEST,
            expected_digest,
            "review frozen reference workloads carefully before updating PINNED_DIGEST",
        )
        self.assertEqual(
            rw.recipe_digest(data),
            expected_digest,
            "review frozen reference workloads carefully before updating PINNED_DIGEST",
        )
        self.assertEqual(set(data["workloads"]), {"forest", "coast", "falls", "cave"})
        for name in ("forest", "coast", "falls", "cave"):
            wl = data["workloads"][name]
            self.assertEqual(wl["seed"], 424242)
            self.assertEqual(wl["preset_revision"], 9)
            self.assertTrue(wl["source_frame_gpu_timings"])
            self.assertGreaterEqual(len(wl["endpoints"]), 3)
        self.assertTrue(data["workloads"]["forest"]["oblique_foliage_overdraw"])
        self.assertEqual(
            data["oblique_foliage_overdraw"]["targets"],
            ["ground_cover", "instanced_trees"],
        )

    def test_manifest_agrees_with_visual_routes_presets_and_graphics_revision(self):
        data = _load_checked_in()
        visual_routes = json.loads(
            (REPO_ROOT / data["capture_recipe"]["visual_routes_source"]).read_text(encoding="utf-8")
        )
        for name in ("ground", "elevated", "high", "cave_air"):
            expected = visual_routes["poses"][name]
            actual = {k: v for k, v in data["poses"][name].items() if k != "kind"}
            self.assertEqual(actual, expected, name)
        for name in ("forest", "coast", "falls", "cave"):
            self.assertEqual(data["workloads"][name]["preset"], visual_routes["routes"][name]["preset"])
            self.assertEqual(
                data["workloads"][name]["time_of_day"],
                visual_routes["routes"][name]["time_of_day"],
            )
        header = (COMMON_SRC / "core" / "GraphicsPresets.h").read_text(encoding="utf-8")
        match = re.search(r"kGraphicsPresetRevision\s*=\s*(\d+)", header)
        self.assertIsNotNone(match)
        self.assertEqual(
            data["settings"]["graphics"]["preset_revision"],
            int(match.group(1)),
        )

    def test_all_emitted_client_flags_exist_in_cpp_sources_and_include_headless(self):
        data = _load_checked_in()
        literals = _client_flag_literals()
        recipe = data["capture_recipe"]
        for key in ("benchmark_arguments", "pass_timing_arguments", "survey_arguments"):
            args = recipe[key]
            self.assertIn("--hidden-window", args, key)
            self.assertIn("--no-audio", args, key)
            self.assertNotIn("--world-seed", args, key)
            flags = {tok for tok in args if tok.startswith("--")}
            self.assertEqual(flags - literals, set(), f"unknown client flags in {key}")

    def test_canonical_serialization_and_digest_are_byte_identical_across_runs(self):
        data = _load_checked_in()
        first_bytes = rw.canonical_bytes(data)
        first_digest = rw.recipe_digest(data)

        # Reverse key order recursively and re-parse from pretty JSON.
        def reverse_keys(obj):
            if isinstance(obj, dict):
                return {k: reverse_keys(obj[k]) for k in reversed(list(obj.keys()))}
            if isinstance(obj, list):
                return [reverse_keys(item) for item in obj]
            return obj

        permuted = json.loads(json.dumps(reverse_keys(data), indent=4))
        second_bytes = rw.canonical_bytes(permuted)
        second_digest = rw.recipe_digest(permuted)
        self.assertEqual(first_bytes, second_bytes)
        self.assertEqual(first_digest, second_digest)

        # Any semantic mutation must alter the digest.
        mutated = copy.deepcopy(data)
        mutated["workloads"]["forest"]["time_of_day"] = 0.05
        self.assertNotEqual(rw.recipe_digest(mutated), first_digest)


class NegativeControlValidationTests(unittest.TestCase):
    def setUp(self):
        self.base = _load_checked_in()

    def _assert_rejected(self, mutated: dict, pattern: str):
        with self.assertRaisesRegex(rw.ReferenceWorkloadError, pattern):
            rw.validate_reference_workloads(mutated, repo_root=REPO_ROOT)

    def test_missing_canonical_workload_is_refused(self):
        for env in ("forest", "coast", "falls", "cave"):
            with self.subTest(missing=env):
                mutated = copy.deepcopy(self.base)
                del mutated["workloads"][env]
                self._assert_rejected(mutated, "workloads: missing keys")

    def test_extra_unknown_workload_is_refused(self):
        mutated = copy.deepcopy(self.base)
        mutated["workloads"]["desert"] = copy.deepcopy(mutated["workloads"]["forest"])
        self._assert_rejected(mutated, "workloads: .*unexpected keys")

    def test_missing_or_weakened_oblique_foliage_overdraw_is_refused(self):
        cases = [
            ("missing_section", lambda d: d.pop("oblique_foliage_overdraw"), "missing keys"),
            (
                "forest_flag_false",
                lambda d: d["workloads"]["forest"].update(oblique_foliage_overdraw=False),
                "oblique_foliage_overdraw must be true",
            ),
            (
                "missing_tree_target",
                lambda d: d["oblique_foliage_overdraw"].update(targets=["ground_cover"]),
                "targets must cover",
            ),
            (
                "missing_endpoint_overdraw",
                lambda d: (
                    d["workloads"]["forest"]["endpoints"][1].pop("overdraw"),
                    d["workloads"]["forest"]["endpoints"][1].pop("overdraw_targets"),
                ),
                "matching overdraw method",
            ),
            (
                "mixed_with_timing_run",
                lambda d: d["oblique_foliage_overdraw"].update(separate_from_timing_run=False),
                "separate_from_timing_run",
            ),
            (
                "wrong_diagnostic_mode",
                lambda d: d["oblique_foliage_overdraw"].update(diagnostic_view_mode=0),
                "diagnostic_view_mode",
            ),
        ]
        for label, mutator, pattern in cases:
            with self.subTest(case=label):
                mutated = copy.deepcopy(self.base)
                mutator(mutated)
                self._assert_rejected(mutated, pattern)

    def test_missing_or_weakened_gpu_timing_fields_are_refused(self):
        cases = [
            ("missing_gpu_timings", lambda d: d.pop("gpu_timings"), "missing keys"),
            (
                "source_frame_join_disabled",
                lambda d: d["gpu_timings"].update(source_frame_join=False),
                "source_frame_join",
            ),
            (
                "gpu_timers_not_required",
                lambda d: d["gpu_timings"].update(require_gpu_timers_supported=False),
                "require_gpu_timers_supported",
            ),
            (
                "allow_missing_samples",
                lambda d: d["gpu_timings"].update(disallow_missing_samples=False),
                "disallow_missing_samples",
            ),
            (
                "missing_gpu_frame_field",
                lambda d: d["gpu_timings"]["required_frame_fields"].remove("gpu_frame"),
                "required_frame_fields missing 'gpu_frame'",
            ),
            (
                "missing_foliage_pass",
                lambda d: d["gpu_timings"]["required_passes"].remove("foliage"),
                "required_passes must match",
            ),
            (
                "mismatched_measured_frames",
                lambda d: d["gpu_timings"].update(measured_frames=240),
                "must match capture_recipe",
            ),
            (
                "inverted_budget_percentiles",
                lambda d: d["gpu_timings"]["frame_budget_ms"].update(p95_max=25.0, p99_max=20.0),
                "p95_max must not exceed p99_max",
            ),
            (
                "workload_gpu_timings_disabled",
                lambda d: d["workloads"]["cave"].update(source_frame_gpu_timings=False),
                "workloads.cave.source_frame_gpu_timings",
            ),
        ]
        for label, mutator, pattern in cases:
            with self.subTest(case=label):
                mutated = copy.deepcopy(self.base)
                mutator(mutated)
                self._assert_rejected(mutated, pattern)

    def test_non_deterministic_or_mismatched_seed_is_refused(self):
        cases = [
            ("zero_seed", lambda d: d["capture_recipe"].update(seed=0), "below minimum"),
            ("wrong_seed", lambda d: d["capture_recipe"].update(seed=1337), "deterministic implied seed"),
            ("bool_seed", lambda d: d["capture_recipe"].update(seed=True), "must be an integer"),
            ("null_seed", lambda d: d["capture_recipe"].update(seed=None), "must be an integer"),
            (
                "nondeterministic_flag",
                lambda d: d["capture_recipe"].update(deterministic_seed_required=False),
                "deterministic_seed_required",
            ),
            (
                "workload_seed_mismatch",
                lambda d: d["workloads"]["coast"].update(seed=999999),
                "workloads.coast.seed must equal",
            ),
            (
                "world_seed_cli_flag",
                lambda d: d["capture_recipe"]["benchmark_arguments"].extend(["--world-seed", "424242"]),
                "must not pass --world-seed",
            ),
        ]
        for label, mutator, pattern in cases:
            with self.subTest(case=label):
                mutated = copy.deepcopy(self.base)
                mutator(mutated)
                self._assert_rejected(mutated, pattern)

    def test_unpinned_renderer_or_settings_are_refused(self):
        cases = [
            ("empty_renderer", lambda d: d["renderer"].update(qualified_renderer=""), "non-empty string"),
            (
                "software_renderer",
                lambda d: d["renderer"].update(qualified_renderer="llvmpipe (LLVM 15.0)"),
                "native hardware GPU",
            ),
            (
                "mesa_d3d12_renderer",
                lambda d: d["renderer"].update(qualified_renderer="D3D12 (NVIDIA GeForce RTX 5070 Ti)"),
                "native hardware GPU",
            ),
            (
                "renderer_machine_mismatch",
                lambda d: d["renderer"].update(qualified_renderer="NVIDIA GeForce RTX 4090"),
                "must match machine.gpu",
            ),
            (
                "allow_software_gl",
                lambda d: d["renderer"].update(disallow_software_gl=False),
                "disallow_software_gl",
            ),
            (
                "allow_sync_readback",
                lambda d: d["renderer"].update(disallow_synchronous_readback=False),
                "disallow_synchronous_readback",
            ),
            (
                "wrong_graphics_preset",
                lambda d: d["settings"]["graphics"].update(base_preset="ultra"),
                "base_preset must be 'high'",
            ),
            (
                "wrong_graphics_revision",
                lambda d: d["settings"]["graphics"].update(preset_revision=4),
                "preset_revision must be 5",
            ),
            (
                "nonempty_graphics_overrides",
                lambda d: d["settings"]["graphics"].update(overrides={"shadows": "low"}),
                "overrides must be an empty object",
            ),
            (
                "wrong_framebuffer",
                lambda d: d["settings"].update(framebuffer=[1280, 720]),
                "framebuffer must be pinned",
            ),
            (
                "isolated_layers",
                lambda d: d["settings"].update(isolation_layers=["terrain"]),
                "isolation_layers must be null",
            ),
            (
                "wireframe_enabled",
                lambda d: d["settings"].update(wireframe=True),
                "settings.wireframe",
            ),
            (
                "vsync_enabled",
                lambda d: d["settings"].update(vsync=True),
                "settings.vsync",
            ),
            (
                "visible_window_setting",
                lambda d: d["settings"].update(hidden_window=False),
                "settings.hidden_window",
            ),
            (
                "audio_enabled_setting",
                lambda d: d["settings"].update(audio=True),
                "settings.audio",
            ),
        ]
        for label, mutator, pattern in cases:
            with self.subTest(case=label):
                mutated = copy.deepcopy(self.base)
                mutator(mutated)
                self._assert_rejected(mutated, pattern)

    def test_missing_headless_flags_in_capture_arguments_are_refused(self):
        for arg_key in ("benchmark_arguments", "pass_timing_arguments", "survey_arguments"):
            for flag in ("--hidden-window", "--no-audio"):
                with self.subTest(arg_key=arg_key, flag=flag):
                    mutated = copy.deepcopy(self.base)
                    mutated["capture_recipe"][arg_key].remove(flag)
                    self._assert_rejected(mutated, f"missing required headless flag {flag}")

    def test_route_coverage_and_json_integrity_guards(self):
        cases = [
            (
                "coast_missing_aerial_high",
                lambda d: d["workloads"]["coast"]["endpoints"][1].update(pose="elevated"),
                "aerial high",
            ),
            (
                "falls_missing_rain",
                lambda d: d["workloads"]["falls"]["endpoints"][1].update(weather="clear"),
                "both clear and rain",
            ),
            (
                "cave_daytime_tod",
                lambda d: d["workloads"]["cave"].update(time_of_day=0.04),
                "night time_of_day=0.5",
            ),
            (
                "nan_pose_coord",
                lambda d: d["poses"]["ground"]["pos"].__setitem__(1, float("nan")),
                "finite number",
            ),
        ]
        for label, mutator, pattern in cases:
            with self.subTest(case=label):
                mutated = copy.deepcopy(self.base)
                mutator(mutated)
                self._assert_rejected(mutated, pattern)

        with tempfile.TemporaryDirectory() as tmp:
            dup_path = Path(tmp) / "dup.json"
            dup_path.write_text('{"schema": "a", "schema": "b"}', encoding="utf-8")
            with self.assertRaisesRegex(rw.ReferenceWorkloadError, "duplicate JSON key"):
                rw.load_reference_workloads(dup_path)


class EvidenceAndPlanTests(unittest.TestCase):
    def setUp(self):
        self.contract = _load_checked_in()

    def test_source_frame_gpu_timing_receipt_positive_and_negative_controls(self):
        report = _synthetic_gpu_timing_report(self.contract)
        rw.validate_source_frame_gpu_timings(report, self.contract)

        cases = [
            (
                "broken_source_frame_join",
                lambda r: r["frame_samples"][5].update(gpu_frame=r["frame_samples"][5]["frame"] + 1),
                "source-frame GPU join mismatch",
            ),
            (
                "software_gl_renderer",
                lambda r: r["gl_renderer"].update(software=True),
                "software GL renderer",
            ),
            (
                "mesa_d3d12_renderer",
                lambda r: r["gl_renderer"].update(renderer="D3D12 (NVIDIA GeForce RTX 5070 Ti)"),
                "Mesa D3D12",
            ),
            (
                "gpu_timers_unsupported",
                lambda r: r.update(gpu_timers_supported=False),
                "gpu_timers_supported",
            ),
            (
                "missing_frame_sample",
                lambda r: r["frame_samples"].pop(),
                "frame_samples must contain exactly 600 rows",
            ),
            (
                "unavailable_distribution_samples",
                lambda r: r["distribution"]["gpu_frame_ms"].update(unavailable_count=1),
                "unavailable samples",
            ),
            (
                "missing_pass_timer",
                lambda r: r["frame_samples"][0]["passes"].pop("foliage"),
                "missing required passes",
            ),
            (
                "unissued_pass_with_zero_ms",
                lambda r: r["frame_samples"][0]["passes"]["water"].update(issued=False, ms=0.0),
                "unissued timer must be null",
            ),
        ]
        for label, mutator, pattern in cases:
            with self.subTest(case=label):
                bad = copy.deepcopy(report)
                mutator(bad)
                with self.assertRaisesRegex(rw.ReferenceWorkloadError, pattern):
                    rw.validate_source_frame_gpu_timings(bad, self.contract)

    def test_oblique_foliage_overdraw_receipt_positive_and_negative_controls(self):
        receipt = _synthetic_overdraw_receipt(self.contract)
        rw.validate_overdraw_receipt(receipt, self.contract)

        cases = [
            (
                "missing_instanced_trees",
                lambda r: r["captures"].pop(1),
                "missing targets: \\['instanced_trees'\\]",
            ),
            (
                "not_separate_from_timing",
                lambda r: r.update(separate_from_timing_run=False),
                "separate_from_timing_run",
            ),
            (
                "wrong_pose",
                lambda r: r["captures"][0]["pose"].update(yaw=0),
                "does not match pinned oblique pose",
            ),
            (
                "missing_event_id",
                lambda r: r["captures"][0].pop("event_id"),
                "missing required field 'event_id'",
            ),
            (
                "empty_units",
                lambda r: r["captures"][0].update(units=""),
                "units",
            ),
        ]
        for label, mutator, pattern in cases:
            with self.subTest(case=label):
                bad = copy.deepcopy(receipt)
                mutator(bad)
                with self.assertRaisesRegex(rw.ReferenceWorkloadError, pattern):
                    rw.validate_overdraw_receipt(bad, self.contract)

    def test_headless_capture_plan_is_reproducible_and_uses_hidden_window_no_audio(self):
        with tempfile.TemporaryDirectory() as tmp:
            out_a = Path(tmp) / "run_a"
            out_b = Path(tmp) / "run_b"
            client = "/opt/lum/bin/luminumbra_client_app"

            plan_a = rw.build_capture_plan(self.contract, client=client, out_dir=out_a, runtime_root=REPO_ROOT)
            plan_b = rw.build_capture_plan(self.contract, client=client, out_dir=out_a, runtime_root=REPO_ROOT)
            self.assertEqual(rw.canonical_bytes(plan_a), rw.canonical_bytes(plan_b))

            path_a = rw.emit_capture_plan(plan_a, out_a)
            self.assertTrue(path_a.is_file())
            commands_txt = (out_a / "commands.txt").read_text(encoding="utf-8")
            self.assertNotIn("--world-seed", commands_txt)

            for env in ("forest", "coast", "falls", "cave"):
                wl = plan_a["workloads"][env]
                if env == "falls":
                    self.assertIsNotNone(wl["survey_step"])
                    survey_cmd = wl["survey_step"]["command"]
                    self.assertIn("--hidden-window", survey_cmd)
                    self.assertIn("--no-audio", survey_cmd)
                    self.assertIn("--survey", survey_cmd)
                    self.assertTrue(all(ep["state"] == "pending_survey_pose" for ep in wl["endpoints"]))
                else:
                    self.assertIsNone(wl["survey_step"])
                    for ep in wl["endpoints"]:
                        self.assertEqual(ep["state"], "ready")
                        for cmd in (ep["benchmark_command"], ep["pass_timing_command"]):
                            self.assertIn("--hidden-window", cmd)
                            self.assertIn("--no-audio", cmd)
                            self.assertIn("--no-ui", cmd)
                            self.assertIn("--no-menu-backdrop", cmd)
                        self.assertIn("--gpu-pass-timing", ep["pass_timing_command"])
                        self.assertIn("--frame-attribution-csv", ep["pass_timing_command"])
                        self.assertNotIn("world_seed", ep["scene_config"])

            # Providing a frozen waterfall_0 pose resolves all falls endpoints cleanly.
            wf_pose = {"pos": [120.5, 42.0, -88.25], "yaw": 15.0, "pitch": 8.0, "fov": 55}
            resolved_plan = rw.build_capture_plan(
                self.contract,
                client=client,
                out_dir=out_b,
                runtime_root=REPO_ROOT,
                waterfall_pose=wf_pose,
            )
            falls_eps = resolved_plan["workloads"]["falls"]["endpoints"]
            self.assertTrue(all(ep["state"] == "ready" for ep in falls_eps))
            self.assertEqual(falls_eps[1]["scene_config"]["weather"], {"type": "rain", "intensity": 1.0})

    def test_cli_validate_digest_and_plan_modes(self):
        code, out, err = _run_cli(["digest"])
        self.assertEqual(code, 0, err)
        self.assertEqual(out.strip(), rw.PINNED_DIGEST)

        code, out, err = _run_cli(["validate"])
        self.assertEqual(code, 0, err)
        payload = json.loads(out)
        self.assertEqual(payload["status"], "valid")
        self.assertEqual(payload["digest"], rw.PINNED_DIGEST)

        code, _, err = _run_cli(["validate", "--expected-digest", "f" * 64])
        self.assertEqual(code, 2)
        self.assertIn("digest mismatch", err)

        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "plan_out"
            code, _, err = _run_cli(["plan", "--client", "luminumbra_client_app", "--out", str(out_dir)])
            self.assertEqual(code, 0, err)
            self.assertTrue((out_dir / "reference-workloads-plan.json").is_file())
            self.assertTrue((out_dir / "commands.txt").is_file())


class RepositoryContractTests(unittest.TestCase):
    def test_ci_paths_and_ctest_registration(self):
        ci_dir = str(REPO_ROOT / "tools" / "ci")
        if ci_dir not in sys.path:
            sys.path.insert(0, ci_dir)
        import ci_paths  # noqa: E402

        self.assertEqual(ci_paths.PYTHON_TESTS.count("tools/perf/test_reference_workloads.py"), 1)
        self.assertIn("tools/perf/reference_workloads.py", ci_paths.PYTHON_MODULES)
        self.assertTrue(ci_paths.needs_python("tools/perf/qualification/reference-workloads.v1.json"))
        self.assertTrue(ci_paths.needs_python("docs/schemas/reference-workloads.v1.schema.json"))

        cmake = (REPO_ROOT / "test" / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("add_test(NAME ReferenceWorkloadsPython", cmake)
        self.assertIn("tools/perf/test_reference_workloads.py", cmake)

    def test_new_files_pass_public_tree_encoding_floor_and_undefined_name_checks(self):
        ci_dir = str(REPO_ROOT / "tools" / "ci")
        if ci_dir not in sys.path:
            sys.path.insert(0, ci_dir)
        import check_python_floor  # noqa: E402
        import check_python_text_encoding  # noqa: E402
        import test_undefined_names  # noqa: E402
        import validate_public_tree  # noqa: E402

        floor = check_python_floor.read_floor(REPO_ROOT)
        for rel in (
            "tools/perf/reference_workloads.py",
            "tools/perf/test_reference_workloads.py",
            "tools/perf/qualification/reference-workloads.v1.json",
            "docs/schemas/reference-workloads.v1.schema.json",
            "docs/plans/world-content-qualification.md",
        ):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(path=rel):
                self.assertEqual(validate_public_tree.inspect_text(rel, text), [])
                if rel.endswith(".py"):
                    self.assertEqual(check_python_text_encoding.findings(text, rel), [])
                    self.assertEqual(check_python_floor.scan_source(text, floor, rel), [])
                    self.assertEqual(test_undefined_names.undefined_names(text, rel), [])


if __name__ == "__main__":
    unittest.main()
