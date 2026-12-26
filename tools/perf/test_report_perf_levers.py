"""Synthetic per-pass evidence, independent of the client and a GL context."""

import contextlib
from functools import partial
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import report_perf_levers as tool


IDS = ("static_prop_spatial", "water_caustics_skip", "opaque_copy_prune",
       "sky_lut_async_readback")
HARDWARE = dict(vendor="NVIDIA Corporation", renderer="NVIDIA GeForce RTX 4070/PCIe/SSE2",
                version="4.6.0 NVIDIA 580.0", software=False)


def capture():
    report = dict(schema="luminumbra.perf_lever_timing.v1", preset="flat_lands",
                  gl_renderer=HARDWARE.copy(), seed=424242, tick=0, eye=[1, 2, 3],
                  path=[[yaw, -10, sun] for yaw, sun in
                        zip(range(-90, 61, 30), [.04, .04, .1, .1, .16, .16])],
                  rounds=[])
    for index in range(8):
        runs = []
        for off in ("", *IDS):
            frames = []
            for pose in range(6):
                update = int(pose % 2 == 0)
                sync = off == IDS[3]
                frame = {
                    "gbuffer": dict(population=100, candidates=100 if off == IDS[0] else 60,
                                    cells=0 if off == IDS[0] else 3),
                    "water": dict(caustics_draws=int(off == IDS[1])),
                    "opaque_snapshot": dict(copies=int(off == IDS[2])),
                    "sky_view_refresh": dict(submitted=0 if sync else update,
                                             adopted=0 if sync else 1 - update,
                                             synchronous=update if sync else 0),
                }
                for counters in frame.values():
                    counters.update(cpu_ms=1, gpu_ms=1)
                # A different common-mode drift per round. The other passes
                # must never contribute to the G-buffer delta.
                frame["gbuffer"]["cpu_ms"] += index * 2 + (index if off == IDS[0] else 0)
                if off == IDS[0]:
                    frame["water"]["cpu_ms"] += 100
                    frame["gbuffer"]["gpu_ms"] = 1.25
                frames.append(frame)
            runs.append(dict(off=off, frames=frames))
        report["rounds"].append(runs)
    return report


