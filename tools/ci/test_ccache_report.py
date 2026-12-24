#!/usr/bin/env python3
"""Contract tests for Windows compiler-cache cacheability and its measurement.

Issue 671: a large share of the Windows compiles were uncacheable ("could not
use precompiled header", unsupported options). The build keeps them cacheable
by disabling dependency precompiled headers and Jolt's /Zi, and by embedding
debug information with /Z7 (MSVC) or -g1 (UCRT64). These tests pin that
configuration so a later edit cannot silently make the compiles uncacheable
again, and cover the report that measures the result.
"""

from __future__ import annotations

import io
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import ccache_report as report  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
BUILD_WORKFLOW = ROOT / ".github" / "workflows" / "windows-build.yml"
SMOKE_WORKFLOW = ROOT / ".github" / "workflows" / "native-smoke.yml"

# ccache documents MSVC support for /Z7 and precompiled headers from 4.8.
MINIMUM_CCACHE = (4, 8)
PCH_SLOPPINESS = {"pch_defines", "time_macros"}
MSVC_PCH_SLOPPINESS = PCH_SLOPPINESS | {"include_file_mtime", "include_file_ctime"}

STATS_FIXTURE = (
    "cache_miss\t3\n"
    "called_for_link\t1\n"
    "could_not_use_precompiled_header\t0\n"
    "direct_cache_hit\t1\n"
    "preprocessed_cache_hit\t0\n"
    "stats_updated_timestamp\t1796490370\n"
    "unsupported_compiler_option\t0\n"
)


def job_text(workflow: str, job_id: str) -> str:
    match = re.search(rf"^  {re.escape(job_id)}:\n(.*?)(?=^  [A-Za-z0-9_-]+:\n|\Z)", workflow, re.S | re.M)
    if match is None:
        raise AssertionError(f"job {job_id} not found")
    return match.group(1)


def step_text(job: str, name: str) -> str:
    for block in re.split(r"(?m)^      - name: ", job)[1:]:
        if block.split("\n", 1)[0] == name:
            return block
    raise AssertionError(f"step {name!r} not found")


def code_only(text: str) -> str:
    """Drop whole-line comments so prose about /Zi cannot satisfy or trip a pin."""
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))


def sloppiness(text: str) -> set[str]:
    values: set[str] = set()
    for match in re.finditer(r"CCACHE_SLOPPINESS\s*[:=]\s*['\"]?([A-Za-z0-9_, ]+)", text):
        values.update(part for part in re.split(r"[,\s]+", match.group(1)) if part)
    return values


def pch_problems(code: str, required_sloppiness: set[str]) -> list[str]:
    """Precompiled headers are either off, or ccache is told how to hash them."""
    if "-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON" in code:
        return []
    missing = required_sloppiness - sloppiness(code)
    if missing:
        return [f"precompiled headers are enabled without CCACHE_SLOPPINESS {sorted(missing)}"]
    return []


def launcher_problems(code: str) -> list[str]:
    problems = []
    for language in ("C", "CXX"):
        if f"-DCMAKE_{language}_COMPILER_LAUNCHER=ccache" not in code:
            problems.append(f"{language} compiles do not go through ccache")
    return problems


def env_problems(job: str) -> list[str]:
    if not re.search(r"CCACHE_COMPILERCHECK:\s*content\b", code_only(job)):
        return ["CCACHE_COMPILERCHECK is not content"]
    return []


def report_problems(job: str, label_prefix: str) -> list[str]:
    problems = []
    reset = code_only(step_text(job, "Reset compiler cache statistics"))
    if "CCACHE_LOGFILE" not in reset or "ccache -z" not in reset:
        problems.append("the reset step must zero statistics and set CCACHE_LOGFILE")
    stats = code_only(step_text(job, "Report compiler cache statistics"))
    if "ccache -s -v" not in stats:
        problems.append("the report step lost ccache -s -v")
    # A lane may run the report from its own single-command step (the workflow-trust
    # checker only proves a setup-python interpreter call when it is the whole step).
    try:
        stats += "\n" + code_only(step_text(job, "Summarize compiler cache statistics"))
    except AssertionError:
        pass
    if not re.search(r"tools/ci/ccache_report\.py report --label \"" + re.escape(label_prefix), stats):
        problems.append("the report step does not run ccache_report.py with its lane label")
    return problems


