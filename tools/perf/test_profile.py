#!/usr/bin/env python3
"""Tests for tools/perf/profile.py and profkit: parsers, analysis, comparison and the self-test checks.

They need no perf, no compiler and no server binary: the sampler output is a recorded `perf script`
text in testdata/profile/ (a planted-defect program and a trimmed session-host capture).
"""

import io
import json
import math
import tempfile
from contextlib import redirect_stderr, redirect_stdout
import random
import sys
import unittest
import xml.etree.ElementTree as ElementTree
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from profkit import analysis, check, clientruns, compare, frames, flame, names, perfscript, record, report, scenarios, selftest, stats, steps  # noqa: E402

DATA = HERE / "testdata" / "profile"
PLANTED_PID = 45777


def planted_document():
    systems = names.load_systems()
    profile = record.analyze_files(DATA / "planted.script.txt", DATA / "planted.steps.tsv", [], 1.0, PLANTED_PID,
                                   2_000_000, systems)
    return {"schema": "luminumbra.profile/1", "status": "evaluated", "reasons": [],
            "stamp": {"scenario": {"name": "selftest-planted", "params": {"seed": "0"}},
                      "repo": {"commit": "0123456789abcdef", "dirty": False}, "binary": {},
                      "machine": {"cpu": "test cpu"}, "load": {"cpus": 4, "machine_busy_pct": 10.0, "quiet": True}},
            "processes": [{"name": "planted", "profile": profile}]}


class SymbolNames(unittest.TestCase):
    def test_template_arguments_parameters_and_return_types_are_dropped(self):
        symbol = ("void Luminumbra::Persistence::(anonymous namespace)::CanonicalAuthorityWriter<Luminumbra::"
                  "Persistence::(anonymous namespace)::Fnv1aOutputAdapter>::sequence<std::vector<float, "
                  "std::allocator<float> >, X>(std::vector<float>&) const [clone .cold]")
        self.assertEqual(names.short_name(symbol),
                         "Luminumbra::Persistence::(anonymous)::CanonicalAuthorityWriter<>::sequence<>")

    def test_short_names_are_stable_when_shortened_again(self):
        once = names.short_name("A::(anonymous namespace)::B<int>::f<char>(int)")
        self.assertEqual(names.short_name(once), once)

    def test_operators_and_lambdas_keep_their_identity(self):
        self.assertEqual(names.short_name("bool A::B::operator()(int) const"), "A::B::operator()")
        self.assertEqual(names.short_name("A::f()::{lambda(int)#2}::operator()(int) const"), "A::f::{lambda#2}::operator()")

    def test_systems_come_from_rules_then_namespaces(self):
        systems = names.load_systems()
        self.assertEqual(names.system_of("planted::planted_slow_function", "planted", systems), "selftest-planted")
        self.assertEqual(names.system_of("Luminumbra::Physics::Step", "x", systems).split("::")[0], "Luminumbra")
        self.assertEqual(names.system_of("JPH::BodyLockInterfaceLocking::LockRead", "x", systems), "physics (Jolt)")


class PerfScript(unittest.TestCase):
    def test_planted_samples_parse_and_boilerplate_frames_are_dropped(self):
        parsed = perfscript.parse_file(DATA / "planted.script.txt", 2_000_000)
        self.assertEqual(len(parsed.samples), 59)
        self.assertEqual(parsed.lost, 0)
        self.assertEqual(parsed.malformed, 0)
        for sample in parsed.samples:
            self.assertFalse(any(frame[0].startswith(perfscript.BOILERPLATE) for frame in sample.stack))
            self.assertEqual(sample.stack[-1][0], "main")

    def test_lost_events_are_counted_and_make_the_run_untrustworthy(self):
        parsed = perfscript.parse_file(DATA / "server-gnarly.script.txt", 4_000_000)
        self.assertEqual(len(parsed.samples), 14)
        self.assertEqual(parsed.lost, 3558)
        self.assertGreater(perfscript.lost_fraction(parsed), 0.9)

    def test_garbage_is_counted_not_guessed(self):
        parsed = perfscript.parse(["server 1/1 1.5: 1000\n", "this is not a frame\n"])
        self.assertEqual(parsed.malformed, 1)