class LadderTest(unittest.TestCase):
    def arm(self, off):
        work = {"cli:--far-ladder-diagnostics": "true"}
        if off:
            work["env:LUMIN_PERF_LEVERS_OFF"] = off
        mdi = "far_mdi" not in off.split(",")
        reference = mdi and "far_flat_records" in off.split(",")
        reuse = "draw_preparation_reuse" not in off.split(",")
        row = dict(frame=400, gpu_frame=400, far_mdi_commands=int(mdi),
                   far_mdi_indices=6*int(mdi), gpu_timer_unavailable={},
                   passes={name: dict(issued=True, ms=2 if reference else 1)
                           for name in tool.LADDER_PASSES})
        row.update({key: 1 for key in tool.LADDER_CLOCKS})
        row.update(cpu_submit_ms=4, present_ms=5, frame_wall_ms=9, gpu_frame_ms=8,
                   cpu_far_session_ms=2)
        return dict(schema="luminumbra.render_benchmark.v3", frames=1, warmup_frames=400,
                    gl_renderer=HARDWARE.copy(), width=3840, height=1600,
                    profile={"name": "quality"},
                    avg=dict(sim_tick_ms=2, streaming_ms=1, render_frame_wall_ms=3,
                             cpu_prepare_ms=0.75),
                    draw_preparation=dict(snapshots_reused=2*int(reuse),
                                          snapshots_rebuilt=2*int(not reuse),
                                          water_lists_reused=int(reuse),
                                          water_lists_rebuilt=int(not reuse),
                                          water_scans_skipped=int(reuse)),
                    settings={}, ssao_quality=3, cloud_quality=2,
                    debug_overrides=dict(active=work, declared=work.copy()),
                    workload=dict(script=tool.FLIGHT, camera_samples=[dict(tick=1)], actual_ticks=1),
                    frame_samples=[row],
                    far_world=dict(frames=[dict(frame=400, effective_mode="ladder",
                                   coverage_settled=False, target_serial=1, serving_serial=1,
                                   suppressed=False, source_error=0, capture_error=0,
                                   world_epoch=1, serving_committed_generation=1,
                                   streaming={"meshing_outstanding": True},
                                   submission_refusal="None", refusal="None")]),
                    far_budget=dict(frames=[dict(timing_frame=400, tiers=[dict(
                        tier=i, draws=1, indices=6, draw_refusals=0, work=dict(uploaded=0))
                        for i in range(1, 6)])]))

    def run_ladder(self, arms, *options):
        output = io.StringIO()
        with patch.object(tool, "read_reports", return_value=iter(arms)), \
                patch.object(tool, "ladder_summary", partial(tool.ladder_summary, ticks=1)), \
                contextlib.redirect_stdout(output):
            status = tool.main(["--ladder", *options, "fixture"])
        return status, json.loads(output.getvalue())

    def test_ladder_checks_every_adapter_even_for_structural_fixtures(self):
        arms = [self.arm(off) for off in tool.ladder_order()]
        arms[-1]["gl_renderer"]["version"] = "4.6.1"
        with self.assertRaisesRegex(ValueError, "different host"):
            tool.ladder_summary(arms, ticks=1)
        del arms[-1]["gl_renderer"]
        with self.assertRaisesRegex(ValueError, "missing gl_renderer"):
            tool.ladder_summary(arms, ticks=1, allow_software_renderer=True)
        for arm in arms:
            arm["gl_renderer"] = dict(HARDWARE, renderer="D3D12 (NVIDIA GeForce RTX 4070)")
        with self.assertRaisesRegex(ValueError, "D3D12"):
            tool.ladder_summary(arms, ticks=1)
        status, summary = self.run_ladder(arms, "--allow-software-renderer")
        self.assertEqual(status, 0)
        self.assertEqual(summary["gl_renderer"], arms[0]["gl_renderer"])

    def test_ladder_cli_rejects_a_loss_on_either_clock_only_when_both_halves_lose(self):
        order = tool.ladder_order()
        lever = "shadow_reuse"
        for clock in ("cpu_submit_ms", "gpu_frame_ms"):
            for other_half in (-0.25, 0, 0.25):
                with self.subTest(clock=clock, other_half=other_half):
                    arms = [self.arm(off) for off in order]
                    first = order.index(lever)
                    arms[first]["frame_samples"][0][clock] -= 0.5
                    arms[-1 - first]["frame_samples"][0][clock] += other_half
                    status, summary = self.run_ladder(arms)
                    self.assertEqual(status, 1 if other_half < 0 else 0)
                    self.assertEqual(summary["regressions"],
                                     {lever: [clock]} if other_half < 0 else {})
                    self.assertEqual(summary["levers"][lever][clock]["band"], [-0.5, other_half])

    def test_draw_preparation_reports_measured_work_and_rejects_disabled_hits(self):
        order = tool.ladder_order()
        arms = [self.arm(off) for off in order]
        for arm in arms:
            arm.update(width=3440, height=1440)
        result = tool.ladder_summary(arms, ticks=1)
        index = order.index("draw_preparation_reuse")
        self.assertEqual((result["width"], result["height"]), (3440, 1440))
        self.assertEqual(result["runs"][0]["cpu_prepare_ms"]["mean"], 0.75)
        self.assertEqual(result["runs"][0]["draw_preparation"]["snapshots_reused"], 2)
        self.assertEqual(result["runs"][index]["draw_preparation"]["snapshots_rebuilt"], 2)
        arms[index]["draw_preparation"]["water_scans_skipped"] = 1
        with self.assertRaisesRegex(ValueError, "unexpected reuse"):
            tool.ladder_summary(arms, ticks=1)

    def test_archived_ladder_does_not_invent_preparation_counts(self):
        arms = [self.arm(off) for off in tool.ladder_order() if off != "draw_preparation_reuse"]
        for arm in arms:
            del arm["draw_preparation"]
        result = tool.ladder_summary(arms, ticks=1)
        self.assertNotIn("draw_preparation_reuse", result["levers"])
        self.assertNotIn("draw_preparation", result["runs"][0])
        arms[-1] = self.arm("")
        with self.assertRaisesRegex(ValueError, "mixed preparation"):
            tool.ladder_summary(arms, ticks=1)

    def test_ladder_mirror_and_conditional_mdi_pair(self):
        order = tool.ladder_order()
        self.assertEqual(order, order[::-1])
        self.assertEqual(order[0], "")
        singles = {a for a in order if a and "," not in a}
        self.assertEqual(singles, {"far_copy_wait", "far_pool_split", "far_flat_records",
                                   "far_visibility", "shadow_reuse", "ladder_sky_skip",
                                   "cloud_reuse", "ssao_fast_filter", "gpu_timer_poll",
                                   "draw_preparation_reuse", "far_mdi", "far_unmapped_geometry"})
        arms = [self.arm(off) for off in order]
        for off, arm in zip(order, arms, strict=True):
            if off == "far_mdi,far_flat_records":
                arm["frame_samples"][0]["cpu_submit_ms"] -= 1
        result = tool.ladder_summary(arms, ticks=1)
        self.assertEqual(result["gl_renderer"], HARDWARE)
        self.assertEqual(result["regressions"], {})
        self.assertEqual(result["levers"]["uniform/flat"]["cpu_submit_ms"]["band"], [-1, -1])
        self.assertEqual(result["levers"]["mdi/flat"]["gbuffer"]["delta"], 1)
        self.assertEqual(result["levers"]["uniform/flat"]["gbuffer"]["delta"], 0)
        self.assertEqual(result["levers"]["mdi/flat"]["matched_frames"], [1, 1])
        self.assertEqual(result["runs"][0]["present_ms"]["p95"], 5)
        self.assertEqual(result["runs"][0]["meshing_frames"], 1)
        self.assertEqual(result["runs"][0]["tiers"][5]["indices"], 6)
        for failure in ("order", "missing", "timing", "camera", "declaration", "mdi",
                        "uniform", "tier"):
            with self.subTest(failure=failure):
                arms = [self.arm(off) for off in order]
                if failure == "order":
                    arms[0], arms[1] = arms[1], arms[0]
                if failure == "tier":
                    arms[0]["far_budget"]["frames"][0]["tiers"].pop()
                if failure == "missing":
                    arms.pop()
                if failure == "timing":
                    arms[-1]["frame_samples"][0]["passes"]["gbuffer"]["ms"] = None
                if failure == "camera":
                    arms[-1]["workload"]["camera_samples"][0]["tick"] += 1
                if failure == "declaration":
                    arms[1]["debug_overrides"]["active"].clear()
                if failure == "mdi":
                    arms[0]["frame_samples"][0].update(
                        far_mdi_commands=0, far_mdi_indices=0)
                if failure == "uniform":
                    arms[order.index("far_mdi")]["frame_samples"][0].update(
                        far_mdi_commands=1, far_mdi_indices=6)
                with self.assertRaises(ValueError):
                    tool.ladder_summary(arms, ticks=1)


