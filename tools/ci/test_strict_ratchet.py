#!/usr/bin/env python3
"""Stdlib contracts for the strict-diagnostics ratchet (tools/ci/strict_ratchet.py)."""

from __future__ import annotations

from collections import Counter
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import tempfile
import time
import unittest
from types import SimpleNamespace
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("strict_ratchet", ROOT / "tools/ci/strict_ratchet.py")
sr = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(sr)

REAL_SELECT = sr.CT.select  # RunTests replaces select; the selection tests restore the real one.
TU = "src/luminumbra_client/audio/Player.cpp"
HEADER = "src/luminumbra_client/audio/Player.h"
OTHER = "src/luminumbra_client/rendering/Draw.cpp"


def gcc_line(path: str, line: int, option: str, column: int = 5, severity: str = "warning") -> str:
    return f"{path}:{line}:{column}: {severity}: something is wrong [-W{option}]"


class ParseDiagnosticsTests(unittest.TestCase):
    def setUp(self):
        self.root = Path("/checkout")

    def parse(self, text: str):
        return sr.parse_diagnostics(self.root, self.root / "build", text)

    def test_counts_owned_diagnostics_by_file_and_option(self):
        output = "\n".join([
            gcc_line("/checkout/" + TU, 10, "conversion"),
            gcc_line("/checkout/" + TU, 11, "conversion"),
            gcc_line("/checkout/" + HEADER, 3, "shadow"),
            "/checkout/" + TU + ":10:5: note: expanded from macro",
        ])
        counts, ignored, errors = self.parse(output)
        self.assertEqual(counts, Counter({(TU, "conversion"): 2, (HEADER, "shadow"): 1}))
        self.assertEqual((ignored, errors), (0, []))

    def test_paths_are_relative_to_the_compile_directory(self):
        counts, _, _ = self.parse(gcc_line("../" + TU, 1, "sign-conversion"))
        self.assertEqual(counts, Counter({(TU, "sign-conversion"): 1}))

    def test_line_numbers_do_not_change_the_key_and_positions_dedupe(self):
        line = gcc_line("/checkout/" + TU, 10, "shadow")
        moved = gcc_line("/checkout/" + TU, 400, "shadow")
        self.assertEqual(self.parse(line)[0], self.parse(moved)[0])
        self.assertEqual(self.parse(line + "\n" + line)[0], Counter({(TU, "shadow"): 1}))

    def test_third_party_and_generated_files_are_ignored_not_counted(self):
        output = "\n".join([
            gcc_line("/usr/include/c++/13/bits/x.h", 5, "conversion"),
            gcc_line("/checkout/build/release/generated/version.h", 5, "shadow"),
            gcc_line("/checkout/vendor/fastnoise/Noise.h", 5, "shadow"),
        ])
        counts, ignored, errors = self.parse(output)
        self.assertEqual((counts, ignored, errors), (Counter(), 3, []))

    def test_clang_and_promoted_spellings_reduce_to_the_warning_name(self):
        clang = "/checkout/%s:4:2: error: implicit conversion [-Werror,-Wshorten-64-to-32]" % TU
        gcc = "/checkout/%s:5:2: error: conversion [-Werror=conversion]" % TU
        counts, _, errors = self.parse(clang + "\n" + gcc)
        self.assertEqual(counts, Counter({(TU, "shorten-64-to-32"): 1, (TU, "conversion"): 1}))
        self.assertEqual(errors, [])

    def test_hard_errors_are_reported_not_counted(self):
        output = "/checkout/%s:1:1: fatal error: no such file\n/checkout/%s:2:1: error: expected ';'" % (TU, TU)
        counts, _, errors = self.parse(output)
        self.assertEqual(counts, Counter())
        self.assertEqual(len(errors), 2)


