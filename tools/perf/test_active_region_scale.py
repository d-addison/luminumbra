#!/usr/bin/env python3
"""Report/capture contracts, including an optional real benchmark integration."""

from __future__ import annotations

import argparse
import contextlib
import io
import runpy
import json
from pathlib import Path
import subprocess
import re
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import active_region_scale as scale


SOURCE_SUFFIXES = {".h", ".hpp", ".cpp", ".cc", ".inl"}


def seam_candidates(root, needles):
    """Source files under src/, tools/ and test/ that may contain any needle.

    Reading every source file costs seconds on a loaded Windows runner, so let
    git grep narrow the set (tracked and untracked files alike). Without a git
    work tree, fall back to walking the three directories.
    """
    command = ["git", "-C", str(root), "grep", "--untracked", "-l", "-F"]
    for needle in needles:
        command += ["-e", needle]
    # Restrict before reading: report fixtures, assets and Python tooling cannot
    # be C++ seam users. The fallback applies the same suffix filter.
    command += ["--", *(f":(glob){top}/**/*{suffix}"
                        for top in ("src", "tools", "test")
                        for suffix in sorted(SOURCE_SUFFIXES))]
    try:
        listed = subprocess.run(command, capture_output=True, text=True, check=False)
    except OSError:
        listed = None
    if listed is not None and listed.returncode in (0, 1):
        paths = (root / line for line in listed.stdout.splitlines() if line)
    else:
        paths = (path for top in ("src", "tools", "test") for path in (root / top).rglob("*"))
    return sorted(path for path in paths if path.suffix in SOURCE_SUFFIXES and path.is_file())


def identity():
    return {"revision": "a" * 40, "source_dirty": False, "binary_sha256": "b" * 64,
            "fixture_hash": "c" * 64, "recipe": scale.RECIPE}


def sample(records=8, chunks=4):
    ledger = dict.fromkeys(scale.LEDGER_COUNTS, 0)
    ledger.update(records=records, populated_records=(records + 1) // 2,
                  empty_unowned_records=records // 2, encoded_bytes=1024,
                  record_value_bytes=records * 104, digest="1234567890abcdef", elapsed_ms=1.)
    saved = dict.fromkeys(scale.SAVE_COUNTS, 0)
    saved.update(chunks=chunks, payload_value_bytes=chunks * 19664,
                 ledger_records=records, ledger_encoded_bytes=1024, elapsed_ms=2.)
    return {"schema": "luminumbra.active_region_scale_samples.v1",
            "records_requested": records, "chunks_requested": chunks,
            "scheduler": {phase: ledger.copy() for phase in scale.SCHEDULER},
            "saves": {phase: saved.copy() for phase in scale.SAVES}}


def runs():
    return [{"identity": identity(), "records": size, "repeat": repeat, "sample": sample(size)}
            for size in (8, 32) for repeat in range(2)]