class StepMarkers(unittest.TestCase):

    def test_a_wrapping_label_on_the_same_thread_is_the_step(self):
        # A guest: `session_apply_tick` wraps `server_tick`, and one apply may retry the inner step.
        lines = []
        for n in range(10):
            lines.append(f"step\t1\t7\tserver_tick\t{n}\t{n * 100 + 10}\t{n * 100 + 20}\t5")
            lines.append(f"step\t1\t7\tsession_apply_tick\t{n}\t{n * 100}\t{n * 100 + 90}\t60")
        lines.append("step\t1\t7\tserver_tick\t99\t2000\t2010\t5")
        chosen = steps.main_steps(steps.read_markers(lines))
        self.assertEqual({step.label for step in chosen}, {"session_apply_tick"})
        # Without a wider label the busiest series stays as it was.
        host = steps.main_steps(steps.read_markers(line for line in lines if "server_tick" in line))
        self.assertEqual({step.label for step in host}, {"server_tick"})

    def test_marker_file_reads(self):
        marks = steps.read_marker_file(DATA / "planted.steps.tsv")
        self.assertEqual(len(marks), 30)
        self.assertEqual(marks[0].label, "planted_step")
        self.assertTrue(all(mark.end_ns > mark.start_ns for mark in marks))

    def test_period_of_regular_and_irregular_indices(self):
        self.assertEqual(steps.period_of([10, 20, 30, 40, 50, 60])["every"], 10)
        self.assertIsNone(steps.period_of([3, 11, 40, 52, 90, 130]))

    def test_a_torn_marker_file_does_not_stop_the_reader(self):
        lines = ["step\t1\t1\tx\t1\t100\t200\t50", "step\t1\t1\tx\t2\t2", "garbage", "step\t1\t1\tx\t3\t300\t400\t60"]
        self.assertEqual([m.index for m in steps.read_markers(lines)], [1, 3])


class Analysis(unittest.TestCase):
    def setUp(self):
        self.document = planted_document()
        self.profile = self.document["processes"][0]["profile"]

    def test_planted_functions_are_named_by_self_time(self):
        top = [item["name"] for item in self.profile["overall"]["functions_self"][:4]]
        self.assertIn("planted::planted_slow_function", top[:2])
        self.assertIn("planted::planted_periodic_hitch", top[:2])

    def test_the_hitch_is_reported_separately_from_typical_steps(self):
        block = self.profile["steps"]
        self.assertEqual(block["source"], "markers")
        self.assertEqual(block["count"], 30)
        self.assertEqual(block["slow"]["count"], 3)
        slow = max(block["slow_vs_typical"], key=lambda item: item["slow_ms_per_step"])
        typical = max(block["slow_vs_typical"], key=lambda item: item["typical_ms_per_step"])
        self.assertEqual(slow["name"], "planted::planted_periodic_hitch")
        self.assertEqual(typical["name"], "planted::planted_slow_function")
        self.assertEqual(block["slow_pattern"]["every"], 10)

    def test_slowest_steps_say_what_they_were_doing(self):
        slowest = self.profile["steps"]["slowest"]
        self.assertTrue(slowest)
        self.assertEqual(slowest[0]["top"][0]["name"], "planted::planted_periodic_hitch")

    def test_percentages_and_samples_add_up(self):
        overall = self.profile["overall"]
        self.assertAlmostEqual(sum(item["pct"] for item in overall["functions_self"]), 100.0, delta=1.0)
        inclusive = {item["name"]: item["pct"] for item in overall["functions_inclusive"]}
        self.assertAlmostEqual(inclusive["main"], 100.0, delta=0.1)

    def test_steps_are_inferred_without_markers(self):
        profile = record.analyze_files(DATA / "planted.script.txt", None, [], 1.0, None, 2_000_000,
                                       names.load_systems())
        self.assertIn(profile["steps"]["source"], ("inferred-from-sample-gaps", "none"))

    def test_without_a_sampler_marker_timing_is_still_reported(self):
        profile = record.analyze_files(None, DATA / "planted.steps.tsv", [], 1.0, None, 2_000_000, names.load_systems())
        self.assertEqual(profile["steps"]["count"], 30)
        self.assertNotIn("overall", profile)


class Rendering(unittest.TestCase):
    def test_text_names_the_hitch_for_a_reader_who_is_not_a_specialist(self):
        text = report.render_text(planted_document())
        self.assertIn("planted::planted_periodic_hitch", text)
        self.assertIn("every 10", text)
        self.assertIn("HITCH", text)

    def test_flame_graph_is_one_self_contained_valid_svg(self):
        folded = planted_document()["processes"][0]["profile"]["folded"]["all"]
        svg = flame.render(folded, "planted")
        ElementTree.fromstring(svg)
        self.assertNotIn("http://", svg.replace("http://www.w3.org/2000/svg", ""))
        self.assertNotIn("<script", svg)
        self.assertIn("planted::planted_slow_function", svg)