def sky_capture(cpu_deltas, gpu_deltas):
    report = capture()
    for runs, cpu, gpu in zip(report["rounds"], cpu_deltas, gpu_deltas, strict=True):
        for frame in runs[4]["frames"]:
            frame["sky_view_refresh"].update(cpu_ms=1 + cpu, gpu_ms=1 + gpu)
    return report


class PerfLeverReportTest(unittest.TestCase):
    def run_report(self, report, *options):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "perf-lever-timing.json"
            path.write_text(json.dumps(report), encoding="utf-8")
            output, errors = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
                status = tool.main([str(path), *options])
            return status, output.getvalue(), errors.getvalue()

    def test_cli_requires_a_complete_adapter_even_for_fixtures(self):
        report = capture()
        del report["gl_renderer"]
        for options in ([], ["--allow-software-renderer"]):
            with self.subTest(options=options):
                status, output, errors = self.run_report(report, *options)
                self.assertEqual((status, output), (2, ""))
                self.assertIn("missing gl_renderer", errors)
        for key, bad in (("vendor", ""), ("renderer", None), ("version", " "), ("software", 0)):
            with self.subTest(key=key):
                report["gl_renderer"] = dict(HARDWARE, **{key: bad})
                with self.assertRaisesRegex(ValueError, rf"gl_renderer\.{key}"):
                    tool.summarize(report, allow_software_renderer=True)

    def test_cli_software_and_translation_are_fixture_only(self):
        for renderer, software, reason in (
                ("llvmpipe (LLVM 18.1, 256 bits)", True, "software GL renderer"),
                ("Mesa LLVMpipe", False, "software GL renderer"),
                ("D3D12 (NVIDIA GeForce RTX 4070)", False, "D3D12"),
                ("D3D12 (AMD Radeon RX 6800 XT)", True, "D3D12"),
                ("Synthetic GPU", True, "software GL renderer")):
            with self.subTest(renderer=renderer, software=software):
                report = capture()
                device = dict(vendor="Mesa", renderer=renderer, version="4.5 Mesa",
                              software=software)
                report["gl_renderer"] = device
                status, output, errors = self.run_report(report)
                self.assertEqual((status, output), (2, ""))
                self.assertIn(reason, errors)
                status, output, errors = self.run_report(report, "--allow-software-renderer")
                self.assertEqual(status, 0, errors)
                self.assertEqual(json.loads(output)["gl_renderer"], device)

    def test_cli_reports_native_adapter_alongside_deltas(self):
        status, output, errors = self.run_report(capture())
        self.assertEqual(status, 0, errors)
        summary = json.loads(output)
        self.assertEqual(summary["gl_renderer"], HARDWARE)
        self.assertEqual(summary["levers"][IDS[0]]["gpu_ms"]["delta"], 0.25)

    def test_paired_run_band_and_zero_duration_delta_with_real_work(self):
        result = tool.summarize(capture())
        self.assertEqual(result["refused"], {})
        self.assertEqual(set(result["levers"]), set(IDS))
        static = result["levers"][IDS[0]]
        self.assertEqual(static["pass"], "gbuffer")
        self.assertEqual(static["cpu_ms"], dict(delta=3.5, band=[0, 7]))
        self.assertEqual(static["gpu_ms"], dict(delta=0.25, band=[0.25, 0.25]))
        self.assertEqual(result["regressions"], {})
        for lever in IDS[1:]:
            self.assertEqual(result["levers"][lever]["gpu_ms"]["delta"], 0)

    def test_cli_flags_measured_sky_cpu_loss_but_accepts_a_nonnegative_band(self):
        cpu = [-0.128, -0.122, -0.118, -0.112, -0.108, -0.103, -0.096, -0.083]
        gpu = [-0.067, -0.020, -0.010, 0.0, 0.004, 0.011, 0.020, 0.050]
        for cpu_deltas, expected in ((cpu, {IDS[3]: ["cpu_ms"]}),
                                     ([0.0, *(-delta for delta in cpu[1:])], {})):
            with self.subTest(cpu_deltas=cpu_deltas), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "sky.json"
                path.write_text(json.dumps(sky_capture(cpu_deltas, gpu)), encoding="utf-8")
                output = io.StringIO()
                with contextlib.redirect_stdout(output):
                    status = tool.main([str(path)])
                self.assertEqual(status, int(bool(expected)))
                summary = json.loads(output.getvalue())
                self.assertEqual(summary["refused"], {})
                self.assertEqual(summary["regressions"], expected)
                sky = summary["levers"][IDS[3]]
                self.assertEqual(sky["pass"], "sky_view_refresh")
                self.assertAlmostEqual(sky["gpu_ms"]["delta"], 0.002)
                self.assertAlmostEqual(sky["gpu_ms"]["band"][0], -0.067)
                self.assertAlmostEqual(sky["gpu_ms"]["band"][1], 0.050)
                if expected:
                    self.assertAlmostEqual(sky["cpu_ms"]["delta"], -0.110)
                    self.assertAlmostEqual(sky["cpu_ms"]["band"][0], -0.128)
                    self.assertAlmostEqual(sky["cpu_ms"]["band"][1], -0.083)

    def test_gpu_only_both_clocks_and_band_touching_zero(self):
        report = capture()
        for index, runs in enumerate(report["rounds"]):
            for frame in runs[1]["frames"]:
                frame["gbuffer"]["gpu_ms"] = 0.75
            for frame in runs[2]["frames"]:
                frame["water"].update(cpu_ms=0.75, gpu_ms=0.5)
            for frame in runs[3]["frames"]:
                frame["opaque_snapshot"]["cpu_ms"] = 1.0 if index == 0 else 0.75
        result = tool.summarize(report)
        self.assertEqual(result["regressions"], {
            IDS[0]: ["gpu_ms"],
            IDS[1]: ["cpu_ms", "gpu_ms"],
        })
        self.assertEqual(result["levers"][IDS[2]]["cpu_ms"]["band"], [-0.25, 0.0])

    def test_cli_checks_each_enabled_lever_even_when_the_other_clock_improves(self):
        for arm, lever in enumerate(IDS, start=1):
            for clock in ("cpu_ms", "gpu_ms"):
                with self.subTest(lever=lever, clock=clock):
                    report = capture()
                    name = tool.PASSES[lever]
                    for runs in report["rounds"]:
                        for on, off in zip(runs[0]["frames"], runs[arm]["frames"], strict=True):
                            for key in ("cpu_ms", "gpu_ms"):
                                off[name][key] = on[name][key] + (-0.25 if key == clock else 1)
                    status, output, errors = self.run_report(report)
                    self.assertEqual(status, 1, errors)
                    self.assertEqual(json.loads(output)["regressions"], {lever: [clock]})
                    # One tie makes the band touch zero despite a negative median.
                    runs = report["rounds"][-1]
                    for on, off in zip(runs[0]["frames"], runs[arm]["frames"], strict=True):
                        off[name][clock] = on[name][clock]
                    status, output, errors = self.run_report(report)
                    self.assertEqual(status, 0, errors)
                    self.assertEqual(json.loads(output)["regressions"], {})

    def test_native_float_camera_path(self):
        report = capture()
        # JSON preserves the renderer's single-precision solar times as doubles.
        for pose in report["path"]:
            pose[2], = struct.unpack("f", struct.pack("f", pose[2]))
        self.assertEqual(tool.summarize(report)["refused"], {})

    def test_no_effect_refused_even_with_large_timing_change(self):
        for i, lever in enumerate(IDS):
            with self.subTest(lever=lever):
                report = capture()
                for runs in report["rounds"]:
                    # A stale arm claims to be off but does the same work.
                    frames = runs[i + 1]["frames"]
                    for on, off in zip(runs[0]["frames"], frames):
                        for name, counters in on.items():
                            off[name].update(counters, cpu_ms=99, gpu_ms=88)
                result = tool.summarize(report)
                self.assertNotIn(lever, result["levers"])
                self.assertEqual(set(result["refused"]), {lever})
                self.assertEqual(len(result["levers"]), 3)

    def test_incomplete_or_confounded_evidence(self):
        for arm, name, key, bad in (
                (1, "gbuffer", "candidates", 60),
                (1, "gbuffer", "population", 101),
                (1, "water", "caustics_draws", 1),
                (2, "water", "caustics_draws", True),
                (3, "opaque_snapshot", "copies", -1),
                (4, "sky_view_refresh", "synchronous", 0),
                (4, "sky_view_refresh", "gpu_ms", None),
                (2, "water", "gpu_ms", float("nan")),
                (3, "opaque_snapshot", "cpu_ms", -1),
        ):
            with self.subTest(arm=arm, key=key):
                report = capture()
                report["rounds"][1][arm]["frames"][0][name][key] = bad
                result = tool.summarize(report)
                self.assertNotIn(IDS[arm - 1], result["levers"])
                self.assertIn(IDS[arm - 1], result["refused"])

    def test_missing_sky_adoption_and_missing_counter_do_not_pass(self):
        report = capture()
        report["rounds"][0][0]["frames"][1]["sky_view_refresh"]["adopted"] = 0
        del report["rounds"][3][3]["frames"][0]["opaque_snapshot"]["copies"]
        result = tool.summarize(report)
        self.assertIn(IDS[2], result["refused"])
        self.assertIn(IDS[3], result["refused"])

    def test_wrong_fixture_or_unpaired_sweep(self):
        for mutate in (lambda r: r.update(schema="unknown"), lambda r: r.update(seed=42),
                       lambda r: r["path"][1].reverse(), lambda r: r["rounds"].pop(),
                       lambda r: r["rounds"][0][2].update(off=IDS[0]),
                       lambda r: r["rounds"][1][0]["frames"].pop()):
            report = capture()
            mutate(report)
            with self.assertRaises(ValueError):
                tool.summarize(report)

    def test_cli_refuses_conflicting_counter_values(self):
        text = json.dumps(capture()).replace('"copies": 1', '"copies": 0, "copies": 1', 1)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "conflict.json"
            path.write_text(text, encoding="utf-8")
            output = io.StringIO()
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(tool.main([str(path)]), 2)
            self.assertEqual(output.getvalue(), "")

    def test_cli_fails_closed_but_keeps_independent_results(self):
        report = capture()
        report["rounds"][2][2]["frames"][3]["water"]["caustics_draws"] = 0
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "input.json"
            path.write_text(json.dumps(report), encoding="utf-8")
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                self.assertEqual(tool.main([str(path)]), 1)
            summary = json.loads(output.getvalue())
            self.assertIn(IDS[1], summary["refused"])
            self.assertNotIn(IDS[1], summary["levers"])
            self.assertIn(IDS[0], summary["levers"])


if __name__ == "__main__":
    unittest.main()