def ccache_version_problems(job: str) -> list[str]:
    match = re.search(r"\$version = '(\d+)\.(\d+)\.(\d+)'", step_text(job, "Stage ccache"))
    if match is None:
        return ["the staged ccache version is not pinned"]
    if tuple(int(part) for part in match.groups()[:2]) < MINIMUM_CCACHE:
        return [f"staged ccache {'.'.join(match.groups())} is older than 4.8"]
    if not re.search(r"\$sha256 = '[0-9a-f]{64}'", step_text(job, "Stage ccache")):
        return ["the staged ccache archive has no pinned sha256"]
    return []


def msvc_configure_problems(code: str, *, require_report: bool = False) -> list[str]:
    problems = []
    for language in ("C", "CXX"):
        if not re.search(rf"-DCMAKE_{language}_FLAGS=/Z7\b", code.replace("'", "")):
            problems.append(f"CMAKE_{language}_FLAGS does not embed debug info with /Z7")
    if re.search(r"[-/]Z[iI]\b", code):
        problems.append("a /Zi or /ZI option reaches the MSVC compiler; ccache cannot cache it")
    if "-DGENERATE_DEBUG_SYMBOLS=OFF" not in code:
        problems.append("Jolt's GENERATE_DEBUG_SYMBOLS is not off, so Jolt adds /Zi")
    return problems + pch_problems(code, MSVC_PCH_SLOPPINESS) + launcher_problems(code)


def ucrt_configure_problems(code: str) -> list[str]:
    problems = []
    for language in ("C", "CXX"):
        if f"-DCMAKE_{language}_FLAGS=-g1" not in code:
            problems.append(f"CMAKE_{language}_FLAGS is not -g1")
    if re.search(r"-(?:g3|ggdb3|gsplit-dwarf)\b", code):
        problems.append("a debug-info option other than -g1 reaches GCC")
    return problems + pch_problems(code, PCH_SLOPPINESS) + launcher_problems(code)


class WindowsCacheContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.build = BUILD_WORKFLOW.read_text(encoding="utf-8")
        cls.smoke = SMOKE_WORKFLOW.read_text(encoding="utf-8")
        cls.msvc = job_text(cls.build, "windows-msvc")
        cls.ucrt = job_text(cls.build, "windows-ucrt64")
        cls.msvc_configure = step_text(cls.msvc, "Configure, build, and test")
        cls.ucrt_configure = step_text(cls.ucrt, "Configure")

    def test_msvc_lane_is_cacheable(self) -> None:
        self.assertEqual(msvc_configure_problems(code_only(self.msvc_configure)), [])
        self.assertEqual(env_problems(self.msvc), [])
        self.assertEqual(ccache_version_problems(self.msvc), [])

    def test_ucrt64_lane_is_cacheable(self) -> None:
        self.assertEqual(ucrt_configure_problems(code_only(self.ucrt_configure)), [])
        self.assertEqual(env_problems(self.ucrt), [])

    def test_native_smoke_lane_is_cacheable(self) -> None:
        # The smoke build shares the MSVC cache directory, so it must produce
        # compiles with the same cacheable flags.
        job = job_text(self.smoke, "smoke")
        build = code_only(step_text(job, "Build Windows client"))
        self.assertEqual(msvc_configure_problems(build), [])
        self.assertEqual(env_problems(job), [])

    def test_each_lane_reports_uncacheable_reasons(self) -> None:
        self.assertEqual(report_problems(self.msvc, "Windows / MSVC shard"), [])
        self.assertEqual(report_problems(self.ucrt, "Windows / MSYS2 UCRT64 shard"), [])

    def test_report_reads_the_counters_issue_671_targets(self) -> None:
        for name in report.WATCHED_REASONS:
            self.assertIn(name, report.UNCACHEABLE_REASONS)

    def test_pins_fail_when_the_configuration_regresses(self) -> None:
        msvc = code_only(self.msvc_configure)
        ucrt = code_only(self.ucrt_configure)
        mutations = [
            ("/Zi instead of /Z7", msvc.replace("/Z7", "/Zi"), msvc_configure_problems),
            ("PCH back on", msvc.replace("-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON", ""), msvc_configure_problems),
            ("Jolt /Zi back on", msvc.replace("-DGENERATE_DEBUG_SYMBOLS=OFF", ""), msvc_configure_problems),
            ("no MSVC launcher", msvc.replace("-DCMAKE_CXX_COMPILER_LAUNCHER=ccache", ""), msvc_configure_problems),
            ("UCRT64 PCH back on", ucrt.replace("-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON", ""), ucrt_configure_problems),
            ("UCRT64 -g3", ucrt.replace("-g1", "-g3"), ucrt_configure_problems),
        ]
        for name, text, check in mutations:
            with self.subTest(name):
                self.assertNotEqual(check(text), [])

    def test_pch_is_allowed_with_the_documented_sloppiness(self) -> None:
        msvc = code_only(self.msvc_configure).replace("-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON", "")
        sloppy = msvc + "\nCCACHE_SLOPPINESS: pch_defines,time_macros,include_file_mtime,include_file_ctime\n"
        self.assertEqual(pch_problems(sloppy, MSVC_PCH_SLOPPINESS), [])
        partial = msvc + "\nCCACHE_SLOPPINESS: pch_defines\n"
        self.assertNotEqual(pch_problems(partial, MSVC_PCH_SLOPPINESS), [])

    def test_version_and_report_pins_fail_when_removed(self) -> None:
        old = self.msvc.replace("$version = '4.14.1'", "$version = '4.7.4'")
        self.assertNotEqual(ccache_version_problems(old), [])
        no_report = self.msvc.replace("tools/ci/ccache_report.py report", "tools/ci/other.py report")
        self.assertNotEqual(report_problems(no_report, "Windows / MSVC shard"), [])
        no_log = self.ucrt.replace("CCACHE_LOGFILE", "CCACHE_OTHER")
        self.assertNotEqual(report_problems(no_log, "Windows / MSYS2 UCRT64 shard"), [])