class HitchTiers(unittest.TestCase):
    @staticmethod
    def step(index, start_ms, cpu_ms):
        return steps.Step(1, 1, "s", index, int(start_ms * 1e6), int((start_ms + cpu_ms + 1) * 1e6), int(cpu_ms * 1e6))

    def test_a_heavy_hitch_is_split_from_ordinary_jitter(self):
        slow = [self.step(i, i * 10, 4.0) for i in (3, 5, 7)] + [self.step(i, i * 10, 600.0) for i in (10, 20, 30)]
        heavy, moderate = analysis.split_tiers(slow, "cpu")
        self.assertEqual(sorted(s.index for s in heavy), [10, 20, 30])
        self.assertEqual(sorted(s.index for s in moderate), [3, 5, 7])

    def test_similar_slow_steps_stay_one_set(self):
        slow = [self.step(i, i * 10, c) for i, c in ((1, 5.0), (2, 6.0), (3, 7.0))]
        heavy, moderate = analysis.split_tiers(slow, "cpu")
        self.assertEqual(len(heavy), 3)
        self.assertEqual(moderate, [])

    def test_period_follows_time_order_and_ignores_a_restarted_index(self):
        first = [self.step(i, i * 10, 50.0) for i in (10, 20, 30, 40)]
        second = [self.step(i, 1000 + i * 10, 50.0) for i in (10, 20, 30)]
        self.assertEqual(steps.period_of_steps(first + second)["every"], 10)

    def test_a_period_survives_unrelated_slow_steps_mixed_in(self):
        hits = [self.step(i, i * 10, 50.0) for i in range(10, 400, 10)]
        extra = [self.step(i, i * 10, 50.0) for i in (13, 77, 151, 222, 301, 333, 355, 361)]
        found = steps.period_of_steps(hits + extra)
        self.assertEqual(found["every"], 10)
        self.assertGreaterEqual(found["agreement"], 0.7)

    def test_no_period_when_gaps_disagree(self):
        slow = [self.step(i, i * 10, 50.0) for i in (1, 4, 12, 13, 31, 40)]
        self.assertIsNone(steps.period_of_steps(slow))


class DominantPathAndExclusion(unittest.TestCase):
    def test_the_heaviest_chain_is_printed_whole_when_short(self):
        folded = [["main;a;b;leaf", 90], ["main;a;other", 5], ["main;c", 5]]
        names_ = [name for name, _ in report.dominant_path(folded)]
        self.assertEqual(names_, ["main", "a", "b", "leaf"])

    def test_the_chain_stops_when_no_callee_holds_enough(self):
        folded = [["main;a", 30], ["main;b", 30], ["main;c", 40]]
        names_ = [name for name, _ in report.dominant_path(folded, floor_pct=50.0)]
        self.assertEqual(names_, ["main"])

    def test_samples_under_an_excluded_function_are_dropped_and_counted(self):
        parsed = perfscript.parse_file(DATA / "planted.script.txt", 2_000_000)
        kept, dropped = perfscript.without(parsed, ["planted::planted_slow_function"])
        self.assertGreater(dropped, 0)
        self.assertEqual(len(kept.samples) + dropped, len(parsed.samples))
        for sample in kept.samples:
            self.assertNotIn("planted::planted_slow_function", [frame[0] for frame in sample.stack])


def budget(*rules):
    return {"schema": 1, "rules": [dict(rule, scenario="selftest-planted") for rule in rules]}


