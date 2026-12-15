#!/usr/bin/env python3
"""Deterministic contracts for runtime boot cache evidence."""

import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS


ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools/perf/compare_runtime_boot.py"


def capture(state="enabled", hits=0, stores=0):
    return {
        "schema": "luminumbra.runtime_boot.v3",
        "gl_renderer": dict(vendor="Intel", renderer="Intel Xe", version="4.5", software=False),
        "shader_cache": {
            "state": state,
            "reason": "format_count_out_of_range" if state == "disabled" else "none",
            "formats": 0 if state != "enabled" else 2,
            "hits": hits, "misses": 2, "rejects": 0, "stores": stores,
            "skip_zero_length": 0, "skip_too_large": 0, "skip_short_write": 0,
            "skip_unlisted_format": 0, "skip_write_failed": 0, "skip_exception": 0,
        },
        "frame_time_ms": {"p50": 10, "p95": 20, "p99": 30},
    }


class CompareRuntimeBootTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="boot_comparison_")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def write_capture(self, role, data):
        directory = self.root / role
        directory.mkdir(exist_ok=True)
        (directory / "runtime_boot.json").write_text(json.dumps(data), encoding="utf-8")
        return directory

    def run_tool(self, *arguments):
        return subprocess.run(
            [sys.executable, "-I", "-B", str(TOOL), *map(str, arguments)],
            capture_output=True, text=True, check=False, timeout=HANG_GUARD_SECONDS, encoding="utf-8")

    def assert_invalid(self, data, problem):
        directory = self.write_capture("warm", data)
        result = self.run_tool("--warm", directory, "--json")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertEqual(len(result.stderr.splitlines()), 1)
        self.assertIn("warm capture:", result.stderr)
        self.assertIn(problem, result.stderr)

    def test_trio_passes_and_reports_cold_divided_by_warm(self):
        cold_data = capture()
        cold_data["frame_time_ms"] = {"p50": 20, "p95": 25, "p99": 100}
        cold = self.write_capture("cold", cold_data)
        fill = self.write_capture("fill", capture(stores=4))
        warm_data = capture(hits=4)
        warm = self.write_capture("warm", warm_data)
        result = self.run_tool("--cold", cold, "--fill", fill, "--warm", warm, "--json")
        self.assertEqual(result.returncode, 0, result.stderr)
        verdict = json.loads(result.stdout)
        self.assertEqual(verdict["schema"], "luminumbra.runtime_boot_comparison.v1")
        self.assertEqual(verdict["verdict"], "pass")
        self.assertEqual(verdict["refusals"], [])
        self.assertEqual(verdict["comparison"], {"p50": 2, "p95": 1.25, "p99": 3.3333})
        self.assertEqual(verdict["captures"]["warm"], {
            "gl_renderer": warm_data["gl_renderer"],
            "shader_cache": warm_data["shader_cache"],
            "frame_time_ms": warm_data["frame_time_ms"],
        })

    def test_refusals_name_causes_and_never_compare(self):
        cases = (
            ("warm", capture("disabled"), "warm_cache_inactive", "format_count_out_of_range"),
            ("warm", capture("unprobed", hits=4), "warm_cache_inactive", "state=unprobed"),
            ("warm", capture(), "warm_no_hits", "hits=0"),
            ("fill", capture(), "fill_no_stores", "stores=0"),
            ("fill", capture("disabled"), "fill_no_stores", "format_count_out_of_range"),
            ("fill", capture("unprobed"), "fill_no_stores", "state=unprobed"),
        )
        cold = self.write_capture("cold", capture())
        for role, data, code, cause in cases:
            with self.subTest(role=role, state=data["shader_cache"]["state"], code=code):
                directory = self.write_capture(role, data)
                result = self.run_tool("--cold", cold, f"--{role}", directory, "--json")
                self.assertEqual(result.returncode, 1, result.stderr)
                verdict = json.loads(result.stdout)
                self.assertEqual(verdict["verdict"], "refused")
                self.assertNotIn("comparison", verdict)
                self.assertEqual(len(verdict["refusals"]), 1)
                refusal = verdict["refusals"][0]
                self.assertEqual(set(refusal), {"role", "code", "reason"})
                self.assertEqual(refusal["role"], role)
                self.assertEqual(refusal["code"], code)
                self.assertIn(cause, refusal["reason"])
                if data["shader_cache"]["state"] != "enabled":
                    self.assertIn("state=" + data["shader_cache"]["state"], refusal["reason"])
                    self.assertIn("reason=" + data["shader_cache"]["reason"], refusal["reason"])

    def test_multiple_refusals(self):
        fill = self.write_capture("fill", capture())
        warm = self.write_capture("warm", capture())
        result = self.run_tool("--fill", fill, "--warm", warm, "--json")
        self.assertEqual(result.returncode, 1)
        self.assertEqual([item["code"] for item in json.loads(result.stdout)["refusals"]],
                         ["fill_no_stores", "warm_no_hits"])

    def test_single_roles_and_human_output(self):
        for role, data in (("cold", capture("disabled")), ("fill", capture(stores=1)),
                           ("warm", capture(hits=1))):
            with self.subTest(role=role):
                directory = self.write_capture(role, data)
                result = self.run_tool(f"--{role}", directory, "--json")
                self.assertEqual(result.returncode, 0, result.stderr)
                verdict = json.loads(result.stdout)
                self.assertNotIn("comparison", verdict)
                self.assertEqual(list(verdict["captures"]), [role])
                self.assertEqual(verdict["captures"][role]["shader_cache"], data["shader_cache"])
                human = self.run_tool(f"--{role}", directory)
                self.assertEqual(human.returncode, 0)
                self.assertEqual(len(human.stdout.splitlines()), 2)
                self.assertIn(f"{role}: state=", human.stdout)
                self.assertTrue(human.stdout.endswith("OK\n"))
        warm = self.write_capture("warm", capture("disabled"))
        human = self.run_tool("--warm", warm)
        self.assertEqual(human.returncode, 1)
        self.assertIn("REFUSED: warm capture:", human.stdout)
        self.assertIn("format_count_out_of_range", human.stdout)

    def test_zero_and_overflowing_ratios_are_null(self):
        cold_data = capture()
        cold_data["frame_time_ms"] = {"p50": 0, "p95": 1e308, "p99": 0}
        warm_data = capture(hits=1)
        warm_data["frame_time_ms"] = {"p50": 0, "p95": 1e-308, "p99": 1}
        cold = self.write_capture("cold", cold_data)
        warm = self.write_capture("warm", warm_data)
        result = self.run_tool("--cold", cold, "--warm", warm, "--json")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["comparison"],
                         {"p50": None, "p95": None, "p99": 0})

    def test_human_output_handles_all_json_reason_strings(self):
        data = capture("disabled")
        data["shader_cache"]["reason"] = "unavailable\r\n\ud800"
        directory = self.write_capture("warm", data)
        human = self.run_tool("--warm", directory)
        self.assertEqual(human.returncode, 1, human.stderr)
        self.assertEqual(len(human.stdout.splitlines()), 2)
        self.assertIn(r"\ud800", human.stdout)
        machine = self.run_tool("--warm", directory, "--json")
        self.assertEqual(machine.returncode, 1, machine.stderr)
        self.assertEqual(json.loads(machine.stdout)["captures"]["warm"]["shader_cache"],
                         data["shader_cache"])

    def test_renderer_evidence_is_required(self):
        data = capture(hits=1)
        data["gl_renderer"]["software"] = True
        self.assert_invalid(data, "software")
        del data["gl_renderer"]
        self.assert_invalid(data, "missing gl_renderer")
        data["schema"] = "luminumbra.runtime_boot.v2"
        self.assert_invalid(data, "predates gl_renderer")

    def test_invalid_schema_and_objects(self):
        data = capture()
        data["schema"] = "luminumbra.runtime_boot.v1"
        self.assert_invalid(data, "predates shader cache recording")
        data["schema"] = "unknown"
        self.assert_invalid(data, "schema must be")
        del data["schema"]
        self.assert_invalid(data, "schema must be")
        for value in (None, [], "bad", 1):
            self.assert_invalid(value, "JSON object")
        data = capture()
        del data["shader_cache"]
        self.assert_invalid(data, "shader_cache")
        for value in (None, [], "bad", 1):
            data["shader_cache"] = value
            self.assert_invalid(data, "shader_cache")

    def test_every_cache_field_is_required_and_typed(self):
        for field, value in capture()["shader_cache"].items():
            with self.subTest(field=field, missing=True):
                data = capture()
                del data["shader_cache"][field]
                self.assert_invalid(data, field)
            invalid_values = (("unknown", None, [], True) if field == "state" else
                              (None, [], 1, False) if field == "reason" else
                              (-1, True, False, 1.5, "1", None, []))
            for invalid in invalid_values:
                with self.subTest(field=field, value=invalid):
                    data = capture()
                    data["shader_cache"][field] = invalid
                    self.assert_invalid(data, "shader_cache")
            self.assertIsNotNone(value)

    def test_invalid_timings(self):
        data = capture()
        del data["frame_time_ms"]
        self.assert_invalid(data, "frame_time_ms")
        data["frame_time_ms"] = []
        self.assert_invalid(data, "frame_time_ms")
        for field in ("p50", "p95", "p99"):
            data = capture()
            del data["frame_time_ms"][field]
            self.assert_invalid(data, field)
            for invalid in (-1, True, None, "1", [], float("nan"), float("inf"), 10**400):
                with self.subTest(field=field, value=invalid):
                    data = capture()
                    data["frame_time_ms"][field] = invalid
                    self.assert_invalid(data, field)

    def test_missing_bad_and_nonregular_files(self):
        directory = self.root / "missing"
        result = self.run_tool("--warm", directory, "--json")
        self.assertEqual(result.returncode, 2)
        self.assertIn("warm capture:", result.stderr)
        directory.mkdir()
        path = directory / "runtime_boot.json"
        for payload in (b"{", b"\xff", b"[" * 2000, b'{"hits":' + b"9" * 5000 + b"}"):
            with self.subTest(payload=payload[:20]):
                path.write_bytes(payload)
                result = self.run_tool("--warm", directory, "--json")
                self.assertEqual(result.returncode, 2)
                self.assertIn("warm capture:", result.stderr)
                self.assertEqual(len(result.stderr.splitlines()), 1)
        path.unlink()
        path.mkdir()
        self.assertEqual(self.run_tool("--warm", directory).returncode, 2)

    def test_size_bound(self):
        directory = self.write_capture("warm", capture(hits=1))
        path = directory / "runtime_boot.json"
        with path.open("wb") as stream:
            stream.truncate(16 * 1024 * 1024 + 1)
        result = self.run_tool("--warm", directory)
        self.assertEqual(result.returncode, 2)
        self.assertIn("16 MiB", result.stderr)
        data = json.dumps(capture(hits=1)).encode()
        with path.open("wb") as stream:
            stream.write(data)
            stream.write(b" " * (16 * 1024 * 1024 - len(data)))
        self.assertEqual(self.run_tool("--warm", directory).returncode, 0)

    def test_fifo_is_refused_without_waiting_for_a_writer(self):
        if hasattr(os, "mkfifo"):
            directory = self.root / "fifo"
            directory.mkdir()
            os.mkfifo(directory / "runtime_boot.json")
            result = self.run_tool("--cold", directory)
            self.assertEqual(result.returncode, 2)
            self.assertIn("regular file", result.stderr)

    def test_read_errors_growth_and_descriptor_cleanup(self):
        module = runpy.run_path(str(TOOL))
        directory = self.write_capture("warm", capture(hits=1))
        loader = module["load_capture"]
        for failure in (OSError("read denied"), ValueError("closed stream")):
            with self.subTest(failure=failure):
                stream = mock.MagicMock()
                stream.__enter__.return_value = stream
                stream.read.side_effect = failure
                with mock.patch("os.fdopen", return_value=stream) as opened:
                    with self.assertRaises(type(failure)):
                        loader(directory)
                    descriptor = opened.call_args.args[0]
                    os.close(descriptor)
                stream.__exit__.assert_called_once()
        stream = mock.MagicMock()
        stream.__enter__.return_value = stream
        stream.read.return_value = b" " * (module["MAX_CAPTURE_BYTES"] + 1)
        with mock.patch("os.fdopen", return_value=stream) as opened:
            with self.assertRaisesRegex(ValueError, "16 MiB"):
                loader(directory)
            os.close(opened.call_args.args[0])
        with mock.patch("os.fstat", side_effect=OSError("stat denied")):
            with mock.patch("os.close", wraps=os.close) as closed:
                with self.assertRaisesRegex(OSError, "stat denied"):
                    loader(directory)
                closed.assert_called_once()
        with mock.patch("os.fdopen", side_effect=OSError("stream denied")):
            with mock.patch("os.close", wraps=os.close) as closed:
                with self.assertRaisesRegex(OSError, "stream denied"):
                    loader(directory)
                closed.assert_called_once()

    def test_no_roles_is_argparse_error(self):
        result = self.run_tool("--json")
        self.assertEqual(result.returncode, 2)
        self.assertIn("at least one", result.stderr)

    def test_runner_and_recorder_wiring(self):
        runner = (ROOT / "test/performance/run_runtime_boot_metrics.ps1").read_text(encoding="utf-8")
        self.assertIn('[ValidateSet("none", "fill", "warm")]', runner)
        self.assertIn('[string]$CacheRole = "none"', runner)
        self.assertIn("compare_runtime_boot.py", runner)
        self.assertIn('"--$CacheRole"', runner)
        self.assertIn("gl_renderer = $metrics.gl_renderer", runner)
        before_cache_check = runner[:runner.index("if ($CacheRole")]
        self.assertIn("$metrics.gl_renderer.renderer.StartsWith('D3D12 (', [StringComparison]::Ordinal)",
                      before_cache_check)
        self.assertIn("if ($metrics.gl_renderer.software)", before_cache_check)
        self.assertIn("shader_cache = $metrics.shader_cache", runner)
        recorder = (ROOT / "src/luminumbra_client/app/RuntimeStateRecorder.cpp").read_text(encoding="utf-8")
        self.assertIn("luminumbra.runtime_boot.v3", recorder)
        self.assertIn(r'\"shader_cache\"', recorder)
        self.assertIn("FormatSummaryJson(", recorder)
        workflow = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        self.assertIn("python tools/perf/test_compare_runtime_boot.py", workflow)

    def test_runner_normalizes_cache_role_before_building_argument(self):
        runner = (ROOT / "test/performance/run_runtime_boot_metrics.ps1").read_text(encoding="utf-8")
        runner = "\n".join(line for line in runner.splitlines() if not line.lstrip().startswith("#"))
        normalization = "$CacheRole = $CacheRole.ToLowerInvariant()"
        self.assertIn(normalization, runner)
        self.assertLess(runner.index(normalization), runner.index('"--$CacheRole"'))

    def test_runner_resolves_output_before_any_paths_or_child_arguments(self):
        runner = (ROOT / "test/performance/run_runtime_boot_metrics.ps1").read_text(encoding="utf-8")
        runner = "\n".join(line for line in runner.splitlines() if not line.lstrip().startswith("#"))
        resolution = "$OutputDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDir)"
        self.assertIn(resolution, runner)
        for use in ("New-Item -ItemType Directory -Force -Path $OutputDir",
                    "Split-Path -Parent $OutputDir", "Join-Path $OutputDir", "$arguments = @("):
            with self.subTest(use=use):
                self.assertLess(runner.index(resolution), runner.index(use))

    def test_runner_resolves_executable_and_quotes_output_for_windows_child(self):
        runner = (ROOT / "test/performance/run_runtime_boot_metrics.ps1").read_text(encoding="utf-8")
        runner = "\n".join(line for line in runner.splitlines() if not line.lstrip().startswith("#"))
        resolution = "$ExePath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ExePath)"
        self.assertIn(resolution, runner)
        for use in ("Test-Path -LiteralPath $ExePath", "-FilePath $ExePath",
                    "-WorkingDirectory (Split-Path -Parent $ExePath)"):
            self.assertLess(runner.index(resolution), runner.index(use))
        # Start-Process joins ArgumentList with spaces. Quote the directory and
        # double trailing backslashes so drive roots survive the closing quote.
        quoting = r"""$quotedOutputDir = '"' + ($OutputDir -replace '(\\+)$', '$1$1') + '"'"""
        self.assertIn(quoting, runner)
        self.assertLess(runner.index(quoting), runner.index("$arguments = @("))
        arguments = runner.split("$arguments = @(", 1)[1].split("\n)", 1)[0]
        self.assertIn("\n    $quotedOutputDir\n", arguments + "\n")

    def test_schema_and_field_order_match_cpp_literal(self):
        module = runpy.run_path(str(TOOL))
        source = (ROOT / "test/rendering/ProgramBinaryCache_test.cpp").read_text(encoding="utf-8")
        match = re.search(r'const std::string enabled_json\s*=\s*(.*?);', source, re.S)
        self.assertIsNotNone(match)
        fragments = re.findall(r'"(?:[^"\\]|\\.)*"', match.group(1))
        literal = "".join(json.loads(fragment) for fragment in fragments)
        self.assertEqual(tuple(json.loads(literal)), module["CACHE_FIELDS"])
        self.assertEqual(module["CAPTURE_SCHEMA"], capture()["schema"])
        recorder_test = (ROOT / "test/rendering/RuntimeBootShaderCache_test.cpp").read_text(encoding="utf-8")
        self.assertIn('"luminumbra.runtime_boot.v3"', recorder_test)


if __name__ == "__main__":
    unittest.main()