class ReportTests(unittest.TestCase):
    def test_all_uncacheable_counters_contribute_to_the_share(self) -> None:
        # ccache 4.9.1 --show-log-stats -vv, plus source encoding from 4.14.1
        # (issue #2012). Storage/lookup counters are not compiler calls.
        reasons = (
            "autoconf_test", "bad_compiler_arguments", "called_for_link", "called_for_preprocessing",
            "compile_failed", "compiler_produced_empty_output", "compiler_produced_no_output",
            "compiler_produced_stdout", "could_not_use_modules", "could_not_use_precompiled_header",
            "disabled", "multiple_source_files", "no_input_file", "output_to_stdout", "preprocessor_error",
            "recache", "unsupported_code_directive", "unsupported_compiler_option",
            "unsupported_environment_variable", "unsupported_source_encoding", "unsupported_source_language",
        )
        for reason in reasons:
            with self.subTest(reason=reason):
                stats = f"cache_miss\t90\n{reason}\t10\nlocal_storage_hit\t1000\nremote_storage_error\t50\n"
                status, output, markdown = self.run_report(stats, None, "--fail-above")
                self.assertEqual(status, 1)
                self.assertIn("10.00%", markdown)
                self.assertIn(f"(`{reason}`) | 10", markdown)
                self.assertIn("::warning::Lane", output)
        self.assertEqual(set(report.UNCACHEABLE_REASONS), set(reasons))

    def test_errors_have_separate_accounting_in_the_total(self) -> None:
        errors = ("bad_input_file", "bad_output_file", "compiler_check_failed", "could_not_find_compiler",
                  "error_hashing_extra_file", "internal_error", "missing_cache_file", "modified_input_file")
        for error in errors:
            with self.subTest(error=error):
                summary = report.summarize({"cache_miss": 80, "called_for_link": 10, error: 10,
                                            "direct_cache_miss": 200, "remote_storage_timeout": 100})
                self.assertEqual((summary["errors"], summary["uncacheable"], summary["total"]), (10, 10, 100))
                self.assertEqual(summary["uncacheable_percent"], 10.0)
                markdown = report.render_markdown("lane", summary, None, 5.0)
                self.assertIn(f"(`{error}`) | 10", markdown)
                self.assertIn("errors: 10", markdown)
                only_error = report.summarize({error: 1})
                self.assertEqual((only_error["total"], only_error["uncacheable_percent"]), (1, 0.0))
                self.assertNotIn("No cacheable", report.render_markdown("lane", only_error, None, 5.0))

    def test_padded_process_ids_keep_options_and_pch_diagnostics(self) -> None:
        for pid in (1, 1234, 12345, 123456):
            with self.subTest(pid=pid):
                parsed = report.parse_log([
                    f"[t {pid:<5d}] Detected input file: src/a.cpp\r\n",
                    f"[t {pid:<5d}] Compiler option /Zi is unsupported\r\n",
                    f"[t {pid:<5d}] Result: could_not_use_precompiled_header\r\n",
                ])
                self.assertEqual(parsed, {"unsupported_options": {"/Zi": ["src/a.cpp"]},
                                          "pch_inputs": ["src/a.cpp"]})

    def test_early_events_resolve_within_their_invocation(self) -> None:
        parsed = report.parse_log([
            "[t 100] === CCACHE 4.14.1 STARTED =========================================",
            "[t 100] Compiler option -fdump-tree-all is unsupported",
            "[t 200] Compiler option /Zi is unsupported",
            "[t 100] Detected input file: src/a.cpp",
            "[t 100] Result: unsupported_compiler_option",
            "[t 200] Detected input file: src/b.cpp",
            "[t 100] === CCACHE 4.14.1 STARTED =========================================",
            "[t 100] Result: could_not_use_precompiled_header",
            "[t 100] Detected input file: src/c.cpp",
            "[t 100] === CCACHE 4.14.1 STARTED =========================================",
            "[t 100] Compiler option /Zi is unsupported",
            "[t 100] === CCACHE 4.14.1 STARTED =========================================",
            "[t 100] Detected input file: src/d.cpp",
            "[t 100] Compiler option /Zi is unsupported",
            "[t 300] Result: could_not_use_precompiled_header",
            "[t 300] Detected input file: src/e.cpp",
            "[t 400] Result: could_not_use_precompiled_header",
        ])
        self.assertEqual(parsed, {"unsupported_options": {
            "-fdump-tree-all": ["src/a.cpp"], "/Zi": ["src/b.cpp", "?", "src/d.cpp"]},
            "pch_inputs": ["src/c.cpp", "src/e.cpp", "?"]})
        self.assertEqual(report.parse_log(["garbage", "[t nope] ignored"]),
                         {"unsupported_options": {}, "pch_inputs": []})

    def test_live_stats_pipe_uses_explicit_utf8(self) -> None:
        result = mock.Mock(returncode=0, stdout="cache_miss\t1\n", stderr="")
        with mock.patch.object(report.subprocess, "run", return_value=result) as run:
            args = report.build_parser().parse_args(["report", "--label", "lane"])
            self.assertEqual(report._read_stats(args), result.stdout)
            self.assertEqual(run.call_args.kwargs.get("encoding"), "utf-8")
            result.returncode, result.stderr = 1, "\u00e9chec\r\n"
            with self.assertRaisesRegex(SystemExit, "\u00e9chec"):
                report._read_stats(args)

    def test_report_suite_is_registered_in_ctest_and_python_lane(self) -> None:
        import ci_paths

        self.assertEqual(ci_paths.PYTHON_TESTS.count("tools/ci/test_ccache_report.py"), 1)
        self.assertIn(("tools/ci/test_ccache_report.py",), ci_paths.python_test_commands(ROOT))
        cmake = re.sub(r"\s+", " ", (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8"))
        self.assertIn('add_test(NAME CcacheReportContract COMMAND "${Python3_EXECUTABLE}" -I -B '
                      '${CMAKE_SOURCE_DIR}/tools/ci/test_ccache_report.py)', cmake)

    def test_share_matches_the_ccache_definition(self) -> None:
        summary = report.summarize(report.parse_print_stats(STATS_FIXTURE))
        self.assertEqual((summary["hits"], summary["misses"], summary["uncacheable"], summary["total"]),
                         (1, 3, 1, 5))
        self.assertAlmostEqual(summary["uncacheable_percent"], 20.0)

    def test_parse_ignores_malformed_lines(self) -> None:
        counters = report.parse_print_stats("cache_miss\t2\nnot a counter\nbad\tvalue\n")
        self.assertEqual(counters, {"cache_miss": 2})

    def test_empty_stats_do_not_divide_by_zero(self) -> None:
        summary = report.summarize({})
        self.assertEqual(summary["uncacheable_percent"], 0.0)
        self.assertIn("No cacheable", report.render_markdown("lane", summary, None, 5.0))

    def test_log_attributes_options_and_pch_failures_by_process(self) -> None:
        log = [
            "[2026-12-05T12:08:23.1 100] Detected input file: jolt/a.cpp",
            "[2026-12-05T12:08:23.2 200] Detected input file: src/b.cpp",
            "[2026-12-05T12:08:23.3 100] Compiler option /Zi is unsupported",
            "[2026-12-05T12:08:23.4 200] Result: could_not_use_precompiled_header",
            "[2026-12-05T12:08:23.5 200] Compiler option /Zi is unsupported",
            "garbage line",
        ]
        parsed = report.parse_log(log)
        self.assertEqual(parsed["unsupported_options"], {"/Zi": ["jolt/a.cpp", "src/b.cpp"]})
        self.assertEqual(parsed["pch_inputs"], ["src/b.cpp"])

    def run_report(self, stats: str, log: str | None, *extra: str) -> tuple[int, str, str]:
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            (base / "stats.tsv").write_text(stats, encoding="utf-8")
            arguments = ["report", "--label", "Lane", "--stats-file", str(base / "stats.tsv"),
                         "--summary", str(base / "summary.md"), *extra]
            if log is not None:
                (base / "ccache.log").write_text(log, encoding="utf-8")
                arguments += ["--log", str(base / "ccache.log")]
            captured = io.StringIO()
            with redirect_stdout(captured):
                status = report.main(arguments)
            return status, captured.getvalue(), (base / "summary.md").read_text(encoding="utf-8")

    def test_log_names_the_sources_that_failed_to_preprocess(self) -> None:
        log = report.parse_log([
            "[2026-01-01T00:00:00.000000 7    ] === CCACHE 4.14.1 STARTED =========",
            "[2026-01-01T00:00:00.000001 7    ] Detected input file: src/broken.c",
            "[2026-01-01T00:00:00.000002 7    ] Result: preprocessor_error",
            "[2026-01-01T00:00:00.000003 7    ] === CCACHE 4.14.1 STARTED =========",
            "[2026-01-01T00:00:00.000004 7    ] Result: preprocessor_error",
        ])
        self.assertEqual(log["preprocessor_inputs"], ["src/broken.c", "?"])
        rendered = report.render_markdown(
            "MSVC", report.summarize({"cache_miss": 1, "preprocessor_error": 2}), log, 5.0)
        self.assertIn("Preprocessing failed: 2 calls, e.g. `src/broken.c`, `?`", rendered)

    def test_report_names_watched_reasons_and_warns_above_the_limit(self) -> None:
        stats = "cache_miss\t90\nunsupported_compiler_option\t10\n"
        log = "[t 1] Detected input file: x.cpp\n[t 1] Compiler option /Zi is unsupported\n"
        status, output, summary = self.run_report(stats, log)
        self.assertEqual(status, 0)
        self.assertIn("10.00%", summary)
        self.assertIn("(`unsupported_compiler_option`) | 10", summary)
        self.assertIn("(`could_not_use_precompiled_header`) | 0", summary)
        self.assertIn("`/Zi`: 1 calls, e.g. `x.cpp`", summary)
        self.assertIn("::warning::Lane", output)
        self.assertEqual(self.run_report(stats, log, "--fail-above")[0], 1)

    def run_cleanups(self, stats: str) -> tuple[int, str]:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "stats.tsv"
            path.write_text(stats, encoding="utf-8")
            captured = io.StringIO()
            with redirect_stdout(captured):
                status = report.main(["cleanups", "--label", "Linux / GCC shard 2/3", "--stats-file", str(path)])
            return status, captured.getvalue()

    def test_cleanups_during_the_build_warn_without_failing(self) -> None:
        # Devel shard 2/3 of run 49911303286 at the 400M cap: 85 cleanups, cache full.
        stats = ("cache_miss\t440\ndirect_cache_hit\t615\npreprocessed_cache_hit\t24\n"
                 "cleanups_performed\t85\ncache_size_kibibyte\t390300\nmax_cache_size_kibibyte\t390625\n")
        status, output = self.run_cleanups(stats)
        self.assertEqual(status, 0)
        self.assertEqual(output.count("\n"), 1)
        self.assertTrue(output.startswith("::warning::Linux / GCC shard 2/3: ccache ran 85 cleanups"), output)
        self.assertIn("(400 MB of the 400 MB cap)", output)
        self.assertIn("raise CCACHE_MAXSIZE", output)

    def test_cleanups_are_quiet_when_the_cache_never_evicted(self) -> None:
        for stats in ("cache_miss\t440\ncleanups_performed\t0\n", "cache_miss\t440\n", "", "cleanups_performed\tx\n"):
            with self.subTest(stats=stats):
                self.assertEqual(self.run_cleanups(stats), (0, ""))

    def test_report_is_quiet_below_the_limit(self) -> None:
        status, output, summary = self.run_report("cache_miss\t99\ncalled_for_link\t1\n", None, "--fail-above")
        self.assertEqual(status, 0)
        self.assertNotIn("::warning::", output)
        self.assertIn("1.00%", summary)


class ObjectIdentityTests(unittest.TestCase):
    def make_build(self, base: Path, objects: dict[str, bytes]) -> Path:
        for name, content in objects.items():
            path = base / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)
        return base

    def test_snapshot_hashes_only_objects(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base = self.make_build(Path(directory), {
                "a/jolt.obj": b"1", "a/main.o": b"2", "a/readme.txt": b"3"})
            self.assertEqual(sorted(report.snapshot_objects(base)), ["a/jolt.obj", "a/main.o"])

    def test_identical_objects_pass_and_a_difference_fails(self) -> None:
        cold = {"x/Jolt.obj": "aa", "x/rmlui.obj": "bb", "x/game.obj": "cc"}
        warm = dict(cold)
        samples = ["jolt", "rmlui", "game"]
        self.assertEqual(report.compare_objects(cold, warm, samples)["problems"], [])
        warm["x/rmlui.obj"] = "dd"
        result = report.compare_objects(cold, warm, samples)
        self.assertEqual(result["differing"], ["x/rmlui.obj"])
        self.assertTrue(result["problems"])

    def test_unmatched_sample_and_one_sided_objects_fail(self) -> None:
        cold = {"x/a.obj": "aa"}
        self.assertTrue(report.compare_objects(cold, cold, ["missing"])["problems"])
        self.assertTrue(report.compare_objects(cold, {"x/a.obj": "aa", "x/b.obj": "bb"})["problems"])
        self.assertTrue(report.compare_objects({}, {})["problems"])

    def test_commands_round_trip(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            build = self.make_build(base / "build", {"d/one.obj": b"same", "d/two.obj": b"same2"})
            with redirect_stdout(io.StringIO()):
                report.main(["snapshot", "--root", str(build), "--out", str(base / "cold.json")])
                report.main(["snapshot", "--root", str(build), "--out", str(base / "warm.json")])
            self.assertEqual(json.loads((base / "cold.json").read_text(encoding="utf-8"))["schema"], 1)
            captured = io.StringIO()
            with redirect_stdout(captured), redirect_stderr(io.StringIO()):
                status = report.main(["compare", str(base / "cold.json"), str(base / "warm.json"),
                                      "--sample", "one", "--sample", "two"])
            self.assertEqual(status, 0)
            self.assertIn("identical d/one.obj", captured.getvalue())
            (build / "d" / "two.obj").write_bytes(b"changed")
            with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                report.main(["snapshot", "--root", str(build), "--out", str(base / "warm.json")])
                status = report.main(["compare", str(base / "cold.json"), str(base / "warm.json")])
            self.assertEqual(status, 1)


if __name__ == "__main__":
    unittest.main()