class Budgets(unittest.TestCase):
    SLOW = {"id": "slow", "kind": "share", "metric": "function_inclusive", "name": "planted::planted_slow_function",
            "single": True}

    def run_check(self, rules, documents=None):
        documents = [planted_document()] if documents is None else documents
        return check.evaluate(budget(*rules), documents)

    def test_a_share_over_its_limit_fails_and_one_under_passes(self):
        red = self.run_check([dict(self.SLOW, max=10)])
        self.assertEqual(red["status"], "fail")
        self.assertEqual(check.exit_code(red), 1)
        green = self.run_check([dict(self.SLOW, max=60)])
        self.assertEqual(green["status"], "pass")
        self.assertEqual(check.exit_code(green), 0)

    def test_a_fixed_profile_turns_the_same_budget_green(self):
        rule = dict(self.SLOW, max=20)
        before = planted_document()
        after = planted_document()
        rows = after["processes"][0]["profile"]["overall"]["functions_inclusive"]
        for row in rows:
            if row["name"] == "planted::planted_slow_function":
                row["pct"] = 4.0  # the fix: the slow function is no longer the hot spot
        self.assertEqual(self.run_check([rule], [before])["status"], "fail")
        self.assertEqual(self.run_check([rule], [after])["status"], "pass")

    def test_shares_need_two_documents_unless_the_rule_allows_one(self):
        rule = dict(self.SLOW, max=60)
        del rule["single"]
        self.assertEqual(self.run_check([rule])["status"], "unevaluated")
        self.assertEqual(self.run_check([rule], [planted_document(), planted_document()])["status"], "pass")

    def test_shares_use_the_median_of_the_documents(self):
        outlier = planted_document()
        for row in outlier["processes"][0]["profile"]["overall"]["functions_inclusive"]:
            if row["name"] == "planted::planted_slow_function":
                row["pct"] = 99.0
        rule = dict(self.SLOW, max=60, min_documents=3)
        del rule["single"]
        result = self.run_check([rule], [planted_document(), planted_document(), outlier])
        self.assertEqual(result["status"], "pass")

    def test_missing_evidence_is_unevaluated_never_a_pass(self):
        unevaluated = planted_document()
        unevaluated["status"] = "unevaluated"
        unevaluated["reasons"] = ["no working perf"]
        for documents in ([], [unevaluated]):
            result = self.run_check([dict(self.SLOW, max=60)], documents)
            self.assertEqual(result["status"], "unevaluated")
            self.assertEqual(check.exit_code(result), 3)
        wrong_scenario = planted_document()
        wrong_scenario["stamp"]["scenario"]["name"] = "elsewhere"
        self.assertEqual(self.run_check([dict(self.SLOW, max=60)], [wrong_scenario])["status"], "unevaluated")

    def test_a_failure_outranks_an_unevaluated_rule(self):
        result = self.run_check([dict(self.SLOW, max=10), {"id": "w", "kind": "work", "path": "nope", "equals": 1}])
        self.assertEqual(result["status"], "fail")
        self.assertEqual(result["counts"], {"pass": 0, "fail": 1, "unevaluated": 1})

    def test_a_name_that_is_not_listed_is_zero_only_when_the_limit_can_still_be_judged(self):
        absent = {"id": "gone", "kind": "share", "metric": "function_self", "name": "planted::not_there", "single": True}
        self.assertEqual(self.run_check([dict(absent, max=50)])["status"], "pass")
        self.assertEqual(self.run_check([dict(absent, max=0.001)])["status"], "unevaluated")
        self.assertEqual(self.run_check([dict(absent, min=1)])["status"], "unevaluated")
        self.assertEqual(self.run_check([dict(absent, max=50, must_exist=True)])["status"], "unevaluated")

    def test_work_counts_are_exact_and_must_not_vary(self):
        rule = {"id": "work", "kind": "work", "path": "work.work_units", "equals": 64000}
        document = planted_document()
        document["work"] = {"work_units": 64000}
        self.assertEqual(self.run_check([rule], [document])["status"], "pass")
        document["work"] = {"work_units": 63999}
        self.assertEqual(self.run_check([rule], [document])["status"], "fail")
        other = planted_document()
        other["work"] = {"work_units": 64000}
        self.assertEqual(self.run_check([dict(rule, equals=64000)], [document, other])["status"], "fail")

    def test_step_rules_refuse_inferred_steps(self):
        rule = {"id": "hitch", "kind": "steps", "field": "slow_share_of_step_time_pct", "max": 80, "single": True}
        document = planted_document()
        self.assertEqual(self.run_check([rule], [document])["status"], "pass")
        document["processes"][0]["profile"]["steps"]["source"] = "inferred"
        self.assertEqual(self.run_check([rule], [document])["status"], "unevaluated")

    def test_a_malformed_budget_file_is_rejected_by_name(self):
        for broken, fragment in (({"schema": 2, "rules": []}, "schema"),
                                 (budget({"id": "a", "kind": "share", "max": 1}), "metric"),
                                 (budget({"id": "a", "kind": "work", "path": "x"}), "max, min or equals"),
                                 (budget({"id": "a", "kind": "work", "path": "x", "max": 1},
                                         {"id": "a", "kind": "work", "path": "x", "max": 1}), "repeated")):
            with self.assertRaises(check.BudgetError) as caught:
                check.validate(broken)
            self.assertIn(fragment, str(caught.exception))

    def test_the_shipped_budget_file_is_valid_and_names_real_scenarios(self):
        shipped = json.loads((HERE / "profile_budgets.json").read_text(encoding="utf-8"))
        rules = check.validate(shipped)
        catalogue = scenarios.load()["scenarios"]
        for rule in rules:
            self.assertIn(rule["scenario"], catalogue, rule["id"])

    def test_the_shipped_hash_budget_is_red_on_the_recorded_host_profile_and_green_without_it(self):
        shipped = json.loads((HERE / "profile_budgets.json").read_text(encoding="utf-8"))
        hash_rule = [rule for rule in shipped["rules"] if rule["id"] == "session-host-hash-share"]
        profile = record.analyze_files(DATA / "server-gnarly.script.txt", None, [], 1.0, None, 4_000_000, names.load_systems())

        def document(profile_):
            # The excerpt is trimmed (most samples were dropped on purpose), so it stands in as an evaluated profile.
            return {"schema": "luminumbra.profile/1", "status": "evaluated", "reasons": [],
                    "stamp": {"scenario": {"name": "session-host-alone"}}, "processes": [{"name": "server", "profile": profile_}]}

        red = check.evaluate({"schema": 1, "rules": hash_rule}, [document(profile), document(profile)])
        self.assertEqual(red["status"], "fail")
        fixed = json.loads(json.dumps(profile))
        for row in fixed["overall"]["functions_inclusive"]:
            if row["name"] == "Luminumbra::world::SessionPlayers::Hash":
                row["pct"] = 2.0
        green = check.evaluate({"schema": 1, "rules": hash_rule}, [document(fixed), document(fixed)])
        self.assertEqual(green["status"], "pass")

    def test_the_text_says_what_failed_and_why_it_matters(self):
        text = check.render_text(self.run_check([dict(self.SLOW, max=10, why="because")]))
        self.assertIn("FAIL", text)
        self.assertIn("why it matters: because", text)