class BaselineFormatTests(unittest.TestCase):
    ALLOWED = Counter({(TU, "clang", TU, "shorten-64-to-32"): 6, (TU, "gcc", HEADER, "shadow"): 1})

    def test_round_trip_is_sorted_and_byte_stable(self):
        text = sr.serialize(self.ALLOWED)
        self.assertEqual(sr.parse_baseline(text), self.ALLOWED)
        self.assertEqual(sr.serialize(sr.parse_baseline(text)), text)
        self.assertEqual(text, sr.serialize(Counter(dict(reversed(list(self.ALLOWED.items()))))))
        keys = [tuple(item.values())[:4] for item in json.loads(text)["entries"]]
        self.assertEqual(keys, sorted(keys))

    def test_malformed_baselines_are_refused(self):
        entry = {"tu": TU, "compiler": "clang", "file": TU, "option": "shadow", "count": 1}
        bad = [
            {"schema": 2, "entries": []},
            {"schema": 1, "entries": [], "extra": 1},
            {"schema": 1, "entries": [{**entry, "count": 0}]},
            {"schema": 1, "entries": [{**entry, "compiler": "msvc"}]},
            {"schema": 1, "entries": [{**entry, "tu": "src/luminumbra_server/Main.cpp"}]},
            {"schema": 1, "entries": [{**entry, "line": 4}]},
            {"schema": 1, "entries": [entry, entry]},
            {"schema": 1, "entries": [{**entry, "tu": OTHER}, entry]},
        ]
        for data in bad:
            with self.subTest(data=data), self.assertRaises(sr.RatchetError):
                sr.parse_baseline(json.dumps(data))

    def test_committed_baseline_is_valid_and_canonical(self):
        text = (ROOT / sr.BASELINE).read_text(encoding="utf-8")
        self.assertEqual(sr.serialize(sr.parse_baseline(text)), text)

    def test_baseline_may_not_grow_over_the_target(self):
        target = Counter({(TU, "clang", TU, "shadow"): 2})
        self.assertEqual(sr.growth(target, target), [])
        self.assertEqual(sr.growth(Counter(), target), [])
        self.assertEqual(sr.growth(Counter({(TU, "clang", TU, "shadow"): 1}), target), [])
        grown = sr.growth(Counter({(TU, "clang", TU, "shadow"): 3, (OTHER, "gcc", OTHER, "conversion"): 1}), target)
        self.assertEqual(len(grown), 2)
        self.assertTrue(all("baseline grew" in line for line in grown))
        self.assertEqual(sr.growth(self.ALLOWED, None), [])

    def test_target_baseline_reads_the_committed_file_and_tolerates_a_missing_one(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            run = lambda *args: subprocess.run(["git", *args], cwd=root, check=True, capture_output=True)
            run("init", "--quiet")
            run("config", "user.email", "t@example.invalid")
            run("config", "user.name", "t")
            (root / "readme").write_text("x", encoding="utf-8")
            run("add", "readme")
            run("commit", "--quiet", "-m", "base")
            self.assertIsNone(sr.target_baseline(root, "HEAD", sr.BASELINE))
            (root / sr.BASELINE).parent.mkdir(parents=True)
            (root / sr.BASELINE).write_text(sr.serialize(self.ALLOWED), encoding="utf-8")
            run("add", sr.BASELINE)
            run("commit", "--quiet", "-m", "baseline")
            self.assertEqual(sr.target_baseline(root, "HEAD", sr.BASELINE), self.ALLOWED)
            self.assertEqual(sr.growth(Counter(), sr.target_baseline(root, "HEAD", sr.BASELINE)), [])
            with self.assertRaises(sr.RatchetError):
                sr.target_baseline(root, "no-such-revision", sr.BASELINE)


class Fixture(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        for name in (TU, OTHER):
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            (self.root / name).write_text("", encoding="utf-8")
        self.allowed = Counter({(TU, "clang", TU, "shorten-64-to-32"): 6})
        self.analyzed = {(TU, "clang")}


class CompareTests(Fixture):
    def test_a_new_diagnostic_is_refused(self):
        observed = Counter(self.allowed)
        observed[(TU, "clang", HEADER, "shadow")] = 1
        errors = sr.compare(observed, self.allowed, self.analyzed, self.root)
        self.assertEqual(len(errors), 1)
        self.assertIn("new diagnostic", errors[0])
        self.assertIn("-Wshadow", errors[0])

    def test_a_higher_count_than_the_baseline_is_refused(self):
        observed = Counter({(TU, "clang", TU, "shorten-64-to-32"): 7})
        errors = sr.compare(observed, self.allowed, self.analyzed, self.root)
        self.assertEqual(len(errors), 1)
        self.assertIn("x1: 7 reported, 6 allowed", errors[0])

    def test_baselined_diagnostics_pass(self):
        self.assertEqual(sr.compare(Counter(self.allowed), self.allowed, self.analyzed, self.root), [])

    def test_a_fixed_entry_is_reported_with_the_shrink_command(self):
        observed = Counter({(TU, "clang", TU, "shorten-64-to-32"): 4})
        errors = sr.compare(observed, self.allowed, self.analyzed, self.root)
        self.assertEqual(len(errors), 1)
        self.assertIn("stale baseline", errors[0])
        self.assertIn("--shrink-only", errors[0])
        self.assertIn("x2", errors[0])

    def test_units_that_were_not_analyzed_are_left_alone(self):
        self.assertEqual(sr.compare(Counter(), self.allowed, {(OTHER, "clang"), (TU, "gcc")}, self.root), [])

    def test_a_unit_missing_from_the_baseline_has_no_allowance(self):
        observed = Counter({(OTHER, "gcc", OTHER, "conversion"): 2})
        errors = sr.compare(observed, self.allowed, {(OTHER, "gcc")}, self.root)
        self.assertEqual(len(errors), 1)
        self.assertIn(OTHER, errors[0])

    def test_a_baselined_unit_that_no_longer_exists_is_stale_even_if_never_analyzed(self):
        gone = Counter({("src/luminumbra_client/ui/Gone.cpp", "gcc", "src/luminumbra_client/ui/Gone.cpp", "shadow"): 1})
        errors = sr.compare(Counter(), gone, set(), self.root)
        self.assertEqual(len(errors), 1)
        self.assertIn("no longer exists", errors[0])

    def test_output_order_is_deterministic(self):
        observed = Counter({(OTHER, "gcc", OTHER, "shadow"): 1, (TU, "clang", TU, "conversion"): 1,
                            (TU, "clang", HEADER, "shadow"): 1})
        first = sr.compare(observed, Counter(), {(OTHER, "gcc"), (TU, "clang")}, self.root)
        second = sr.compare(Counter(dict(reversed(list(observed.items())))), Counter(),
                            {(TU, "clang"), (OTHER, "gcc")}, self.root)
        self.assertEqual(first, second)
        self.assertEqual(first, sorted(first, key=lambda line: line.split(": ", 1)[1]))


class ShrinkTests(Fixture):
    def test_shrink_drops_fixed_entries_and_lowers_counts(self):
        allowed = Counter({(TU, "clang", TU, "shorten-64-to-32"): 6, (TU, "clang", HEADER, "shadow"): 1})
        observed = Counter({(TU, "clang", TU, "shorten-64-to-32"): 4})
        shrunk = sr.shrink(allowed, observed, self.analyzed, self.root)
        self.assertEqual(shrunk, Counter({(TU, "clang", TU, "shorten-64-to-32"): 4}))

    def test_shrink_never_adds_or_raises(self):
        observed = Counter({(TU, "clang", TU, "shorten-64-to-32"): 9, (TU, "clang", HEADER, "shadow"): 2,
                            (OTHER, "clang", OTHER, "conversion"): 5})
        shrunk = sr.shrink(self.allowed, observed, self.analyzed | {(OTHER, "clang")}, self.root)
        self.assertEqual(shrunk, self.allowed)
        self.assertFalse(shrunk - self.allowed)

    def test_shrink_keeps_units_that_were_not_analyzed_and_drops_vanished_ones(self):
        allowed = Counter({(TU, "clang", TU, "shadow"): 1, (TU, "gcc", TU, "shadow"): 1,
                           ("src/luminumbra_client/ui/Gone.cpp", "gcc", "src/luminumbra_client/ui/Gone.cpp", "shadow"): 1})
        shrunk = sr.shrink(allowed, Counter(), {(TU, "clang")}, self.root)
        self.assertEqual(shrunk, Counter({(TU, "gcc", TU, "shadow"): 1}))


class RunTests(unittest.TestCase):
    """End to end through main() with a fake compiler and a temporary checkout."""

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name).resolve()
        self.tu = self.root / TU
        self.other = self.root / OTHER
        self.header = self.root / HEADER
        for path in (self.tu, self.other, self.header):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("// clean\n", encoding="utf-8")
        (self.root / "build/seed").mkdir(parents=True)
        self.baseline = self.root / sr.BASELINE
        self.baseline.parent.mkdir(parents=True, exist_ok=True)
        # Diagnostics each fake compile prints, keyed by source path.
        self.output: dict[str, str] = {}
        self.compiled: list[str] = []
        self.changed: set[Path] = set()
        self.selected: list[Path] = []
        self.changed_calls: list[tuple[bool, bool]] = []
        entries = self.entries = {label: [{"file": path, "directory": self.root / "build/seed",
                                           "arguments": [f"/usr/bin/{'g++' if label == 'gcc' else 'clang++'}",
                                                         str(path)]}
                                          for path in (self.other, self.tu)] for label in sr.COMPILERS}
        self.patches = [
            mock.patch.object(sr.CT, "read_database",
                              side_effect=lambda root, build: entries["gcc" if build.name == "gcc" else "clang"]),
            mock.patch.object(sr.CT, "replay_arguments", side_effect=lambda entry: list(entry["arguments"])),
            mock.patch.object(sr.CT, "execute", side_effect=self.fake_execute),
            mock.patch.object(sr.CT, "changed_paths", side_effect=self.fake_changed_paths),
            mock.patch.object(sr.CT, "select", side_effect=self.fake_select),
        ]
        for patch in self.patches:
            patch.start()
            self.addCleanup(patch.stop)
        for label in sr.COMPILERS:
            (self.root / "build" / label).mkdir()

    def fake_execute(self, command, directory, check=True):
        source = next(Path(arg) for arg in command if arg.endswith(".cpp"))
        self.compiled.append(f"{Path(command[0]).name}:{source.relative_to(self.root).as_posix()}")
        return SimpleNamespace(stdout="", stderr=self.output.get(source.relative_to(self.root).as_posix(), ""),
                               returncode=0)

    def fake_changed_paths(self, root, base_ref, worktree=True, include_untracked=True):
        self.changed_calls.append((worktree, include_untracked))
        return set(self.changed)

    def fake_select(self, root, entries, changed, jobs=2, build_dir=None, scan_runner=None, scan_full=True):
        self.assertTrue(changed <= {self.header})
        return [e for e in entries if e["file"] in self.selected], {}

    def main(self, *extra, tu=TU):
        arguments = ["--root", str(self.root), "--gcc-build-dir", "build/gcc", "--clang-build-dir", "build/clang",
                     *(["--tu", tu] if tu and "--all" not in extra else []), *extra]
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = sr.main(arguments)
        return code, out.getvalue(), err.getvalue()

    def write_baseline(self, allowed: Counter):
        self.baseline.write_text(sr.serialize(allowed), encoding="utf-8")

    def violation(self, path=TU, option="shadow"):
        self.output[TU] = "\n".join([gcc_line(str(self.root / path), 12, option)])

    def test_synthetic_new_violation_is_red(self):
        self.write_baseline(Counter())
        self.violation()
        code, _, err = self.main()
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertEqual(err.count("new diagnostic"), 2)  # once per compiler
        self.assertIn(f"{TU} [gcc] {TU} -Wshadow", err)
        self.assertIn(f"{TU} [clang] {TU} -Wshadow", err)

    def test_baselined_violation_is_quiet(self):
        self.write_baseline(Counter({(TU, "gcc", TU, "shadow"): 1, (TU, "clang", TU, "shadow"): 1}))
        self.violation()
        code, out, err = self.main()
        self.assertEqual(code, 0, err)
        self.assertNotIn("diagnostic:", err)
        self.assertIn("strict ratchet ok", out)

    def test_clean_translation_unit_is_quiet(self):
        self.write_baseline(Counter())
        code, out, err = self.main()
        self.assertEqual((code, err.count("violation")), (0, 0))
        self.assertIn("2 compiler-unit pairs analyzed", out)

    def test_a_fix_fails_until_shrink_only_runs_and_then_passes(self):
        self.write_baseline(Counter({(TU, "gcc", TU, "shadow"): 1, (TU, "clang", TU, "shadow"): 1,
                                     (OTHER, "gcc", OTHER, "shadow"): 3}))
        code, _, err = self.main()
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertEqual(err.count("stale baseline"), 2)
        self.assertIn("--shrink-only", err)
        code, out, _ = self.main("--shrink-only")
        self.assertEqual(code, 0)
        self.assertIn("baseline 5 -> 3", out)
        # Only the analyzed unit shrank; the other unit's allowance is untouched.
        self.assertEqual(sr.load_baseline(self.root, sr.BASELINE), Counter({(OTHER, "gcc", OTHER, "shadow"): 3}))
        self.assertEqual(self.main()[0], 0)

    def test_shrink_only_never_adds_an_entry_and_still_fails_on_new_diagnostics(self):
        before = Counter({(TU, "gcc", TU, "shadow"): 1})
        self.write_baseline(before)
        self.violation(option="conversion")
        code, _, err = self.main("--shrink-only")
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertIn("new diagnostic", err)
        self.assertEqual(sr.load_baseline(self.root, sr.BASELINE), Counter())

    def test_unknown_translation_unit_is_an_error_not_a_pass(self):
        self.write_baseline(Counter())
        code, _, err = self.main(tu="src/luminumbra_client/rendering/Missing.cpp")
        self.assertEqual(code, sr.EXIT_ERROR)
        self.assertIn("not a client translation unit", err)
        self.assertEqual(self.compiled, [])
        code, _, err = self.main(tu="src/luminumbra_server/Main.cpp")
        self.assertEqual(code, sr.EXIT_ERROR)

    def test_a_missing_or_invalid_baseline_is_an_error(self):
        code, _, err = self.main()
        self.assertEqual((code, "missing baseline" in err), (sr.EXIT_ERROR, True))
        self.baseline.write_text("{", encoding="utf-8")
        self.assertEqual(self.main()[0], sr.EXIT_ERROR)

    def test_compile_failure_is_an_error(self):
        self.write_baseline(Counter())
        self.output[TU] = f"{self.tu}:1:1: fatal error: nothing.h: No such file"
        code, _, err = self.main()
        self.assertEqual(code, sr.EXIT_ERROR)
        self.assertIn("could not compile", err)

    def test_header_change_analyzes_the_selected_includers_in_both_compilers(self):
        self.write_baseline(Counter())
        self.changed, self.selected = {self.header}, [self.tu]
        code, out, _ = self.main(tu=None)
        self.assertEqual(code, 0)
        self.assertEqual(sorted(self.compiled), [f"clang++:{TU}", f"g++:{TU}"])
        self.assertIn("2 compiler-unit pairs analyzed", out)

    def test_changed_source_is_analyzed_and_unrelated_changes_are_not(self):
        self.write_baseline(Counter())
        self.changed = {self.other, self.root / "docs/readme.md", self.root / "src/luminumbra_server/Main.cpp"}
        (self.root / "src/luminumbra_server").mkdir(parents=True)
        (self.root / "src/luminumbra_server/Main.cpp").write_text("", encoding="utf-8")
        code, _, _ = self.main(tu=None)
        self.assertEqual(code, 0)
        self.assertEqual(sorted(self.compiled), [f"clang++:{OTHER}", f"g++:{OTHER}"])

    def test_no_cpp_change_compiles_nothing(self):
        self.write_baseline(Counter())
        self.changed = {self.root / "docs/readme.md"}
        code, out, _ = self.main(tu=None)
        self.assertEqual((code, self.compiled), (0, []))
        self.assertIn("0 compiler-unit pairs", out)

    def test_changed_client_source_without_a_database_entry_is_an_error(self):
        self.write_baseline(Counter())
        new = self.root / "src/luminumbra_client/audio/New.cpp"
        new.write_text("", encoding="utf-8")
        self.changed = {new}
        code, _, err = self.main(tu=None)
        self.assertEqual(code, sr.EXIT_ERROR)
        self.assertIn("missing compile database entry", err)

    def test_seed_creates_but_never_overwrites_a_baseline(self):
        self.violation()
        self.output[OTHER] = gcc_line(str(self.other), 3, "conversion")
        code, out, _ = self.main("--seed", "--all")
        self.assertEqual(code, 0)
        self.assertIn("seeded 4 diagnostics", out)
        seeded = self.baseline.read_text(encoding="utf-8")
        self.assertEqual(sr.parse_baseline(seeded).total(), 4)
        code, _, err = self.main("--seed", "--all")
        self.assertEqual((code, self.baseline.read_text(encoding="utf-8")), (sr.EXIT_ERROR, seeded))
        self.assertIn("exists", err)
        self.assertEqual(self.main("--all")[0], 0)

    def test_output_and_baseline_are_deterministic(self):
        self.output[TU] = "\n".join([gcc_line(str(self.tu), 9, "shadow"), gcc_line(str(self.header), 4, "conversion")])
        self.output[OTHER] = gcc_line(str(self.other), 3, "sign-conversion")
        runs = []
        for jobs in ("1", "3"):
            self.baseline.unlink(missing_ok=True)
            self.main("--seed", "--all", "--jobs", jobs)
            runs.append(self.baseline.read_bytes())
        self.assertEqual(runs[0], runs[1])
        outputs = [self.main("--all", "--jobs", jobs)[1] for jobs in ("1", "3")]
        self.assertEqual(outputs[0], outputs[1])

    def test_time_budget_exhaustion_is_its_own_status(self):
        self.write_baseline(Counter())
        with mock.patch.object(sr.CT.CiBudget, "remaining", return_value=-1.0):
            code, _, err = self.main()
        self.assertEqual(code, sr.EXIT_BUDGET)
        self.assertIn("time budget", err)


    def real_selection(self, consumers):
        """Use the real changed_tus.select with the repository's real provenance gap.

        The root CMakeLists.txt uses commands the provenance reader does not model,
        so every header edit reports unresolved configure/copy relationships.
        """
        def dependencies(entry):
            found = {entry["file"]}
            if entry["file"] in consumers:
                found.add(self.header)
            return found
        return [mock.patch.object(sr.CT, "select", REAL_SELECT),
                mock.patch.object(sr.CT, "dependencies", side_effect=dependencies),
                mock.patch.object(sr.CT, "configured_header_inputs", return_value=({}, True))]

    def run_with(self, patches, *extra):
        with contextlib.ExitStack() as stack:
            for patch in patches:
                stack.enter_context(patch)
            return self.main(*extra, tu=None)

    def test_header_with_unproven_provenance_analyzes_only_its_consumers(self):
        self.write_baseline(Counter())
        self.changed = {self.header}
        code, out, _ = self.run_with(self.real_selection({self.tu}))
        self.assertEqual(code, 0)
        self.assertEqual(sorted(self.compiled), [f"clang++:{TU}", f"g++:{TU}"])
        self.assertIn("2 compiler-unit pairs analyzed", out)

    def test_a_header_no_unit_scans_directly_keeps_the_full_selection(self):
        # A header reached only through a configure copy is in no raw scan; the
        # consumer-only narrowing would analyze nothing, so the full selection stays.
        self.write_baseline(Counter())
        self.changed = {self.header}
        code, out, _ = self.run_with(self.real_selection(set()), "--max-pairs", "1")
        self.assertEqual((code, self.compiled), (0, []))
        self.assertIn("deferred", out)
        self.assertNotIn("0 compiler-unit pairs", out)

    def test_consumer_selection_keeps_the_ratchet_strict(self):
        self.write_baseline(Counter())
        self.changed = {self.header}
        self.violation()
        code, _, err = self.run_with(self.real_selection({self.tu}))
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertIn(f"{TU} [gcc] {TU} -Wshadow", err)

    def test_oversized_header_selection_is_deferred_by_name_not_attempted(self):
        self.write_baseline(Counter())
        consumers = set()
        for label in sr.COMPILERS:
            for index in range(sr.DEFAULT_MAX_PAIRS):
                path = self.root / f"src/luminumbra_client/audio/Unit{index}.cpp"
                path.write_text("// clean\n", encoding="utf-8")
                consumers.add(path)
                self.entries[label].append({"file": path, "directory": self.root / "build/seed",
                                            "arguments": ["/usr/bin/x++", str(path)]})
        self.changed = {self.header}
        code, out, err = self.run_with(self.real_selection(consumers))
        self.assertEqual(code, 0)
        self.assertEqual(self.compiled, [])
        self.assertIn("strict ratchet deferred", out)
        self.assertIn(f"{2 * sr.DEFAULT_MAX_PAIRS} compiler-unit pairs", out)
        self.assertIn("--all", out)
        self.assertNotIn("time budget exhausted", err)

    def test_the_pair_limit_is_adjustable_and_deferral_never_hides_a_bounded_selection(self):
        self.write_baseline(Counter())
        self.changed = {self.header}
        code, out, _ = self.run_with(self.real_selection({self.tu}), "--max-pairs", "1")
        self.assertEqual((code, self.compiled), (0, []))
        self.assertIn("deferred", out)
        code, out, _ = self.run_with(self.real_selection({self.tu}), "--max-pairs", "2")
        self.assertEqual(code, 0)
        self.assertEqual(len(self.compiled), 2)
        self.assertNotIn("deferred", out)

    def test_explicit_whole_scope_and_named_runs_are_never_deferred(self):
        self.write_baseline(Counter())
        self.assertEqual(self.main("--all", "--max-pairs", "1")[0], 0)
        self.assertEqual(len(self.compiled), 4)
        self.compiled.clear()
        self.assertEqual(self.main("--max-pairs", "1")[0], 0)
        self.assertEqual(len(self.compiled), 2)

    def test_invalid_pair_limit_is_refused(self):
        for value in ("0", "-3", "many"):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                sr.main(["--root", str(self.root), "--max-pairs", value])

    def test_local_runs_include_uncommitted_changes_and_ci_does_not(self):
        self.write_baseline(Counter())
        self.main(tu=None)
        self.main("--committed-only", tu=None)
        self.assertEqual(self.changed_calls, [(True, True), (False, False)])

    def test_baseline_growth_over_the_target_is_refused(self):
        self.write_baseline(Counter({(TU, "gcc", TU, "shadow"): 1}))
        run = lambda *args: subprocess.run(["git", *args], cwd=self.root, check=True, capture_output=True)
        run("init", "--quiet")
        run("config", "user.email", "t@example.invalid")
        run("config", "user.name", "t")
        self.baseline.write_text(sr.serialize(Counter()), encoding="utf-8")
        run("add", sr.BASELINE)
        run("commit", "--quiet", "-m", "base")
        self.write_baseline(Counter({(TU, "gcc", TU, "shadow"): 1}))
        code, _, err = self.main("--target", "HEAD")
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertIn("baseline grew", err)
        self.assertEqual(self.compiled, [])

    def test_strict_flag_set_is_appended_and_never_fatal(self):
        self.write_baseline(Counter())
        self.main()
        commands = [call.args[0] for call in sr.CT.execute.call_args_list]
        self.assertEqual(len(commands), 2)
        for command in commands:
            for flag in ("-Wshadow", "-Wconversion", "-Wsign-conversion", "-Wunused", "-Wall", "-Wextra",
                         "-Wno-error", "-fsyntax-only"):
                self.assertIn(flag, command)
        self.assertIn("-Wshorten-64-to-32", commands[1])
        self.assertNotIn("-Wshorten-64-to-32", commands[0])
        self.assertLess(commands[0].index("-Wall"), commands[0].index("-Wno-error"))

    def test_warning_disabled_command_cannot_be_ratcheted(self):
        entry = {"file": self.tu, "directory": self.root, "arguments": ["clang++", "-w", str(self.tu)]}
        with self.assertRaises(sr.RatchetError):
            sr.strict_command(entry, "clang")


class WorkingTreeSelectionTests(unittest.TestCase):
    """The documented local command must see an edit before it is committed."""

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name).resolve()
        self.git("init", "--quiet", "-b", "main")
        self.git("config", "user.email", "t@example.invalid")
        self.git("config", "user.name", "t")
        for relative in (TU, HEADER):
            (self.root / relative).parent.mkdir(parents=True, exist_ok=True)
            (self.root / relative).write_text("// clean\n", encoding="utf-8")
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", "base")
        (self.root / "build").mkdir()
        self.entry = {"file": self.root / TU, "directory": self.root / "build",
                      "arguments": ["/usr/bin/g++", str(self.root / TU)]}

    def git(self, *args):
        subprocess.run(["git", *args], cwd=self.root, check=True, capture_output=True)

    def selected(self, committed_only, base_ref="HEAD"):
        args = SimpleNamespace(all=False, tu=[], base_ref=base_ref, committed_only=committed_only,
                               jobs=1, gcc_build_dir=Path("build"), clang_build_dir=None)
        budget = sr.Budget(60, time.monotonic())
        with mock.patch.object(sr.CT, "dependencies", side_effect=lambda e: {e["file"], self.root / HEADER}), \
                mock.patch.object(sr.CT, "configured_header_inputs", return_value=({}, True)), \
                contextlib.redirect_stderr(io.StringIO()):
            units = sr.select_units(args, self.root, budget, {"gcc": [self.entry]})
        return [(label, entry["file"].relative_to(self.root).as_posix()) for label, entry in units]

    def test_an_unstaged_header_edit_is_analyzed_locally(self):
        (self.root / HEADER).write_text("// edited\n", encoding="utf-8")
        self.assertEqual(self.selected(False), [("gcc", TU)])

    def test_a_staged_source_edit_is_analyzed_locally(self):
        (self.root / TU).write_text("// edited\n", encoding="utf-8")
        self.git("add", TU)
        self.assertEqual(self.selected(False), [("gcc", TU)])

    def test_committed_only_ignores_the_working_tree(self):
        (self.root / HEADER).write_text("// edited\n", encoding="utf-8")
        self.assertEqual(self.selected(True), [])

    def test_a_committed_edit_is_analyzed_either_way(self):
        self.git("checkout", "--quiet", "-b", "topic")
        (self.root / HEADER).write_text("// edited\n", encoding="utf-8")
        self.git("commit", "--quiet", "-am", "edit")
        for committed_only in (False, True):
            self.assertEqual(self.selected(committed_only, "main"), [("gcc", TU)])


class ScopeTests(unittest.TestCase):
    def test_scope_covers_client_sources_and_not_server_or_common(self):
        self.assertTrue(sr.in_scope("src/luminumbra_client/rendering/RenderPipeline.cpp"))
        self.assertTrue(sr.in_scope("test/performance/shieldrt_spike_bench.cpp"))
        self.assertFalse(sr.in_scope("src/luminumbra_common/Hash.cpp"))
        self.assertFalse(sr.in_scope("src/luminumbra_client/rendering/RenderPipeline.h"))


if __name__ == "__main__":
    unittest.main()