class ActiveRegionScaleReportContract(unittest.TestCase):
    def test_prepared_indexed_writers_use_the_transaction_ancestor_scope(self):
        root = Path(__file__).resolve().parents[2]
        source = (root / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(
            encoding="utf-8")
        writer = source.split("bool WorldSaveService::PreparedWorldWrite::publish(", 1)[1]
        self.assertRegex(writer, r"std::optional<detail::AncestorFlushBatch> directory_flushes;\s*"
                         r"if \(!scope.engaged\(\)\)\s*"
                         r"directory_flushes.emplace\(prepared->save_dir\);")

    def test_windows_buffered_writes_keep_explicit_durability_barriers(self):
        root = Path(__file__).resolve().parents[2]
        source = (root / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(
            encoding="utf-8")
        staging = source.split("class StagingFile {", 1)[1].split("class LedgerStaging", 1)[0]
        temporary = source.split("bool WriteDurableRegionTemp(", 1)[1].split(
            "bool ReplaceRegionFileAtomically(", 1)[0]
        journal = source.split("bool WorldSaveService::append_journal_record(", 1)[1].split(
            "bool WorldSaveService::", 1)[0]
        for writer in (staging, temporary, journal):
            self.assertNotIn("FILE_FLAG_WRITE_THROUGH", writer)
            self.assertIn("Detail::FlushSavedFile(", writer)
        self.assertIn("return append(bytes) && flush();", staging)
        self.assertIn('write_bytes(record.data(), record.size() - 1) && flush()', journal)
        self.assertIn('write_bytes("\\n", 1) && flush()', journal)
        self.assertEqual(source.count("MOVEFILE_WRITE_THROUGH"), 2)

    def test_non_durable_save_seam_is_benchmark_only(self):
        # Shipping persistence must never skip durability barriers: only the
        # benchmark may establish the fixture scope, and only persistence may
        # read the process-wide switch.
        root = Path(__file__).resolve().parents[2]
        allowed_scope = {"src/luminumbra_common/persistence/DurabilityDiagnostics.h",
                         "tools/active_regions_bench.cpp"}
        allowed_switch = {"src/luminumbra_common/persistence/DurabilityDiagnostics.h",
                          "src/luminumbra_common/persistence/SaveTransaction.cpp"}
        scope_users, switch_users = set(), set()
        for path in seam_candidates(root, ("ScopedNonDurableSavesForTesting",
                                           "DurabilityBarriersEnabled")):
            text = path.read_text(encoding="utf-8", errors="replace")
            relative = path.relative_to(root).as_posix()
            if "ScopedNonDurableSavesForTesting" in text:
                scope_users.add(relative)
            if "DurabilityBarriersEnabled" in text:
                switch_users.add(relative)
        self.assertEqual(scope_users, allowed_scope)
        self.assertEqual(switch_users, allowed_switch)

    def test_benchmark_capture_is_registered(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('if(TARGET luminumbra_active_regions_bench)', cmake)
        self.assertIn('add_test(NAME ActiveRegionScaleProducerContract', cmake)
        self.assertIn('"${CMAKE_SOURCE_DIR}/tools/perf/test_active_region_scale.py"\n'
                      '            --binary "$<TARGET_FILE:luminumbra_active_regions_bench>" --records 1)', cmake)
        tools = (root / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('if(LUMINUMBRA_BUILD_TOOLS OR BUILD_TESTING)', tools)
        self.assertIn('    add_executable(luminumbra_active_regions_bench active_regions_bench.cpp)', tools)

    def test_producer_registrations_partition_the_matrix_and_preserve_repeats(self):
        cmake = (Path(__file__).resolve().parents[2] / "test/CMakeLists.txt").read_text(encoding="utf-8")
        entries = re.findall(r'add_test\(NAME (ActiveRegionScaleProducerContract\w*)\s+'
                             r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B '
                             r'"\$\{CMAKE_SOURCE_DIR\}/tools/perf/test_active_region_scale.py"\s+'
                             r'--binary "\$<TARGET_FILE:luminumbra_active_regions_bench>" --records ([18])\)', cmake)
        self.assertCountEqual(entries, [("ActiveRegionScaleProducerContract", "1"),
                                        ("ActiveRegionScaleProducerContract_records_8", "8")])
        self.assertEqual(len(re.findall(r'add_test\(NAME ActiveRegionScaleProducerContract\w*\s', cmake)), 2)
        for selected in (None, 1, 8):
            launches = []
            def producer(command, **options):
                records = int(command[command.index("--records") + 1])
                work = Path(command[command.index("--work-dir") + 1])
                work.mkdir()
                launches.append(records)
                self.assertEqual(command[command.index("--chunks") + 1], "1")
                self.assertEqual(command[command.index("--durable") + 1], "false")
                fixture = sample(records, 1)
                fixture["durable"] = False
                fixture["durability"] = {
                    phase: {"file_flushes": 1, "directory_flushes": 0,
                            "write_through_moves": 0, "skipped_barriers": 1}
                    for phase in ("create_world", *scale.SAVES)}
                return subprocess.CompletedProcess(command, 0, json.dumps(fixture))
            with mock.patch.object(scale, "measurement_identity", return_value=identity()), \
                    mock.patch.object(scale.subprocess, "run", side_effect=producer):
                benchmark_capture(Path("producer"), selected)
            self.assertEqual(launches, [size for size in ((1, 8) if selected is None else (selected,))
                                       for _ in range(2)])

    def test_producer_record_selector_refuses_unknown_empty_and_partial_arguments(self):
        for arguments in (("--records", "0"), ("--records", "2"),
                          ("--records", ""), ("--records", "unknown"), ("--records",)):
            with self.subTest(arguments=arguments), \
                    mock.patch.object(sys, "argv", [__file__, "--binary", "producer", *arguments]), \
                    mock.patch.object(scale, "capture") as launch, \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as refused:
                runpy.run_path(__file__, run_name="__main__")
            self.assertEqual(refused.exception.code, 2)
            launch.assert_not_called()

    def test_producer_workload_is_bounded_and_non_durable(self):
        # Inspect the real harness call, independently of its workload constants.
        # A contract must retain both record sizes and reproducibility repeats,
        # without paying storage flush latency on a shared CI host.
        for selected, sizes in ((None, [1, 8]), (1, [1]), (8, [8])):
            with self.subTest(records=selected), \
                    mock.patch.object(scale, "capture", side_effect=RuntimeError("inspected")) as capture, \
                    self.assertRaisesRegex(RuntimeError, "inspected"):
                benchmark_capture(Path("producer"), selected)
            self.assertEqual(capture.call_args.args[3:6], (sizes, 1, 2))
            self.assertEqual(capture.call_args.kwargs, {"durable": False})

    def test_perf_cli_retains_full_durable_workload(self):
        with mock.patch.object(sys, "argv", ["active_region_scale.py", "--binary", "producer",
                                            "--evidence-dir", "evidence"]), \
                mock.patch.object(scale, "capture") as capture:
            self.assertEqual(scale.main(), 0)
        self.assertEqual(capture.call_args.args[3:], ([8, 32], 4, 3))
        self.assertEqual(capture.call_args.kwargs, {})

    def test_capture_durability_is_explicit_and_must_match_the_producer(self):
        for requested in (True, False):
            for produced in (True, False):
                with self.subTest(requested=requested, produced=produced), \
                        tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    fixture = sample()
                    fixture["durable"] = produced
                    completed = SimpleNamespace(stdout=json.dumps(fixture))
                    with mock.patch.object(scale, "measurement_identity", return_value=identity()), \
                            mock.patch.object(scale.subprocess, "run", return_value=completed) as launch:
                        if requested == produced:
                            report = scale.capture(root / "bench", root / "source", root / "evidence",
                                                   [8], 4, 1, durable=requested)
                            self.assertIs(report["durable"], requested)
                        else:
                            with self.assertRaisesRegex(ValueError, "durability mode mismatch"):
                                scale.capture(root / "bench", root / "source", root / "evidence",
                                              [8], 4, 1, durable=requested)
                            self.assertFalse((root / "evidence/report.json").exists())
                    command = launch.call_args.args[0]
                    if requested:
                        self.assertNotIn("--durable", command)
                    else:
                        self.assertEqual(command[-2:], ["--durable", "false"])

    def test_report_refuses_mixed_or_invalid_durability_modes(self):
        for invalid in (None, 0, 1, "false"):
            rows = runs()
            rows[0]["sample"]["durable"] = invalid
            with self.subTest(durable=invalid), self.assertRaisesRegex(ValueError, "durability mode"):
                self.report(rows)
        rows = runs()
        rows[0]["sample"]["durable"] = False
        with self.assertRaisesRegex(ValueError, "mixed sample durability modes"):
            self.report(rows)

    def report(self, rows):
        return scale.build_report(rows, [8, 32], 4, 2)

    def test_complete_report_is_order_independent_and_preserves_counts(self):
        rows = runs()
        rows[1]["sample"]["scheduler"]["cold"]["elapsed_ms"] = 3.
        rows[1]["sample"]["saves"]["sparse_edit"]["clean_siblings_serialized"] = 1
        report = self.report(rows)
        self.assertEqual(report, self.report(list(reversed(rows))))
        self.assertEqual(len(report["summaries"]), 18)
        self.assertEqual(report["summaries"][0]["elapsed_ms"],
                         {"p50": 2., "p95": 2.9, "p99": 2.98, "maximum": 3.})
        self.assertEqual(report["summaries"][0]["observations"]["records"], [8, 8])
        self.assertEqual(report["summaries"][8]["observations"]["clean_siblings_serialized"], [0, 1])
        json.dumps(report, allow_nan=False)

    def test_identity_mismatch_refuses_every_identity_field(self):
        for key in scale.IDENTITY_KEYS:
            rows = runs()
            replacement = {"revision": "d" * 40, "source_dirty": True,
                           "binary_sha256": "d" * 64, "fixture_hash": "d" * 64,
                           "recipe": "unsupported"}[key]
            rows[-1]["identity"][key] = replacement
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "identity"):
                self.report(rows)

    def test_missing_and_duplicate_samples_refuse(self):
        rows = runs()
        for invalid in ([], rows[:-1], rows + rows[:1], rows[:3] + rows[:1]):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                self.report(invalid)
        for group, phases in (("scheduler", scale.SCHEDULER), ("saves", scale.SAVES)):
            for phase in phases:
                rows = runs()
                del rows[0]["sample"][group][phase]
                with self.subTest(phase=phase), self.assertRaisesRegex(ValueError, "sample"):
                    self.report(rows)

    def test_scheduler_counts_and_digests_must_reproduce_but_times_are_observational(self):
        for key in (*scale.LEDGER_COUNTS, "digest"):
            rows = runs()
            row = rows[1]["sample"]["scheduler"]["cold"]
            row[key] = "a" * 16 if key == "digest" else row[key] + 1
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.report(rows)

    def test_malformed_inputs_refuse(self):
        mutations = (("elapsed_ms", True), ("elapsed_ms", float("nan")),
                     ("elapsed_ms", float("inf")), ("elapsed_ms", -1),
                     ("elapsed_ms", 10**1000), ("records", False), ("records", -1),
                     ("records", 2**64), ("digest", "wrong"), ("populated_records", 0))
        for key, value in mutations:
            rows = runs()
            rows[0]["sample"]["scheduler"]["warm"][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                self.report(rows)
        for invalid in (None, {}, [], True):
            rows = runs()
            rows[0]["sample"] = invalid
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                self.report(rows)
        rows = runs()
        rows[0]["sample"]["saves"]["first"]["chunks"] = 0
        with self.assertRaisesRegex(ValueError, "payload"):
            self.report(rows)
        for key in scale.IDENTITY_KEYS:
            rows = runs()
            del rows[0]["identity"][key]
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "identity"):
                self.report(rows)

    def test_invalid_matrix_refuses_before_creating_evidence(self):
        matrices = (([], 4, 2), ([0], 4, 2), ([True], 4, 2),
                    ([scale.MAX_RECORDS + 1], 4, 2), ([8, 8], 4, 2),
                    ([8], 0, 2), ([8], scale.MAX_CHUNKS + 1, 2),
                    ([8], 4, 0), ([8], 4, 33), (list(range(1, 17)), 4, 32))
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            for sizes, chunks, repeats in matrices:
                with self.subTest(sizes=sizes, chunks=chunks, repeats=repeats), \
                        mock.patch.object(scale, "measurement_identity") as measure, \
                        self.assertRaisesRegex(ValueError, "matrix"):
                    scale.capture(path / "binary", path, path / "evidence", sizes, chunks, repeats)
                measure.assert_not_called()
                self.assertFalse((path / "evidence").exists())

    def test_generated_untracked_outputs_do_not_change_measurement_identity(self):
        # Simulate a Windows CTest neighbour publishing an untracked report while
        # the producer runs. Input bytes are bound separately, regardless of Git.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            binary = root / "bench.EXE"
            binary.write_bytes(b"executable")
            generated = False
            tracked = False

            def git(command, **options):
                if command[1] == "rev-parse":
                    return "a" * 40
                return (" M source.cpp\0" if tracked else "") + (
                    "?? generated-report.json\0" if generated and "--untracked-files=no" not in command else "")

            with mock.patch.object(scale.subprocess, "check_output", side_effect=git), \
                    mock.patch.object(scale, "resolved_fixture_hash", return_value="c" * 64) as content:
                before = scale.measurement_identity(root, binary)
                generated = True
                self.assertEqual(scale.measurement_identity(root, binary), before)
                tracked = True
                self.assertNotEqual(scale.measurement_identity(root, binary), before)
                tracked = False
                binary.write_bytes(b"changed executable")
                self.assertNotEqual(scale.measurement_identity(root, binary), before)
                binary.write_bytes(b"executable")
                content.return_value = "d" * 64
                self.assertNotEqual(scale.measurement_identity(root, binary), before)

    def test_capture_commands_and_final_identity_check(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            evidence = root / "evidence"
            completed = SimpleNamespace(stdout=json.dumps(sample()) + "\r\n")
            with mock.patch.object(scale, "measurement_identity", return_value=identity()), \
                    mock.patch.object(scale.subprocess, "run", return_value=completed) as launch:
                steps = []
                report = scale.capture(root / "bench", root / "source", evidence, [8], 4, 2,
                                       lambda step, seconds: steps.append(step))
            self.assertEqual(launch.call_count, 2)
            # Every step reports as it ends, so a timed-out capture shows where it stalled.
            saves = "first=2ms unchanged=2ms sparse_edit=2ms"
            self.assertEqual(steps, ["identity", f"launch records=8 repeat=0 {saves}",
                                     f"launch records=8 repeat=1 {saves}", "final identity"])
            self.assertEqual(launch.call_args.args[0],
                             [str(root / "bench"), "--root", str(root / "source"), "--work-dir",
                              str(evidence / "fixture-8-1"), "--records", "8", "--chunks", "4"])
            self.assertTrue(launch.call_args.kwargs["check"])
            self.assertEqual(json.loads((evidence / "report.json").read_text(encoding="utf-8")), report)
            self.assertEqual(len(list(evidence.glob("sample-*.json"))), 2)
            with mock.patch.object(scale, "measurement_identity", return_value=identity()), \
                    mock.patch.object(scale.subprocess, "run") as launch, \
                    self.assertRaises(FileExistsError):
                scale.capture(root / "bench", root / "source", evidence, [8], 4, 2)
            launch.assert_not_called()

    def test_failed_partial_and_changed_capture_never_publishes_report(self):
        failures = (subprocess.CalledProcessError(1, ["bench"]),
                    SimpleNamespace(stdout="{"), SimpleNamespace(stdout="x" * 65537),
                    SimpleNamespace(stdout='{"schema":1,"schema":2}'),
                    SimpleNamespace(stdout=json.dumps({})),
                    SimpleNamespace(stdout=json.dumps(sample())))
        for failure in failures:
            with self.subTest(failure=type(failure)), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                changed = identity()
                changed["fixture_hash"] = "d" * 64
                result = {"side_effect": failure} if isinstance(failure, Exception) else {
                    "return_value": failure}
                with mock.patch.object(scale, "measurement_identity", side_effect=[identity(), changed]), \
                        mock.patch.object(scale.subprocess, "run", **result), \
                        self.assertRaises((ValueError, subprocess.CalledProcessError)) as caught:
                    scale.capture(root / "bench", root / "source", root / "evidence", [8], 4, 1)
                if isinstance(failure, SimpleNamespace) and failure.stdout == json.dumps(sample()):
                    self.assertEqual(str(caught.exception),
                                     "measurement identity changed during capture: fixture_hash")
                self.assertFalse((root / "evidence/report.json").exists())

    def test_evidence_inside_source_tree_refuses_before_identity_or_launch(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            with mock.patch.object(scale, "measurement_identity") as measure, \
                    mock.patch.object(scale.subprocess, "run") as launch:
                for evidence in (root, root / "evidence", root / "dir/../evidence"):
                    with self.subTest(evidence=evidence), self.assertRaisesRegex(ValueError, "outside"):
                        scale.capture(root / "bench", root, evidence, [8], 4, 1)
            measure.assert_not_called()
            launch.assert_not_called()
            self.assertFalse((root / "evidence").exists())

    def test_partial_report_write_and_failed_rename_never_publish_success(self):
        original_dump = json.dump
        for stage in ("write", "rename"):
            with self.subTest(stage=stage), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                def dump(data, output, **options):
                    if Path(output.name).name == ".report.pending" and stage == "write":
                        output.write("{")
                        raise OSError("synthetic partial write")
                    original_dump(data, output, **options)
                completed = SimpleNamespace(stdout=json.dumps(sample()))
                with mock.patch.object(scale, "measurement_identity", return_value=identity()), \
                        mock.patch.object(scale.subprocess, "run", return_value=completed), \
                        mock.patch.object(scale.json, "dump", side_effect=dump), \
                        mock.patch.object(Path, "replace", side_effect=OSError("synthetic rename failure")), \
                        self.assertRaises(OSError):
                    scale.capture(root / "bench", root / "source", root / "evidence", [8], 4, 1)
                self.assertTrue((root / "evidence/.report.pending").exists())
                self.assertFalse((root / "evidence/report.json").exists())

    def test_binary_hash_reads_regular_file_and_refuses_missing_or_directory(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            binary = root / "binary"
            binary.write_bytes(b"abc")
            self.assertEqual(scale.file_digest(binary),
                             "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
            for invalid in (root / "missing", root):
                with self.subTest(invalid=invalid), self.assertRaises((OSError, ValueError)):
                    scale.file_digest(invalid)


def benchmark_capture(binary, records=None):
    """Cross the real producer boundary and retain every fixed phase through capture."""
    root = Path(__file__).resolve().parents[2]
    # Mark entry, so a timeout before the first step still shows the harness started.
    print("capture: start", flush=True)
    with tempfile.TemporaryDirectory() as temporary:
        evidence = Path(temporary) / "evidence"
        sizes = [records] if records is not None else [1, 8]
        # Print each step as it ends, so a CTest timeout still shows where the time went.
        report = scale.capture(binary.resolve(), root, evidence, sizes, 1, 2,
                               lambda step, seconds: print(f"{step}: {seconds:.2f}s", flush=True),
                               durable=False)
        case = unittest.TestCase()
        case.assertIs(report["durable"], False)
        case.assertEqual(json.loads((evidence / "report.json").read_text(encoding="utf-8")), report)
        case.assertEqual(len(report["summaries"]), len(sizes) * (len(scale.SCHEDULER) + len(scale.SAVES)))
        for records in sizes:
            for repeat in range(2):
                run = json.loads((evidence / f"sample-{records}-{repeat}.json").read_text(encoding="utf-8"))
                scale.validate_sample(run["sample"], records, 1)
                case.assertIs(run["sample"]["durable"], False)
                case.assertEqual(set(run["sample"]["durability"]), {"create_world", *scale.SAVES})
                for counts in run["sample"]["durability"].values():
                    # Count requests as before, but prove every storage barrier
                    # was skipped, including world creation and worker saves.
                    barriers = sum(counts[key] for key in
                                   ("file_flushes", "directory_flushes", "write_through_moves"))
                    case.assertGreater(barriers, 0)
                    case.assertEqual(counts["skipped_barriers"], barriers)
                case.assertEqual(run["identity"], report["identity"])
                case.assertTrue((evidence / f"fixture-{records}-{repeat}").is_dir())
        cleanup = time.monotonic()
    print(f"cleanup: {time.monotonic() - cleanup:.2f}s", flush=True)


if __name__ == "__main__":
    if "--binary" in sys.argv[1:]:
        parser = argparse.ArgumentParser(description=benchmark_capture.__doc__)
        parser.add_argument("--binary", type=Path, required=True)
        parser.add_argument("--records", type=int, choices=(1, 8))
        options = parser.parse_args()
        benchmark_capture(options.binary, options.records)
    else:
        unittest.main()