def write_client_logs(directory: Path, count: int = 240, hitch_every: int = 12, software: bool = False) -> None:
    """A client logs/ directory with the engine's column names. SYNTHETIC: no graphics card was available to record one.

    Every frame costs about 6 ms (render submit 2.5 ms, present 2.5 ms); every `hitch_every`-th frame spends 30 ms more in foliage. The shadow pass
    is the heaviest on the GPU; a boot capture row has no attribution frame.
    """
    rng = random.Random(7)
    zones = ("sim", "stream", "render", "present", "foliage", "scatter", "rebake", "poll", "menu", "ui", "other")
    rows = ["frame,frame_ms," + ",".join(f"{z}_ms" for z in zones)]
    passes = ["frame,attribution_frame,status,pass,cpu_ms,gpu_ms", "1,,ok,shadow,0.1,0.4"]
    for frame in range(1, count + 1):
        values = {z: 0.05 for z in zones}
        values.update(sim=0.4, render=2.5 + rng.random() * 0.1, present=2.5 + rng.random() * 0.1, foliage=0.2)
        if frame % hitch_every == 0:
            values["foliage"] += 30.0
        total = sum(values.values())
        rows.append(f"{frame},{total:.3f}," + ",".join(f"{values[z]:.3f}" for z in zones))
        passes.append(f"{frame + 1},{frame},ok,shadow,0.2,{1.8 + rng.random() * 0.1:.3f}")
        passes.append(f"{frame + 1},{frame},ok,gbuffer,0.3,{0.9 + rng.random() * 0.1:.3f}")
        passes.append(f"{frame + 1},{frame},dropped,lighting,0.3,unavailable")
    (directory / "frame-attribution.csv").write_text("\n".join(rows) + "\n", encoding="utf-8")
    (directory / "pass-attribution.csv").write_text("\n".join(passes) + "\n", encoding="utf-8")
    renderer = {"vendor": "Mesa", "renderer": "llvmpipe (LLVM 17)", "software": True} if software else \
        {"vendor": "NVIDIA Corporation", "renderer": "NVIDIA GeForce (synthetic)", "version": "4.6", "software": False}
    (directory / "gpu-pass-timing.json").write_text(json.dumps({"schema": "luminumbra.gpu_pass_timing.v1", "gl_renderer": renderer}), encoding="utf-8")


def frames_document(**options):
    with tempfile.TemporaryDirectory() as directory:
        write_client_logs(Path(directory), **{k: v for k, v in options.items() if k in ("count", "hitch_every", "software")})
        capture = frames.read_logs(Path(directory))
    return frames.build_document(capture, name="client-frames", commit="abc123", build_type="Release", compiler="msvc", cpu="test",
                                 load_busy_pct=3.0, quiet=True, params={})


class ClientFrames(unittest.TestCase):
    def test_cpu_zones_and_gpu_passes_are_joined_on_the_frame_number(self):
        with tempfile.TemporaryDirectory() as directory:
            write_client_logs(Path(directory))
            capture = frames.read_logs(Path(directory))
        self.assertEqual(len(capture.frames), 240)
        first = capture.frames[0]
        self.assertAlmostEqual(first.cpu["render"], 2.55, delta=0.1)
        self.assertEqual(sorted(first.gpu), ["gbuffer", "shadow"])
        self.assertEqual(first.gpu_unavailable, {"lighting"})
        self.assertTrue(any("boot or nested" in note for note in capture.notes))

    def test_a_periodic_hitch_is_named_with_its_cause_and_period(self):
        document = frames_document()
        self.assertEqual(document["status"], "evaluated")
        steps = document["processes"][0]["profile"]["steps"]
        self.assertEqual(steps["slow"]["count"], 20)
        self.assertEqual(steps["slow_pattern"]["every"], 12)
        self.assertEqual(steps["slow_vs_typical"][0]["zone"], "cpu:foliage")
        slowest = steps["slowest"][0]
        self.assertEqual(slowest["frame"] % 12, 0)
        self.assertEqual(slowest["doing"][0]["zone"], "cpu:foliage")
        self.assertGreater(steps["wall_ms"]["p99"], 5 * steps["wall_ms"]["p50"])

    def test_the_gpu_table_ranks_passes_and_lists_unavailable_ones(self):
        profile = frames_document()["processes"][0]["profile"]["frames"]
        self.assertEqual(profile["gpu_passes"][0]["name"], "shadow")
        self.assertEqual(profile["gpu_passes_unavailable"], ["lighting"])
        self.assertAlmostEqual(sum(row["share_pct"] for row in profile["gpu_passes"]), 100.0, delta=0.1)

    def test_the_text_says_hitch_period_and_slowest_frames(self):
        text = report.render_text(frames_document())
        for fragment in ("HITCH: 20 of 240 frames", "recur every 12 frames", "cpu:foliage", "shadow", "Slowest frames:", "-> cpu:foliage 30.2 ms"):
            self.assertIn(fragment, text)

    def test_a_software_renderer_is_unevaluated_not_a_result(self):
        document = frames_document(software=True)
        self.assertEqual(document["status"], "unevaluated")
        self.assertTrue(any("software" in reason for reason in document["reasons"]))

    def test_too_few_frames_are_unevaluated(self):
        document = frames_document(count=10)
        self.assertEqual(document["status"], "unevaluated")

    def test_missing_gpu_timing_keeps_cpu_numbers_and_says_so(self):
        with tempfile.TemporaryDirectory() as directory:
            write_client_logs(Path(directory))
            (Path(directory) / "pass-attribution.csv").unlink()
            capture = frames.read_logs(Path(directory))
        document = frames.build_document(capture, name="x", commit=None, build_type=None, compiler=None, cpu=None,
                                         load_busy_pct=None, quiet=None, params={})
        self.assertTrue(any("GPU pass times are not part" in reason for reason in document["reasons"]))
        self.assertIn("GPU time per pass: not available", report.render_text(document))
        self.assertIn("NOT recorded", report.render_text(document))

    def test_a_missing_frame_file_is_an_error_naming_the_flag(self):
        with tempfile.TemporaryDirectory() as directory, self.assertRaises(frames.FramesError) as caught:
            frames.read_logs(Path(directory))
        self.assertIn("--frame-attribution-csv", str(caught.exception))

    def test_benchmark_v3_rows_become_frames(self):
        rows = [{"frame": 60 + i, "frame_wall_ms": 8.0 + (40.0 if i % 10 == 9 else 0.0), "cpu_submit_ms": 3.0, "present_ms": 4.0,
                 "gpu_frame_ms": 6.0, "passes": {"shadow": {"issued": True, "ms": 2.0}, "ssao": {"issued": False, "ms": None},
                                                 "water": {"issued": True, "ms": None}}} for i in range(100)]
        report_json = {"schema": "luminumbra.render_benchmark.v3", "frame_samples": rows,
                       "gl_renderer": {"vendor": "NVIDIA", "renderer": "RTX (synthetic)", "software": False}}
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "b.json"
            path.write_text(json.dumps(report_json), encoding="utf-8")
            capture = frames.read_benchmark(path)
        self.assertEqual(len(capture.frames), 100)
        self.assertEqual(capture.frames[0].gpu, {"shadow": 2.0})
        self.assertEqual(capture.frames[0].gpu_unavailable, {"water"})
        document = frames.build_document(capture, name="b", commit=None, build_type=None, compiler=None, cpu=None,
                                         load_busy_pct=None, quiet=None, params={})
        steps = document["processes"][0]["profile"]["steps"]
        self.assertEqual(steps["slow_pattern"]["every"], 10)
        self.assertEqual(steps["slow_vs_typical"][0]["zone"], "cpu:other")

    def test_a_v2_benchmark_without_frame_rows_is_refused_with_the_fix(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "b.json"
            path.write_text(json.dumps({"schema": "luminumbra.render_benchmark.v2", "avg": {}}), encoding="utf-8")
            with self.assertRaises(frames.FramesError) as caught:
                frames.read_benchmark(path)
        self.assertIn("--render-benchmark-schema v3", str(caught.exception))

    def test_the_repository_v3_fixture_reads(self):
        capture = frames.read_benchmark(HERE / "fixtures" / "adapter-mismatch.v3.json")
        self.assertEqual(len(capture.frames), 4)
        self.assertEqual(frames.build_document(capture, name="f", commit=None, build_type=None, compiler=None, cpu=None,
                                               load_busy_pct=None, quiet=None, params={})["status"], "unevaluated")

    def test_budgets_apply_to_client_frames_too(self):
        document = frames_document()
        rules = [{"id": "hitch", "scenario": "client-frames", "kind": "steps", "field": "slow_share_of_step_time_pct", "max": 20, "single": True},
                 {"id": "render", "scenario": "client-frames", "kind": "share", "metric": "function_self", "name": "cpu:render", "min": 5,
                  "single": True},
                 {"id": "frames", "scenario": "client-frames", "kind": "work", "path": "work.frames", "equals": 240}]
        result = check.evaluate({"schema": 1, "rules": rules}, [document])
        by_id = {item["id"]: item["status"] for item in result["results"]}
        self.assertEqual(by_id, {"hitch": "fail", "render": "pass", "frames": "pass"})

    def test_flame_graphs_cover_cpu_slow_frames_and_gpu(self):
        with tempfile.TemporaryDirectory() as directory:
            written = report.write_flames(frames_document(), Path(directory))
            names_ = sorted(path.name for path in written)
            for path in written:
                ElementTree.fromstring(path.read_text(encoding="utf-8"))
        self.assertEqual(names_, ["client.flame.gpu.svg", "client.flame.slow.svg", "client.flame.svg"])


class ClientRuns(unittest.TestCase):
    def test_every_recipe_prints_a_hidden_window_run_and_never_help(self):
        catalogue = scenarios.load()
        self.assertGreaterEqual(len(clientruns.recipes(catalogue)), 3)
        for name in clientruns.recipes(catalogue):
            text = clientruns.powershell(catalogue, name, {})
            self.assertIn("--hidden-window", text, name)
            self.assertNotIn("--help", text, name)
            self.assertNotIn("{", text.replace("${", "").replace("{ throw", "").replace("{ $_", "").replace("{ $", ""), name)

    def test_the_continuous_run_asks_for_both_csv_writers_and_the_walk(self):
        text = clientruns.powershell(scenarios.load(), "client-frames-fly", {"seconds": "90"})
        for flag in ("--profile-fly 90", "--frame-attribution-csv", "--gpu-pass-timing", "--auto-create-world", "--auto-enter-world"):
            self.assertIn(flag, text)

    def test_a_parameter_the_recipe_lacks_is_refused(self):
        with self.assertRaises(scenarios.ScenarioError):
            clientruns.powershell(scenarios.load(), "client-frames-fly", {"nope": "1"})

    def test_the_command_line_tool_prints_and_reads(self):
        from profile import main  # noqa: PLC0415 (path inserted above)
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            self.assertEqual(main(["frames", "--print-commands", "client-frames-fly"]), 0)
        self.assertIn("--hidden-window", out.getvalue())
        with tempfile.TemporaryDirectory() as directory:
            write_client_logs(Path(directory))
            out = io.StringIO()
            with redirect_stdout(out):
                code = main(["frames", "--logs", directory, "--out-dir", str(Path(directory) / "out"), "--quiet", "--load-busy-pct", "2"])
            self.assertEqual(code, 0)
            self.assertTrue((Path(directory) / "out" / "profile.json").is_file())
        self.assertIn("HITCH", out.getvalue())


class Scenarios(unittest.TestCase):
    def test_every_catalogue_scenario_expands_with_no_placeholder_left(self):
        catalogue = scenarios.load()
        for name in catalogue["scenarios"]:
            probe = scenarios.expand(catalogue, name, {}, {"port": "1", "source": "/src"})
            context = {"port": "1", "source": "/src"}
            for process in probe["processes"]:
                context[f"root:{process['name']}"] = "/r/" + process["name"]
                context[f"artifact:{process['name']}"] = "/a/" + process["name"] + ".json"
            expanded = scenarios.expand(catalogue, name, {}, context)
            for process in expanded["processes"]:
                self.assertFalse(any("{" in argument for argument in process["args"]), (name, process["args"]))

    def test_unknown_names_and_parameters_are_refused(self):
        catalogue = scenarios.load()
        with self.assertRaises(scenarios.ScenarioError):
            scenarios.expand(catalogue, "no-such-scenario", {}, {})
        with self.assertRaises(scenarios.ScenarioError):
            scenarios.expand(catalogue, "headless-world", {"nope": "1"}, {})
        with self.assertRaises(scenarios.ScenarioError):
            scenarios.parse_params(["missing-equals"])

    def test_a_scenario_is_a_few_lines_of_data(self):
        catalogue = {"defaults": {"frequency_hz": 99, "timeout_s": 5},
                     "scenarios": {"tiny": {"description": "d", "binary": "server", "params": {"n": 3},
                                            "work": {}, "processes": [{"name": "p", "args": ["--n", "{n}"]}]}}}
        self.assertEqual(scenarios.expand(catalogue, "tiny", {"n": "7"}, {})["processes"][0]["args"], ["--n", "7"])


class Statistics(unittest.TestCase):
    def test_nearest_rank_percentiles(self):
        values = list(range(1, 101))
        self.assertEqual(stats.percentile(values, 0.5), 50)
        self.assertEqual(stats.percentile(values, 0.99), 99)
        self.assertEqual(stats.percentile([], 0.5), 0.0)

    def test_sign_test_is_exact(self):
        self.assertAlmostEqual(stats.sign_test_p(8, 0), 2 / 256)
        self.assertEqual(stats.sign_test_p(4, 4), 1.0)


def noisy(base, spread, count, seed):
    rng = random.Random(seed)
    return [base * (1 + rng.gauss(0, spread)) for _ in range(count)]


class Comparison(unittest.TestCase):
    def test_equal_builds_are_reported_as_noise_with_the_detection_limit(self):
        first = noisy(10.0, 0.02, 8, 1)
        second = [value * (1 + random.Random(i).gauss(0, 0.02)) for i, value in enumerate(first)]
        result = compare.summarise(first, second)
        self.assertEqual(result["verdict"], "noise")
        self.assertLess(result["smallest_detectable_pct"], 5.0)

    def test_a_ten_percent_slowdown_is_real_when_the_spread_allows(self):
        first = noisy(10.0, 0.02, 8, 2)
        second = [value * 1.10 * (1 + random.Random(i).gauss(0, 0.02)) for i, value in enumerate(first)]
        result = compare.summarise(first, second)
        self.assertEqual(result["verdict"], "real")
        self.assertTrue(8 <= result["change_pct"] <= 12, result)
        self.assertGreater(result["interval_pct"][0], 0)

    def test_a_speedup_is_reported_as_faster(self):
        first = noisy(10.0, 0.01, 8, 3)
        second = [value * 0.8 for value in first]
        result = compare.summarise(first, second)
        self.assertEqual(result["verdict"], "real")
        self.assertIn("faster", result["sentence"])

    def test_a_noisy_machine_is_never_called_equal(self):
        result = compare.summarise(noisy(10.0, 0.3, 8, 4), noisy(10.0, 0.3, 8, 5))
        self.assertEqual(result["verdict"], "not-enough-data")
        self.assertGreater(result["smallest_detectable_pct"], 10.0)

    def test_too_few_pairs_give_no_verdict(self):
        result = compare.summarise([10, 10, 10], [20, 20, 20])
        self.assertEqual(result["verdict"], "not-enough-data")
        self.assertEqual(compare.summarise([], [])["verdict"], "not-enough-data")

    def test_the_same_data_gives_the_same_answer(self):
        first, second = noisy(10.0, 0.05, 8, 6), noisy(10.5, 0.05, 8, 7)
        self.assertEqual(compare.summarise(first, second), compare.summarise(first, second))

    def test_detection_limit_shrinks_with_more_pairs(self):
        logs = [math.log(1 + 0.02 * ((-1) ** i)) for i in range(8)]
        self.assertLess(compare.minimum_detectable(logs * 4), compare.minimum_detectable(logs))

    def test_alternating_order_balances_the_builds(self):
        order = []

        def run_one(label, index):
            order.append(label)
            return {"processes": [{"name": "p", "rusage": {"user_s": 1.0, "system_s": 0.0}, "returncode": 0}], "work": {}}
        compare.run_pairs(4, run_one)
        self.assertEqual(order, ["A", "B", "B", "A", "A", "B", "B", "A"])

    def test_measures_prefer_step_cpu_time_and_fall_back_to_process_cpu(self):
        with_steps = {"processes": [{"name": "p", "rusage": {"user_s": 2.0, "system_s": 0.5}, "returncode": 0,
                                     "steps": {"cpu_ms": {"count": 10, "mean": 4.0}}}], "work": {"steps": 10}}
        self.assertEqual(compare.run_measures(with_steps)["primary"], 4.0)
        without = {"processes": [{"name": "p", "rusage": {"user_s": 2.0, "system_s": 0.5}, "returncode": 0}],
                   "work": {"steps": 10}}
        measured = compare.run_measures(without)
        self.assertAlmostEqual(measured["primary"], 250.0)
        self.assertIn("start-up", measured["primary_name"])


class SelfTestChecks(unittest.TestCase):
    def test_naming_checks_pass_on_the_recorded_planted_profile(self):
        results = selftest.check_naming(planted_document())
        failed = [item for item in results if item["result"] != "PASS"]
        # 30 steps are too few for the 37 % share bound to be exact; every other check must pass.
        self.assertTrue(all("holds about" in item["check"] for item in failed), failed)

    def test_naming_checks_fail_when_the_wrong_function_is_on_top(self):
        document = planted_document()
        block = document["processes"][0]["profile"]["steps"]
        for item in block["slow_vs_typical"]:
            if item["name"].endswith("hitch"):
                item["name"] = "planted::something_else"
        self.assertTrue(any(item["result"] == "FAIL" for item in selftest.check_naming(document)))

    def test_equal_check_never_accepts_a_claimed_difference(self):
        self.assertEqual(selftest.check_equal({"verdict": "real", "sentence": "x"})["result"], "FAIL")
        self.assertEqual(selftest.check_equal({"verdict": "noise", "sentence": "x"})["result"], "PASS")
        self.assertEqual(selftest.check_equal({"verdict": "not-enough-data", "sentence": "x"})["result"],
                         "INCONCLUSIVE")

    def test_slowdown_check_distinguishes_detected_missed_and_undetectable(self):
        detected = {"verdict": "real", "change_pct": 9.5, "interval_pct": [8.0, 11.0], "sentence": "x"}
        self.assertEqual(selftest.check_slowdown(detected)["result"], "PASS")
        wrong = {"verdict": "real", "change_pct": 40.0, "interval_pct": [35.0, 45.0], "sentence": "x"}
        self.assertEqual(selftest.check_slowdown(wrong)["result"], "FAIL")
        missed = {"verdict": "noise", "smallest_detectable_pct": 1.0, "sentence": "x"}
        self.assertEqual(selftest.check_slowdown(missed)["result"], "FAIL")
        blind = {"verdict": "not-enough-data", "smallest_detectable_pct": 30.0, "sentence": "x"}
        self.assertEqual(selftest.check_slowdown(blind)["result"], "INCONCLUSIVE")


class ProfilerAvailability(unittest.TestCase):
    def test_a_missing_profiler_is_unevaluated_not_a_pass(self):
        found = record.environment.find_perf("/nonexistent/perf")
        self.assertIsNone(found["path"])
        self.assertTrue(found["tried"])


if __name__ == "__main__":
    unittest.main()
