#!/usr/bin/env python3
"""Stdlib contracts for the strict-diagnostics ratchet (tools/ci/strict_ratchet.py)."""

from __future__ import annotations

from collections import Counter
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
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
REAL_READ_DATABASE = sr.CT.read_database
REAL_CHANGED_PATHS = sr.CT.changed_paths
DEFERRALS = "tools/ci/strict_ratchet_deferrals"
LEGACY = "tools/ci/strict_ratchet_deferral.json"
TU = "src/luminumbra_client/audio/Player.cpp"
HEADER = "src/luminumbra_client/audio/Player.h"
OTHER = "src/luminumbra_client/rendering/Draw.cpp"
TEMPLATE = "src/luminumbra_common/core/EngineVersion.h.in"
GENERATED = "build/generated/luminumbra_common/core/EngineVersion.h"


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

    def test_promoted_clang_spelling_reduces_to_the_bare_warning_name(self):
        for spelling in ("-Werror,-Wconversion", "-Werror,-Wsign-conversion", "-Werror=shadow", "-Wconversion"):
            with self.subTest(spelling=spelling):
                counts, _, errors = self.parse(f"/checkout/{TU}:4:2: error: promoted [{spelling}]")
                (_, option), = counts
                self.assertFalse(option.startswith("-W"), option)
                self.assertEqual(option, spelling.replace("-Werror,", "").replace("-Werror=", "").removeprefix("-W"))
                self.assertEqual(errors, [])

    def test_a_generated_header_diagnostic_is_attributed_to_its_template(self):
        templates = {self.root / GENERATED: TEMPLATE}
        output = "\n".join([gcc_line("/checkout/" + GENERATED, 7, "conversion"),
                            gcc_line("/checkout/" + GENERATED, 9, "conversion"),
                            gcc_line("/checkout/build/generated/other/Unrelated.h", 3, "shadow"),
                            gcc_line("/usr/include/c++/13/core/Missing.h", 3, "shadow")])
        counts, ignored, errors = sr.parse_diagnostics(self.root, self.root / "build", output, templates)
        self.assertEqual(counts, Counter({(TEMPLATE, "conversion"): 2}))
        self.assertEqual((ignored, errors), (2, []))
        # Without the template map the generated header stays ignored, as before.
        counts, ignored, _ = sr.parse_diagnostics(self.root, self.root / "build", output)
        self.assertEqual((counts, ignored), (Counter(), 4))

    def test_a_source_header_wins_over_a_template_with_the_same_name(self):
        templates = {self.root / GENERATED: TEMPLATE}
        counts, _, _ = sr.parse_diagnostics(self.root, self.root / "build",
                                            gcc_line("/checkout/src/other/core/EngineVersion.h", 1, "shadow"),
                                            templates)
        self.assertEqual(counts, Counter({("src/other/core/EngineVersion.h", "shadow"): 1}))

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
            run_git = subprocess.run

            def msys_run(argv, **kwargs):
                return run_git([arg.replace("^{commit}", "^commit") for arg in argv], **kwargs)

            expansion = mock.patch.object(sr.subprocess, "run", side_effect=msys_run)
            expansion.start()
            self.addCleanup(expansion.stop)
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
        label = "clang" if "clang" in command[0] else "gcc"
        output = self.output.get(source.relative_to(self.root).as_posix(), "")
        return SimpleNamespace(stdout="", stderr=output.replace("{compiler}", label),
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

    def test_stale_second_database_stops_before_selection_and_fingerprinting(self):
        self.write_baseline(Counter())
        self.changed = {self.tu, self.other}
        for label, entries in self.entries.items():
            build = self.root / "build" / label
            (build / "build.ninja").touch()
            (build / "compile_commands.json").write_text(json.dumps(entries, default=str), encoding="utf-8")
        fresh = subprocess.CompletedProcess([], 0, "ninja: no work to do.\n", "")
        stale = subprocess.CompletedProcess([], 0, "[0/1] Re-running CMake...\n", "")
        with mock.patch.object(sr.CT, "read_database", REAL_READ_DATABASE), \
                mock.patch.object(sr.CT, "run_bounded", side_effect=[fresh, stale, fresh, fresh]):
            code, out, err = self.main("--max-pairs", "1", tu=None)
            self.assertEqual(code, 2, err)
            self.assertEqual(len(err.splitlines()), 1)
            self.assertIn("stale", err)
            self.assertIn("build/clang", err.replace("\\", "/"))
            self.assertIn("cmake -S", err)
            self.assertEqual((out, self.compiled, self.changed_calls), ("", [], []))
            code, out, err = self.main("--all")
            self.assertEqual(code, 0, err)
            self.assertIn("4 compiler-unit pairs analyzed", out)
            self.assertNotIn("ninja", err)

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

    def test_changed_source_outside_first_party_without_a_database_entry_is_not_an_error(self):
        # The vendored GL3 backend has no default-build entry; changed_tus selects fully for it.
        self.write_baseline(Counter())
        gl3 = self.root / "src/luminumbra_client/ui/gl3/RmlUi_Renderer_GL3.cpp"
        gl3.parent.mkdir(parents=True, exist_ok=True)
        gl3.write_text("", encoding="utf-8")
        self.changed = {gl3}
        code, _, err = self.main(tu=None)
        self.assertEqual((code, self.compiled), (0, []), err)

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
        code, out, err = self.run_with(self.real_selection(set()), "--max-pairs", "1")
        self.assertEqual(code, sr.EXIT_DEFERRED)
        self.assertEqual(len(self.compiled), 1)
        self.assertIn("deferred", err)
        self.assertNotIn("0 compiler-unit pairs", out)

    def test_consumer_selection_keeps_the_ratchet_strict(self):
        self.write_baseline(Counter())
        self.changed = {self.header}
        self.violation()
        code, _, err = self.run_with(self.real_selection({self.tu}))
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertIn(f"{TU} [gcc] {TU} -Wshadow", err)

    def oversized(self, extra=sr.DEFAULT_MAX_PAIRS):
        """Header consumed by the original unit and extra units in each database."""
        consumers = {self.tu}
        for label in sr.COMPILERS:
            compiler = "/usr/bin/" + ("g++" if label == "gcc" else "clang++")
            for index in range(extra):
                path = self.root / f"src/luminumbra_client/audio/Unit{index}.cpp"
                path.write_text("// clean\n", encoding="utf-8")
                consumers.add(path)
                if not any(entry["file"] == path for entry in self.entries[label]):
                    self.entries[label].append({"file": path, "directory": self.root / "build/seed",
                                                "arguments": [compiler, str(path)]})
        self.changed.add(self.header)
        return self.real_selection(consumers)

    def slow_header_run(self, scan_seconds, *extra, job_left=600):
        """Run real selection and budget checks with two scans and 12s compile batches."""
        now = 1000.0
        scans = []

        def parallel(function, items, jobs):
            nonlocal now
            results = []
            scanning = isinstance(items[0][1], dict) if items else False
            for index, item in enumerate(items, 1):
                results.append(function(item))
                if not scanning and (index % jobs == 0 or index == len(items)):
                    now += 12
            if scanning:
                scans.append(len(items))
                now += scan_seconds / 2
            return results

        self.compiled.clear()
        self.write_baseline(Counter())
        elapsed = sr.JOB_TIMEOUT_SECONDS - sr.JOB_RESERVE_SECONDS - job_left
        with mock.patch.object(sr.time, "monotonic", side_effect=lambda: now), \
                mock.patch.object(sr.time, "time", return_value=1000 + elapsed), \
                mock.patch.object(sr.CT, "parallel", side_effect=parallel):
            result = self.run_with(self.oversized(), "--jobs", "2", "--time-budget-seconds", "600",
                                   "--job-started-epoch", "1000", *extra)
        self.assertEqual(scans, [len(self.entries[label]) for label in sr.COMPILERS])
        return result

    def test_slow_header_scans_leave_a_deterministic_sample_instead_of_timing_out(self):
        summary = self.root / "summary.md"
        code, out, err = self.slow_header_run(400, "--summary-file", str(summary))
        self.assertEqual(code, sr.EXIT_DEFERRED, err.splitlines()[-1])
        count = len(self.compiled)
        self.assertEqual(count, 26)  # 13 complete 15-second batches at two jobs.
        self.assertEqual(self.compiled[:2], [f"clang++:{TU}", f"g++:{TU}"])
        selected = len(self.oversized_pairs())
        self.assertIn(f"the remaining {selected - count} were NOT analyzed", err)
        self.assertNotIn("strict ratchet ok", out)
        report = summary.read_text(encoding="utf-8")
        self.assertIn(f"selected_pairs {selected}", report)
        self.assertIn("sample_seconds_left 200", report)
        self.assertIn(f"analyzed {count}", report)
        self.assertIn("status: deferred", report)
        # The job deadline can shorten the step even if the scans are faster.
        first = self.compiled.copy()
        self.assertEqual(self.slow_header_run(100, job_left=300)[0], sr.EXIT_DEFERRED)
        self.assertEqual(self.compiled, first)
        # A matching schema 1 still needs the whole planned sample to pass.
        self.write_override(selection=re.search(r'"selection": "([0-9a-f]{64})"', err)[1])
        self.assertEqual(self.slow_header_run(400)[0], 0)
        self.assertEqual(self.compiled, first)

    def test_no_time_for_one_sample_pair_fails_even_with_matching_override(self):
        self.write_baseline(Counter())
        self.write_override(selection=self.fingerprint())
        summary = self.root / "summary.md"
        code, out, err = self.slow_header_run(595, "--summary-file", str(summary))
        self.assertEqual(code, 5, err.splitlines()[-1])
        self.assertEqual(self.compiled, [])
        self.assertIn("insufficient time for even one", err)
        self.assertNotIn("strict ratchet ok", out)
        self.assertIn("status: insufficient_sample_budget", summary.read_text(encoding="utf-8"))

    def test_slow_header_scans_do_not_mask_a_sample_violation(self):
        self.violation()
        code, _, err = self.slow_header_run(400)
        self.assertEqual(code, sr.EXIT_VIOLATION, err.splitlines()[-1])
        self.assertIn(f"{TU} [clang] {TU} -Wshadow", err)

    def test_slow_header_scans_only_bound_the_unreviewed_sample(self):
        self.oversized()
        reviewed = [line for line in self.oversized_pairs() if line.startswith("gcc ")]
        self.write_reviewed(reviewed)
        code, _, err = self.slow_header_run(400)
        self.assertEqual(code, sr.EXIT_DEFERRED, err.splitlines()[-1])
        self.assertIn("41 unreviewed", err)
        self.assertTrue(0 < len(self.compiled) < sr.DEFAULT_MAX_PAIRS)
        self.assertTrue(all(unit.startswith("clang++:") for unit in self.compiled))
        # At the cap all remaining pairs are required. A partial run cannot pass.
        self.write_reviewed(sorted([*reviewed, f"clang {TU}"]))
        self.assertEqual(self.slow_header_run(400)[0], sr.EXIT_BUDGET)
        self.write_reviewed(self.oversized_pairs())
        self.assertEqual(self.slow_header_run(595)[0], 0)
        self.assertEqual(self.compiled, [])

    def test_wide_header_ci_matrix_covers_every_pair_and_catches_a_late_violation(self):
        self.write_baseline(Counter())
        output = self.root / "github-output"
        # 196 commands. One GCC-only source has two target variants whose
        # diagnostics count against the same baseline entry.
        self.entries["clang"] = [entry for entry in self.entries["clang"] if entry["file"] != self.tu]
        variant = next(e for e in self.entries["gcc"] if e["file"] == self.tu)
        self.entries["gcc"].append(dict(variant, arguments=[*variant["arguments"], "-DSECOND_TARGET"]))
        for event in ("pull_request", "push"):
            with self.subTest(event=event), mock.patch.dict(os.environ, {"GITHUB_EVENT_NAME": event}):
                patches = self.oversized(extra=97)
                self.compiled.clear()
                output.write_text("", encoding="utf-8")
                code, _, err = self.run_with(patches, "--committed-only", "--shard-output", str(output))
                self.assertEqual(code, 0, err)
                self.assertEqual(self.compiled, [])
                fields = dict(row.split("=", 1) for row in output.read_text(encoding="utf-8").splitlines())
                shards = json.loads(fields["matrix"])["include"]
                self.assertEqual(fields["sharded"], "true")
                self.assertEqual(len(shards), 6)
                for shard in shards:
                    before = len(self.compiled)
                    code, _, err = self.run_shard(shard)
                    self.assertEqual(code, 0, err)
                    self.assertTrue(0 < len(self.compiled) - before <= 40)
                self.assertEqual(len(self.compiled), 196)
                self.assertCountEqual(self.compiled, [pair.replace("gcc ", "g++:").replace("clang ", "clang++:")
                                                      for pair in self.oversized_pairs()])
                late = shards[-1]["units"][-1]
                self.output[late] = gcc_line(str(self.root / late), 1, "shadow")
                self.assertEqual(self.run_shard(shards[-1])[0], sr.EXIT_VIOLATION)
                self.output.clear()

    def run_shard(self, shard, *extra):
        label = shard["compiler"]
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = sr.main(["--root", str(self.root), f"--{label}-build-dir", f"build/{label}",
                            "--shard", json.dumps(shard), *extra])
        return code, out.getvalue(), err.getvalue()

    def test_nightly_matrix_finds_an_untouched_unit_even_with_an_empty_diff(self):
        self.write_baseline(Counter())
        # Clang alone builds OTHER, and both of its TU variants must stay in one shard.
        self.entries["gcc"] = [e for e in self.entries["gcc"] if e["file"] != self.other]
        variant = next(e for e in self.entries["clang"] if e["file"] == self.tu)
        self.entries["clang"].append(dict(variant, arguments=[*variant["arguments"], "-DALT"]))
        output = self.root / "matrix"
        code, _, err = self.main("--all", "--shard-output", str(output), "--max-pairs", "2")
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [])
        fields = dict(row.split("=", 1) for row in output.read_text(encoding="utf-8").splitlines())
        shards = json.loads(fields["matrix"])["include"]
        self.assertEqual(len(shards), 3)
        self.assertTrue(all(1 <= shard["commands"] <= 2 for shard in shards))
        for shard in shards:
            code, _, err = self.run_shard(shard)
            self.assertEqual(code, 0, err)
        self.assertCountEqual(self.compiled, [f"g++:{TU}", f"clang++:{TU}", f"clang++:{TU}",
                                              f"clang++:{OTHER}"])
        self.output[OTHER] = gcc_line(str(self.other), 1, "shadow")
        results = [self.run_shard(shard) for shard in shards]
        failures = [result for result in results if result[0]]
        self.assertEqual(len(failures), 1)
        self.assertEqual(failures[0][0], sr.EXIT_VIOLATION)
        self.assertIn(f"new diagnostic: {OTHER} [clang] {OTHER} -Wshadow", failures[0][2])
        self.assertEqual(self.changed_calls, [])

    def test_full_matrix_never_falls_back_to_inline_or_single_compiler_analysis(self):
        self.write_baseline(Counter())
        output = self.root / "matrix"
        code, _, err = self.main("--all", "--shard-output", str(output))
        self.assertEqual(code, 0, err)
        self.assertIn("sharded=true", output.read_text(encoding="utf-8"))
        self.entries["clang"] = [{"file": self.root / "src/server/main.cpp"}]
        code, _, err = self.main("--all", "--shard-output", str(output))
        self.assertEqual(code, sr.EXIT_ERROR, err)
        self.assertIn("both GCC and Clang", err)
        self.assertEqual(self.compiled, [])

    def test_pr_shard_marks_only_excess_diagnostics_in_files_outside_the_diff(self):
        self.write_baseline(Counter({(TU, "gcc", HEADER, "conversion"): 1}))
        self.changed = {self.tu}
        self.output[TU] = "\n".join([gcc_line(str(self.tu), 1, "shadow"),
                                     gcc_line(str(self.header), 2, "conversion"),
                                     gcc_line(str(self.header), 3, "conversion")])
        shard = dict(compiler="gcc", units=[TU], commands=1)
        summary = self.root / "summary"
        env = dict(GITHUB_EVENT_NAME="pull_request", GITHUB_BASE_REF="devel",
                   GITHUB_SERVER_URL="https://github.com", GITHUB_REPOSITORY="owner/project",
                   CI_STRICT_ISSUE="7")
        with mock.patch.dict(os.environ, env):
            code, _, err = self.run_shard(shard, "--base-ref", "base", "--summary-file", str(summary))
        self.assertEqual(code, sr.EXIT_VIOLATION, err)
        self.assertEqual(err.count("new diagnostic"), 2)
        sr.CT.changed_paths.assert_called_once_with(self.root, "base", False, False)
        text = summary.read_text(encoding="utf-8")
        self.assertIn("status: failed", text)
        self.assertIn(f"{TU} -Wshadow", text)
        inherited, = [line for line in text.splitlines() if "inherited from devel" in line]
        self.assertIn(f"{HEADER} -Wconversion (x1)", inherited)
        self.assertIn("[tracking issue](https://github.com/owner/project/issues/7)", inherited)

    def test_pr_summary_links_the_label_before_the_first_nightly_failure(self):
        with mock.patch.dict(os.environ, GITHUB_EVENT_NAME="pull_request", CI_STRICT_ISSUE="",
                             GITHUB_REPOSITORY="owner/project", GITHUB_SERVER_URL="https://github.com"):
            text = sr.shard_summary(self.root, "base", Counter({(TU, "gcc", HEADER, "shadow"): 1}))
        self.assertIn("inherited from devel", text)
        self.assertIn("https://github.com/owner/project/issues?q=is%3Aissue+label%3Astrict-sweep", text)

    def test_shard_never_claims_inheritance_on_push_or_unavailable_diff(self):
        self.write_baseline(Counter())
        self.violation()
        for event in ("push", "pull_request"):
            summary = self.root / event
            with mock.patch.dict(os.environ, GITHUB_EVENT_NAME=event, GITHUB_BASE_REF="devel"), \
                    mock.patch.object(sr.CT, "changed_paths", side_effect=OSError("no base")):
                code, _, err = self.run_shard(dict(compiler="gcc", units=[TU], commands=1),
                                              "--summary-file", str(summary))
            self.assertEqual(code, sr.EXIT_VIOLATION, err)
            self.assertNotIn("inherited from devel", summary.read_text(encoding="utf-8"))

    def test_ci_matrix_analyzes_even_reviewed_pairs_and_small_diffs_stay_inline(self):
        self.write_baseline(Counter())
        output = self.root / "github-output"
        self.changed = {self.tu}
        code, _, err = self.main("--shard-output", str(output), tu=None)
        self.assertEqual(code, 0, err)
        self.assertFalse(output.exists())
        self.assertEqual(len(self.compiled), 2)
        patches = self.oversized()
        self.write_reviewed(self.oversized_pairs())
        code, _, err = self.run_with(patches, "--shard-output", str(output))
        self.assertEqual(code, 0, err)
        fields = dict(row.split("=", 1) for row in output.read_text(encoding="utf-8").splitlines())
        shards = json.loads(fields["matrix"])["include"]
        self.assertCountEqual([f"{shard['compiler']} {unit}" for shard in shards for unit in shard["units"]],
                              self.oversized_pairs())

    def test_shard_cannot_drop_missing_units_or_exceed_the_pair_limit(self):
        self.write_baseline(Counter())
        for units in ([], [TU, TU], [TU, "test/ui/Missing.cpp"],
                      [f"test/ui/Unit{i}.cpp" for i in range(41)]):
            with self.subTest(units=units):
                code, _, err = self.run_shard(dict(compiler="gcc", units=units, commands=len(units)))
                self.assertEqual(code, sr.EXIT_ERROR, err)
                self.assertFalse(self.compiled)

        self.assertEqual(self.run_shard(dict(compiler="gcc", units=[TU], commands=2))[0], sr.EXIT_ERROR)
        self.assertFalse(self.compiled)

    def test_oversized_header_selection_fails_instead_of_passing_silently(self):
        self.write_baseline(Counter())
        code, out, err = self.run_with(self.oversized())
        self.assertEqual(code, sr.EXIT_DEFERRED)
        self.assertNotEqual(code, 0)
        self.assertIn("strict ratchet deferred", err)
        self.assertIn(f"{2 * (sr.DEFAULT_MAX_PAIRS + 1)} compiler-unit pairs", err)
        self.assertIn("NOT analyzed", err)
        self.assertIn("--all", err)
        self.assertIn(f"{DEFERRALS}/<slug>.json", err)
        self.assertNotIn(LEGACY, err)
        self.assertNotIn("time budget exhausted", err)
        self.assertNotIn("strict ratchet ok", out)

    def initial_history(self):
        def git(*args):
            return subprocess.run(["git", *args], cwd=self.root, check=True,
                                  capture_output=True, text=True, encoding="utf-8").stdout.strip()
        git("init", "--quiet", "-b", "main")
        git("config", "user.email", "test@example.invalid")
        git("config", "user.name", "Test")
        git("add", ".")
        git("commit", "--quiet", "-m", "previous main")
        return git

    def promotion_history(self):
        git = self.initial_history()
        git("checkout", "--quiet", "-b", "devel")
        self.header.write_text("// release changes\n", encoding="utf-8")
        git("commit", "--quiet", "-am", "ratcheted devel change")
        git("update-ref", "refs/remotes/origin/devel", "HEAD")
        git("checkout", "--quiet", "-b", "release/v1.2.3-rc.1")
        return git

    def test_promotion_pr_and_main_push_do_not_defer_oversized_release(self):
        self.write_baseline(Counter())
        patches = self.oversized()
        git = self.promotion_history()
        for event in ("pull_request", "push"):
            if event == "push":
                git("checkout", "--quiet", "main")
                git("merge", "--quiet", "--no-ff", "release/v1.2.3-rc.1", "-m", "Promotion")
            summary = self.root / "summary.md"
            with self.subTest(event=event), mock.patch.dict(os.environ, {
                    "GITHUB_EVENT_NAME": event, "GITHUB_BASE_REF": "main",
                    "GITHUB_HEAD_REF": "release/v1.2.3-rc.1", "GITHUB_REF": "refs/heads/main"}):
                code, out, err = self.run_with(patches, "--committed-only", "--summary-file", str(summary))
                self.assertEqual(code, 0, err)
                self.assertIn("promotion: units already ratcheted on devel", out)
                self.assertIn("promotion: units already ratcheted on devel", summary.read_text(encoding="utf-8"))
                self.assertEqual(self.compiled, [])

    def test_unproven_or_nonpromotion_context_keeps_the_limit(self):
        self.write_baseline(Counter())
        patches = self.oversized()
        git = self.promotion_history()
        for base, branch, committed in (("devel", "release/v1.2.3-rc.1", True),
                                        ("main", "topic", True),
                                        ("main", "release/v1.2.3-rc.1", False)):
            with self.subTest(base=base, branch=branch, committed=committed), mock.patch.dict(os.environ, {
                    "GITHUB_EVENT_NAME": "pull_request", "GITHUB_BASE_REF": base,
                    "GITHUB_HEAD_REF": branch}):
                self.assertEqual(self.run_with(patches, *(["--committed-only"] if committed else []))[0],
                                 sr.EXIT_DEFERRED)
        self.header.write_text("// release-only code must be ratcheted\n", encoding="utf-8")
        git("commit", "--quiet", "-am", "unratcheted change")
        with mock.patch.dict(os.environ, {"GITHUB_EVENT_NAME": "pull_request", "GITHUB_BASE_REF": "main",
                                         "GITHUB_HEAD_REF": "release/v1.2.3-rc.1"}):
            self.assertEqual(self.run_with(patches, "--committed-only")[0], sr.EXIT_DEFERRED)

    def test_promotion_allows_only_release_metadata_differences(self):
        self.write_baseline(Counter())
        self.oversized()
        git = self.promotion_history()
        (self.root / "VERSION").write_text("1.2.3-rc.1\n", encoding="utf-8")
        records = self.root / "docs/release-gates/v1.2.3-rc.1.json"
        records.parent.mkdir(parents=True)
        records.write_text("{}\n", encoding="utf-8")
        git("add", "VERSION", "docs")
        git("commit", "--quiet", "-m", "release metadata")
        arguments = dict(event="pull_request", base="main", branch="release/v1.2.3-rc.1")
        self.assertIsNotNone(sr.promotion_base(self.root, **arguments))
        # origin/devel may advance after the candidate was cut.
        git("checkout", "--quiet", "devel")
        self.header.write_text("// next development change\n", encoding="utf-8")
        git("commit", "--quiet", "-am", "next devel")
        git("update-ref", "refs/remotes/origin/devel", "HEAD")
        git("checkout", "--quiet", "release/v1.2.3-rc.1")
        self.assertIsNotNone(sr.promotion_base(self.root, **arguments))
        self.baseline.write_text("{}\n", encoding="utf-8")
        git("commit", "--quiet", "-am", "baseline tampering")
        self.assertIsNone(sr.promotion_base(self.root, **arguments))

    def test_a_deferred_selection_still_analyzes_a_deterministic_bounded_subset(self):
        self.write_baseline(Counter())
        runs = []
        for jobs in ("1", "3"):
            self.compiled.clear()
            self.assertEqual(self.run_with(self.oversized(), "--jobs", jobs)[0], sr.EXIT_DEFERRED)
            runs.append(sorted(self.compiled))
        self.assertEqual(runs[0], runs[1])
        self.assertEqual(len(runs[0]), sr.DEFAULT_MAX_PAIRS)
        # Path order interleaves the compilers, so the subset samples both.
        self.assertEqual({entry.split(":")[0] for entry in runs[0]}, {"g++", "clang++"})

    def test_a_violation_in_the_analyzed_subset_is_a_violation_not_just_a_deferral(self):
        self.write_baseline(Counter())
        self.violation()
        code, _, err = self.run_with(self.oversized())
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertIn(f"{TU} [gcc] {TU} -Wshadow", err)
        self.assertIn("deferred past them", err)

    def write_override(self, **fields):
        path = self.root / sr.DEFERRAL_OVERRIDE
        path.write_text(json.dumps({"schema": 1, "selection": "0" * 64, "reason": "reviewed", **fields}),
                        encoding="utf-8")
        self.changed.add(path)

    def fingerprint(self):
        err = self.run_with(self.oversized())[2]
        return re.search(r'"selection": "([0-9a-f]{64})"', err)[1]

    def record(self, name, data):
        path = self.root / DEFERRALS / name
        path.parent.mkdir(exist_ok=True)
        path.write_text(json.dumps(data), encoding="utf-8")
        self.changed.add(path)
        return path

    def exact_digest(self, pairs, *inputs):
        identities = [(name, hashlib.sha256((self.root / name).read_bytes().replace(b"\r\n", b"\n")).hexdigest())
                      for name in sorted(inputs)]
        data = json.dumps([sorted(pairs), identities], separators=(",", ":"))
        return hashlib.sha256(data.encode("utf-8")).hexdigest()

    def deferral_branches(self, legacy):
        """Two independent changes from one base, in this test's temporary checkout."""
        self.write_baseline(Counter())
        git = self.initial_history()
        for topic, source in (("audio", TU), ("render", OTHER)):
            git("checkout", "--quiet", "-b", topic, "main")
            (self.root / source).write_text("// changed\n", encoding="utf-8")
            digest = self.exact_digest([f"clang {source}", f"gcc {source}"], source)
            record = {"schema": 1, "selection": digest, "reason": f"reviewed {topic}"}
            if legacy:
                (self.root / LEGACY).write_text(json.dumps(record), encoding="utf-8")
            else:
                self.record(f"{topic}.json", record)
            git("add", source, "tools/ci")
            git("commit", "--quiet", "-m", topic)
        git("checkout", "--quiet", "-b", "devel", "audio")
        return git

    def test_single_deferral_path_has_an_add_add_conflict(self):
        git = self.deferral_branches(legacy=True)
        with self.assertRaises(subprocess.CalledProcessError):
            git("merge", "--no-edit", "render")
        self.assertEqual(git("diff", "--name-only", "--diff-filter=U"), LEGACY)

    def test_per_topic_deferrals_merge_and_each_matches_on_devel(self):
        git = self.deferral_branches(legacy=False)
        git("merge", "--no-edit", "render")
        # Comparing the merge with either parent selects just the other topic.
        for parent, topic in (("HEAD^1", "render"), ("HEAD^2", "audio")):
            with self.subTest(topic=topic), mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS), \
                    mock.patch.dict(os.environ, {"GITHUB_EVENT_NAME": "push", "GITHUB_REF": "refs/heads/devel"}):
                self.compiled.clear()
                code, _, err = self.main("--committed-only", "--base-ref", parent, "--max-pairs", "1",
                                         "--deferral-override", DEFERRALS, tu=None)
                self.assertEqual(code, 0, err)
                self.assertIn(f"{DEFERRALS}/{topic}.json", err)
                self.assertIn(f"reviewed {topic}", err)
                self.assertEqual(len(self.compiled), 1)

    def test_landed_review_cannot_hide_a_later_regression(self):
        self.write_baseline(Counter())
        self.record("landed.json", {"schema": 2, "reviewed": [f"clang {TU}", f"gcc {TU}"], "reason": "old run"})
        git = self.initial_history()
        self.tu.write_text("// changed again\n", encoding="utf-8")
        self.other.write_text("// reviewed this time\n", encoding="utf-8")
        self.record("render.json", {"schema": 2, "reviewed": [f"clang {OTHER}", f"gcc {OTHER}"], "reason": "new run"})
        git("add", TU, OTHER, DEFERRALS)
        git("commit", "--quiet", "-m", "change both units and review rendering")
        self.violation()
        with mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS):
            code, _, err = self.main("--committed-only", "--base-ref", "HEAD^", "--target", "HEAD^",
                                     "--max-pairs", "2", tu=None)
        self.assertEqual(code, sr.EXIT_VIOLATION, err)
        self.assertCountEqual(self.compiled, [f"clang++:{TU}", f"g++:{TU}"])
        self.assertIn(f"new diagnostic: {TU} [gcc]", err)
        self.assertIn("2 reviewed, 2 unreviewed", err)
        self.assertIn("ignored 1 inert", err)
        self.assertIn(f"{DEFERRALS}/landed.json", err)

    def test_devel_push_accepts_review_added_since_previous_tip(self):
        self.write_baseline(Counter())
        git = self.initial_history()
        self.tu.write_text("// reviewed\n", encoding="utf-8")
        self.record("audio.json", {"schema": 2, "reviewed": [f"clang {TU}", f"gcc {TU}"], "reason": "audio run"})
        git("add", TU, DEFERRALS)
        git("commit", "--quiet", "-m", "land audio review")
        with mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS), \
                mock.patch.dict(os.environ, {"GITHUB_EVENT_NAME": "push", "GITHUB_REF": "refs/heads/devel"}):
            code, _, err = self.main("--committed-only", "--base-ref", "HEAD^", "--target", "HEAD^",
                                     "--max-pairs", "1", tu=None)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [])
        self.assertIn("accepted reviewed override: 2 reviewed, 0 analyzed", err)
        self.assertIn(f"{DEFERRALS}/audio.json", err)

    def test_landed_exact_match_and_legacy_review_are_both_inert(self):
        self.write_baseline(Counter())
        digest = self.exact_digest([f"clang {TU}", f"gcc {TU}"], TU)
        self.record("exact.json", {"schema": 1, "selection": digest, "reason": "old exact review"})
        self.write_reviewed([f"gcc {TU}"])
        git = self.initial_history()
        self.tu.write_text("// same selection, new change\n", encoding="utf-8")
        git("commit", "--quiet", "-am", "edit audio")
        with mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS):
            code, _, err = self.main("--committed-only", "--base-ref", "HEAD^", "--max-pairs", "1", tu=None)
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.assertIn("ignored 2 inert", err)
        self.assertIn(f"{DEFERRALS}/exact.json", err)
        self.assertIn(LEGACY, err)

    def test_modified_legacy_and_new_record_follow_local_and_committed_selection(self):
        self.write_baseline(Counter())
        self.write_reviewed([f"clang {TU}"])
        git = self.initial_history()
        self.tu.write_text("// changed\n", encoding="utf-8")
        git("commit", "--quiet", "-am", "edit audio")
        self.write_reviewed([f"gcc {TU}"])
        self.record("audio.json", {"schema": 2, "reviewed": [f"clang {TU}"], "reason": "clang run"})
        args = ("--base-ref", "HEAD^", "--max-pairs", "1")
        with mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS):
            for state in ("unstaged and untracked", "staged"):
                with self.subTest(state=state):
                    if state == "staged":
                        git("add", LEGACY, DEFERRALS)
                    code, _, err = self.main(*args, "--committed-only", tu=None)
                    self.assertEqual(code, sr.EXIT_DEFERRED, err)
                    code, _, err = self.main(*args, tu=None)
                    self.assertEqual(code, 0, err)
                    self.assertIn("2 reviewed, 0 analyzed", err)
            git("commit", "--quiet", "-m", "update reviews")
            code, _, err = self.main("--base-ref", "HEAD~2", "--max-pairs", "1", "--committed-only", tu=None)
            self.assertEqual(code, 0, err)
            self.assertIn("2 reviewed, 0 analyzed", err)

    def test_many_inert_reviews_log_only_the_count_even_on_a_small_diff(self):
        self.write_baseline(Counter())
        for index in range(10):
            self.record(f"landed-{index}.json", {"schema": 2, "reviewed": [f"gcc {TU}"], "reason": "old run"})
        self.changed = {self.tu}
        code, _, err = self.main(tu=None)
        self.assertEqual(code, 0, err)
        self.assertIn("ignored 10 inert", err)
        self.assertNotIn("landed-", err)

    def test_committed_only_ignores_local_copies_of_pruned_and_edited_reviews(self):
        self.write_baseline(Counter())
        self.write_reviewed([f"clang {TU}"])
        git = self.initial_history()
        (self.root / LEGACY).unlink()
        self.tu.write_text("// changed\n", encoding="utf-8")
        self.record("audio.json", {"schema": 2, "reviewed": [f"gcc {TU}"], "reason": "gcc run"})
        git("add", TU, LEGACY, DEFERRALS)
        git("commit", "--quiet", "-m", "prune old review and check gcc")
        # Both paths are in the committed diff, but neither local copy should cover Clang.
        self.write_reviewed([f"clang {TU}"])
        local = self.record("audio.json", {"schema": 2, "reviewed": [f"clang {TU}", f"gcc {TU}"],
                                           "reason": "local run"})
        with mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS):
            for state in ("edited", "removed"):
                with self.subTest(state=state):
                    if state == "removed":
                        local.unlink()
                    self.compiled.clear()
                    code, _, err = self.main("--committed-only", "--base-ref", "HEAD^", "--max-pairs", "1", tu=None)
                    self.assertEqual(code, 0, err)
                    self.assertEqual(self.compiled, [f"clang++:{TU}"], err)
                    self.assertIn("gcc run", err)
                    self.assertNotIn("local run", err)

    def test_schema_2_union_deduplicates_and_only_credits_applicable_records(self):
        self.write_baseline(Counter())
        self.changed = {self.tu, self.other}
        self.record("stale.json", {"schema": 1, "selection": "f" * 64, "reason": "different selection"})
        self.record("old.json", {"schema": 2, "reviewed": ["gcc test/client/Old.cpp"], "reason": "old review"})
        self.record("audio.json", {"schema": 2, "reviewed": [f"clang {TU}", f"gcc {TU}"], "reason": "audio run"})
        self.record("clang.json", {"schema": 2, "reviewed": [f"clang {TU}", f"clang {OTHER}"], "reason": "clang run"})
        code, _, err = self.main("--max-pairs", "1", tu=None)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [f"g++:{OTHER}"])
        self.assertIn("3 reviewed, 1 analyzed", err)
        self.assertIn("audio run", err)
        self.assertIn("clang run", err)
        self.assertNotIn("old review", err)
        self.assertNotIn("different selection", err)

    def test_exact_match_keeps_its_full_sample_alongside_pair_reviews(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        self.record("audio.json", {"schema": 2, "reviewed": [f"clang {TU}"], "reason": "clang run"})
        digest = self.exact_digest([f"clang {TU}", f"gcc {TU}"], TU)
        self.record("exact.json", {"schema": 1, "selection": digest, "reason": "exact review"})
        code, _, err = self.main("--max-pairs", "1", tu=None)
        self.assertEqual(code, 0, err)
        self.assertIn("exact review", err)
        self.assertEqual(self.compiled, [f"clang++:{TU}"])

    def test_legacy_file_contributes_alongside_directory_even_with_ci_argument(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        self.write_reviewed([f"gcc {TU}"])
        self.record("audio.json", {"schema": 2, "reviewed": [f"clang {TU}"], "reason": "clang run"})
        code, _, err = self.main("--max-pairs", "1", "--deferral-override", DEFERRALS, tu=None)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [])
        self.assertIn(LEGACY, err)
        self.assertIn("clang run", err)
        # An explicitly selected single file still isolates a local review.
        code, _, err = self.main("--max-pairs", "1", "--deferral-override", LEGACY, tu=None)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [f"clang++:{TU}"])

    def test_malformed_record_after_exact_match_fails_closed_and_names_the_file(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        digest = self.exact_digest([f"clang {TU}", f"gcc {TU}"], TU)
        self.record("exact.json", {"schema": 1, "selection": digest, "reason": "reviewed"})
        path = self.record("later.json", {})
        self.changed.remove(path)  # Even an unchanged record on the base must validate.
        for content in ("{", '{"schema": 1, "selection": "short", "reason": "reviewed"}',
                        '{"schema": 2, "reviewed": ["gcc .."], "reason": "reviewed"}'):
            with self.subTest(content=content):
                path.write_text(content, encoding="utf-8")
                code, _, err = self.main("--max-pairs", "1", tu=None)
                self.assertEqual(code, sr.EXIT_ERROR, err)
                self.assertIn(f"{DEFERRALS}/later.json", err)
                self.assertEqual(self.compiled, [])

    def test_small_diff_cannot_land_a_broken_record(self):
        self.write_baseline(Counter())
        self.changed = {self.root / LEGACY}
        self.write_override(reason="")
        self.record("audio.json", {"schema": 2, "reviewed": [f"gcc {TU}"], "reason": "checked"})
        code, _, err = self.main(tu=None)
        self.assertEqual(code, sr.EXIT_ERROR, err)
        self.assertIn(LEGACY, err)

    def test_invalid_record_names_fail_on_read_and_write(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        for name in ("Audio.json", "a_b.json", "-audio.json", "pr-" + "1" * 3 + ".json", "a" * 65 + ".json"):
            with self.subTest(name=name):
                path = self.record(name, {"schema": 2, "reviewed": [f"gcc {TU}"], "reason": "reviewed"})
                for flags in ((), ("--deferral-override", f"{DEFERRALS}/{name}")):
                    code, _, err = self.main("--max-pairs", "1", *flags, tu=None)
                    self.assertEqual(code, sr.EXIT_ERROR, err)
                    self.assertIn(name, err)
                path.unlink()
                code, _, err = self.main("--write-reviewed-override", f"{DEFERRALS}/{name}",
                                         "--reason", "reviewed", tu=None)
                self.assertEqual(code, sr.EXIT_ERROR, err)
                self.assertIn(name, err)
                self.assertFalse(path.exists())

    def test_writer_requires_a_filename_directly_under_the_deferral_directory(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        for target in (DEFERRALS, f"{DEFERRALS}/nested/audio.json"):
            with self.subTest(target=target):
                code, _, err = self.main("--write-reviewed-override", target, "--reason", "checked", tu=None)
                self.assertEqual(code, sr.EXIT_ERROR, err)
                self.assertIn("<slug>.json", err)
                self.assertFalse((self.root / target).exists())
                self.assertEqual(self.compiled, [])

    def test_writer_creates_directory_and_default_loader_reuses_the_new_record(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        relative = f"{DEFERRALS}/audio-v2.json"
        code, _, err = self.main("--write-reviewed-override", relative, "--reason", "local run", tu=None)
        self.assertEqual(code, 0, err)
        self.assertEqual(len(self.compiled), 2)
        self.compiled.clear()
        self.changed.add(self.root / relative)
        code, _, err = self.main("--max-pairs", "1", tu=None)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [])
        self.assertIn(relative, err)

    def test_a_committed_override_for_the_exact_selection_accepts_the_deferral_and_logs_it(self):
        self.write_baseline(Counter())
        self.write_override(selection=self.fingerprint(), reason="mechanical rename reviewed in full")
        self.compiled.clear()
        summary = self.root / "summary.md"
        code, out, err = self.run_with(self.oversized(), "--summary-file", str(summary))
        self.assertEqual(code, 0)
        self.assertEqual(len(self.compiled), sr.DEFAULT_MAX_PAIRS)
        self.assertIn("accepted by the committed override", err)
        self.assertIn("mechanical rename reviewed in full", err)
        self.assertIn("accepted deferral", out)
        for text in (out, err, summary.read_text(encoding="utf-8")):
            self.assertIn("schema 1", text)

    def test_edit_to_unsampled_source_invalidates_exact_selection(self):
        self.write_baseline(Counter())
        self.changed = {self.tu, self.other}
        args = ("--max-pairs", "1")
        code, _, err = self.main(*args, tu=None)
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.write_override(selection=re.search(r'"selection": "([0-9a-f]{64})"', err)[1])
        self.assertEqual(self.main(*args, tu=None)[0], 0)
        self.other.write_text("// different unsampled input\n", encoding="utf-8")
        self.assertEqual(self.main(*args, tu=None)[0], sr.EXIT_DEFERRED)
        self.assertNotIn(f"g++:{OTHER}", self.compiled)

    def test_partial_selection_rejects_changed_header_with_same_consumers(self):
        self.write_baseline(Counter())
        self.write_override(selection=self.fingerprint())
        self.assertEqual(self.run_with(self.oversized())[0], 0)
        self.header.write_text("// different input\n", encoding="utf-8")
        self.assertEqual(self.run_with(self.oversized())[0], sr.EXIT_DEFERRED)

    def test_exact_selection_uses_committed_inputs_only_in_ci(self):
        self.write_baseline(Counter())
        git = self.initial_history()
        self.tu.write_text("// reviewed input\n", encoding="utf-8")
        self.record("audio.json", {"schema": 1, "selection": self.exact_digest([f"clang {TU}", f"gcc {TU}"], TU),
                                   "reason": "reviewed"})
        git("add", TU, DEFERRALS)
        git("commit", "--quiet", "-m", "review audio")
        self.tu.write_text("// uncommitted change\n", encoding="utf-8")
        args = ("--base-ref", "HEAD^", "--max-pairs", "1")
        with mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS):
            self.assertEqual(self.main(*args, tu=None)[0], sr.EXIT_DEFERRED)
            code, _, err = self.main(*args, "--committed-only", tu=None)
            self.assertEqual(code, 0, err)

    def test_an_override_for_another_selection_or_a_malformed_one_does_not_accept(self):
        self.write_baseline(Counter())
        self.write_override(selection="f" * 64)
        self.assertEqual(self.run_with(self.oversized())[0], sr.EXIT_DEFERRED)
        fingerprint = self.fingerprint()
        for bad in ({"reason": " "}, {"extra": 1}, {"schema": 2}):
            with self.subTest(bad=bad):
                self.write_override(selection=fingerprint, **bad)
                self.assertEqual(self.run_with(self.oversized())[0], sr.EXIT_ERROR)

    def test_the_selection_fingerprint_names_the_pairs_not_their_order(self):
        pairs = [f"gcc {TU}", f"clang {OTHER}"]
        inputs = sr.selection_inputs(self.root, {self.tu, self.other})
        expected = self.exact_digest(pairs, TU, OTHER)
        self.assertEqual(sr.selection_fingerprint(pairs, inputs), expected)
        self.assertEqual(sr.selection_fingerprint(pairs[::-1], inputs), expected)
        self.assertNotEqual(sr.selection_fingerprint(pairs[:1], inputs), expected)
        self.assertNotEqual(sr.selection_fingerprint(pairs, inputs[:1]), expected)

    def write_reviewed(self, reviewed, **fields):
        data = {"schema": 2, "reviewed": reviewed, "reason": "checked locally", **fields}
        (self.root / sr.DEFERRAL_OVERRIDE).write_text(json.dumps(data), encoding="utf-8")
        self.changed.add(self.root / sr.DEFERRAL_OVERRIDE)

    def oversized_pairs(self):
        """The header consumers built by oversized(), excluding the unrelated Draw.cpp."""
        return sorted(f"{label} {entry['file'].relative_to(self.root).as_posix()}"
                      for label, entries in self.entries.items() for entry in entries if entry["file"] != self.other)

    def test_reviewed_superset_analyzes_nothing_and_counts_unused_pairs(self):
        self.write_baseline(Counter())
        patches = self.oversized()
        pairs = self.oversized_pairs()
        self.write_reviewed(sorted([*pairs, f"gcc {OTHER}", "clang test/ui/Removed.cpp"]))
        code, out, err = self.run_with(patches)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [])
        self.assertIn(f"accepted reviewed override: {len(pairs)} reviewed, 0 analyzed", out + err)
        self.assertIn("2 ignored", out + err)

    def test_grown_selection_defers_with_schema_1_and_analyzes_only_four_new_pairs_with_schema_2(self):
        self.write_baseline(Counter())
        patches = self.oversized()
        # Only one compiler is new for each of these four files.
        new = {f"clang src/luminumbra_client/audio/Unit{i}.cpp" for i in range(4)}
        reviewed = sorted(set(self.oversized_pairs()) - new)
        self.write_override(selection=self.exact_digest(reviewed, HEADER))
        self.assertEqual(self.run_with(patches)[0], sr.EXIT_DEFERRED)
        self.assertEqual(len(self.compiled), sr.DEFAULT_MAX_PAIRS)
        self.compiled.clear()
        self.write_reviewed(reviewed)
        summary = self.root / "summary.md"
        code, out, err = self.run_with(patches, "--summary-file", str(summary))
        self.assertEqual(code, 0, err)
        self.assertCountEqual(self.compiled, [pair.replace("clang ", "clang++:") for pair in new])
        self.assertIn(f"accepted reviewed override: {len(reviewed)} reviewed, 4 analyzed", out + err)
        self.assertIn("checked locally", out + err)
        report = summary.read_text(encoding="utf-8")
        self.assertIn("schema 2", report)
        for line in (out + err + report).splitlines():
            if "override" in line:
                self.assertIn("schema 2", line)

    def test_more_than_the_limit_unreviewed_still_defers_after_a_bounded_sample(self):
        self.write_baseline(Counter())
        patches = self.oversized()
        self.write_reviewed([pair for pair in self.oversized_pairs() if pair.startswith("gcc ")])
        code, out, err = self.run_with(patches)
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.assertEqual(len(self.compiled), sr.DEFAULT_MAX_PAIRS)
        self.assertTrue(all(pair.startswith("clang++:") for pair in self.compiled))
        self.assertIn("schema 2", err)
        self.assertIn(f"{sr.DEFAULT_MAX_PAIRS + 1} unreviewed", err)
        self.assertIn("extend the reviewed list after a full local run", err)
        self.assertIn(f"{DEFERRALS}/<slug>.json", err)
        self.assertIn(self.exact_digest(self.oversized_pairs(), HEADER), err)
        self.assertNotIn("accepted reviewed override", out + err)

    def test_reviewed_pairs_do_not_hide_a_violation_at_the_limit_or_skip_a_small_selection(self):
        self.write_baseline(Counter())
        patches = self.oversized()
        pairs = self.oversized_pairs()
        self.write_reviewed([pair for pair in pairs if pair.startswith("gcc ") or pair == f"clang {TU}"])
        # The last Clang path is outside the original bounded sample.
        paths = [pair.removeprefix("clang ") for pair in pairs
                 if pair.startswith("clang ") and pair != f"clang {TU}"]
        self.assertEqual(len(paths), sr.DEFAULT_MAX_PAIRS)
        self.output[paths[-1]] = gcc_line(str(self.root / paths[-1]), 1, "shadow")
        code, out, err = self.run_with(patches)
        self.assertEqual(code, sr.EXIT_VIOLATION, err)
        self.assertIn(f"{paths[-1]} [clang]", err)
        self.assertCountEqual(self.compiled, [f"clang++:{path}" for path in paths])
        self.assertNotIn("accepted reviewed override", out + err)
        self.compiled.clear()
        self.changed = {self.tu}
        self.assertEqual(self.main("--max-pairs", "2", tu=None)[0], 0)
        self.assertCountEqual(self.compiled, [f"g++:{TU}", f"clang++:{TU}"])

    def test_duplicate_reviewed_key_cannot_replace_the_reviewed_list(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        text = '{"schema": 2, "reviewed": [], "reviewed": ["gcc ' + TU + '"], "reason": "reviewed"}'
        (self.root / sr.DEFERRAL_OVERRIDE).write_text(text, encoding="utf-8")
        self.assertEqual(self.main("--max-pairs", "1", tu=None)[0], sr.EXIT_ERROR)

    def test_malformed_reviewed_overrides_are_rejected(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        pair = f"gcc {TU}"
        for bad in ({"extra": True}, {"selection": "old"}, {"reason": " \t"}, {"reason": 2},
                    {"schema": 2.0}, {"schema": True}, {"schema": 3}, {"reviewed": pair},
                    {"reviewed": [pair, pair]}, {"reviewed": [pair, f"clang {TU}"]}):
            with self.subTest(bad=bad):
                self.write_reviewed(**{"reviewed": [pair], **bad})
                self.assertEqual(self.main("--max-pairs", "1", tu=None)[0], sr.EXIT_ERROR)
        for entry in (None, 1, [], "", "gcc", "clang ", "gcc  file.cpp", "gcc file.cpp ", "msvc file.cpp",
                      "gcc /file.cpp", "gcc C:/file.cpp", "gcc ..", "gcc ./file.cpp", "gcc src/../file.cpp",
                      "gcc src//file.cpp", "gcc src/", "gcc src\\file.cpp", "gcc a\nb.cpp", "gcc a\0b.cpp"):
            with self.subTest(entry=entry):
                self.write_reviewed([entry])
                self.assertEqual(self.main("--max-pairs", "1", tu=None)[0], sr.EXIT_ERROR)

    def test_writer_records_exactly_the_full_clean_selection_in_fingerprint_order(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        args = ("--write-reviewed-override", sr.DEFERRAL_OVERRIDE, "--reason", "checked locally")
        for options, paths in ((("--max-pairs", "2"), [TU]), (("--all", "--max-pairs", "1"), [TU, OTHER])):
            with self.subTest(options=options):
                self.compiled.clear()
                code, out, err = self.main(*args, *options, tu=None)
                self.assertEqual(code, 0, err)
                data = json.loads((self.root / sr.DEFERRAL_OVERRIDE).read_text(encoding="utf-8"))
                pairs = sorted(f"{label} {path}" for label in sr.COMPILERS for path in paths)
                self.assertEqual(data, {"schema": 2, "reviewed": pairs, "reason": "checked locally"})
                self.assertEqual(len(self.compiled), len(pairs))
                self.assertIn("schema 2", out + err)

    def test_writer_checks_the_diff_even_when_a_promotion_could_reuse_devel(self):
        self.write_baseline(Counter())
        self.changed = {self.tu}
        with mock.patch.object(sr, "promotion_base", return_value="devel"):
            code, out, err = self.main("--committed-only", "--write-reviewed-override", "review.json",
                                       "--reason", "checked locally", tu=None)
        self.assertEqual(code, 0, err)
        self.assertNotIn(sr.PROMOTION_MESSAGE, out)
        self.assertCountEqual(self.compiled, [f"g++:{TU}", f"clang++:{TU}"])
        data = json.loads((self.root / "review.json").read_text(encoding="utf-8"))
        self.assertEqual(data["reviewed"], [f"clang {TU}", f"gcc {TU}"])

    def test_writer_refuses_partial_or_failing_runs_and_preserves_the_previous_file(self):
        self.write_baseline(Counter())
        self.changed = {self.tu, self.other}
        self.write_reviewed([f"clang {OTHER}", f"gcc {OTHER}"])
        path = self.root / sr.DEFERRAL_OVERRIDE
        before = path.read_text(encoding="utf-8")
        args = ("--write-reviewed-override", sr.DEFERRAL_OVERRIDE, "--reason", "rechecked")
        for options in (("--max-pairs", "2"), ("--tu", TU), ("--shrink-only",), ("--all", "--seed")):
            with self.subTest(options=options):
                self.assertEqual(self.main(*args, *options, tu=None)[0], sr.EXIT_ERROR)
                self.assertEqual(path.read_text(encoding="utf-8"), before)
        for reason in ((), ("--reason", "  ")):
            with self.subTest(reason=reason):
                self.assertEqual(self.main(*args[:2], *reason, tu=None)[0], sr.EXIT_ERROR)
                self.assertEqual(path.read_text(encoding="utf-8"), before)
        with mock.patch.object(sr.CT.CiBudget, "remaining", return_value=-1.0):
            self.assertEqual(self.main(*args, tu=None)[0], sr.EXIT_BUDGET)
        self.assertEqual(path.read_text(encoding="utf-8"), before)
        self.violation()
        self.assertEqual(self.main(*args, tu=None)[0], sr.EXIT_VIOLATION)
        self.assertEqual(path.read_text(encoding="utf-8"), before)

    def test_the_pair_limit_is_adjustable_and_deferral_never_hides_a_bounded_selection(self):
        self.write_baseline(Counter())
        self.changed = {self.header}
        code, out, err = self.run_with(self.real_selection({self.tu}), "--max-pairs", "1")
        self.assertEqual((code, len(self.compiled)), (sr.EXIT_DEFERRED, 1))
        self.assertIn("deferred", err)
        self.compiled.clear()
        code, out, err = self.run_with(self.real_selection({self.tu}), "--max-pairs", "2")
        self.assertEqual(code, 0)
        self.assertEqual(len(self.compiled), 2)
        self.assertNotIn("deferred", out + err)

    def per_compiler_dependencies(self, consumers):
        """Real selection where each compiler's database sees its own consumers of the header."""
        def dependencies(entry):
            label = "clang" if "clang" in entry["arguments"][0] else "gcc"
            found = {entry["file"]}
            if entry["file"] in consumers[label]:
                found.add(self.header)
            return found
        return [mock.patch.object(sr.CT, "select", REAL_SELECT),
                mock.patch.object(sr.CT, "dependencies", side_effect=dependencies),
                mock.patch.object(sr.CT, "configured_header_inputs", return_value=({}, True))]

    def fast_scans(self, patches):
        """Run the fast-checks producer, deferring replay after the real selector."""
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        scans = Path(temporary.name) / "scans.json"
        output = scans.with_name("output")
        self.write_baseline(Counter())
        (self.root / ".clang-tidy").touch()
        (self.root / "scripts").mkdir()
        (self.root / "scripts/tidy.sh").touch()
        helper = self.root / "tools/ci/check_tidy_suppressions.py"
        helper.parent.mkdir(parents=True, exist_ok=True)
        helper.touch()
        log = io.StringIO()
        with contextlib.ExitStack() as stack, contextlib.redirect_stderr(log), contextlib.redirect_stdout(log), \
                mock.patch.object(sr.CT.subprocess, "check_output", return_value=b""), \
                mock.patch.object(sr.CT, "ci_cache_key", return_value="fake"), \
                mock.patch.object(sr.CT, "CI_REPLAY_VARIANT_BUDGET", 1):
            for patch in patches:
                stack.enter_context(patch)
            code = sr.CT.main(["ci", "--root", str(self.root), "--build-dir", "build/gcc",
                               "--clang-build-dir", "build/clang", "--scan-file", str(scans),
                               "--output", str(output)])
        self.assertEqual(code, 0, log.getvalue())
        digest = hashlib.sha256(scans.read_bytes()).hexdigest()
        self.assertEqual(output.read_text(encoding="utf-8").strip(), f"scan_sha256={digest}")
        return ["--scan-file", str(scans), "--scan-sha256", digest]

    def reuse_fast_scans(self, patches):
        options = self.fast_scans(patches)
        with mock.patch.object(sr.CT, "dependencies", side_effect=AssertionError("unexpected rescan")), \
                mock.patch.object(sr.CT, "select", REAL_SELECT), \
                mock.patch.object(sr.CT, "configured_header_inputs", return_value=({}, True)):
            return self.main("--committed-only", *options, tu=None)

    def test_fast_scans_preserve_the_full_sample_and_fingerprint(self):
        self.initial_history()
        code, _, err = self.reuse_fast_scans(self.oversized())
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.assertEqual(len(self.compiled), sr.DEFAULT_MAX_PAIRS)
        fingerprint = self.exact_digest(self.oversized_pairs(), HEADER)
        self.assertIn(fingerprint, err)
        self.assertIn("reusing", err)

    def test_fast_scans_preserve_compiler_specific_consumers_after_sorting(self):
        self.changed = {self.header}
        patches = self.per_compiler_dependencies({"gcc": {self.tu}, "clang": {self.other}})
        code, _, err = self.reuse_fast_scans(patches)
        self.assertEqual(code, 0, err)
        self.assertCountEqual(self.compiled, [f"clang++:{OTHER}", f"g++:{TU}"])

    def test_unusable_fast_scans_rescan_both_databases_and_find_new_consumers(self):
        self.changed = {self.header}
        options = self.fast_scans(self.real_selection({self.tu}))
        scans = Path(options[1])
        self.output[OTHER] = gcc_line(str(self.header), 12, "shadow")

        def expect_rescan(reason, *flags, digest=options[-1]):
            with self.subTest(reason=reason), mock.patch.object(sr.CT, "select", REAL_SELECT), \
                    mock.patch.object(sr.CT, "configured_header_inputs", return_value=({}, True)), \
                    mock.patch.object(sr.CT, "dependencies",
                                      side_effect=lambda e: {e["file"], self.header}) as scan:
                self.compiled.clear()
                code, _, err = self.main(*flags, *options[:-1], digest, tu=None)
                self.assertEqual(scan.call_count, 4, err)
                self.assertEqual(len(self.compiled), 4)
                self.assertEqual(code, sr.EXIT_VIOLATION, err)
                self.assertIn(f"{OTHER} [clang]", err)

        expect_rescan("local edit")
        expect_rescan("missing step output", "--committed-only", digest="")
        expect_rescan("wrong digest", "--committed-only", digest="0" * 64)
        entry = self.entries["clang"][0]
        with mock.patch.dict(entry, arguments=[*entry["arguments"], "-DOTHER"]):
            expect_rescan("changed command", "--committed-only")
        generated = self.root / "build/new.h"
        generated.touch()
        expect_rescan("new generated file", "--committed-only")
        generated.unlink()
        data = json.loads(scans.read_bytes())
        data["scans"]["clang"].pop()
        scans.write_text(json.dumps(data), encoding="utf-8")
        expect_rescan("missing variant", "--committed-only", digest=hashlib.sha256(scans.read_bytes()).hexdigest())
        scans.write_bytes(b"truncated")
        expect_rescan("corrupt file", "--committed-only")
        scans.unlink()
        expect_rescan("missing file", "--committed-only")

    def test_a_clang_only_consumer_of_a_changed_header_is_kept(self):
        self.write_baseline(Counter())
        clang_only = self.root / "src/luminumbra_client/audio/ClangOnly.cpp"
        clang_only.write_text("// clean\n", encoding="utf-8")
        self.entries["clang"].append({"file": clang_only, "directory": self.root / "build/seed",
                                      "arguments": ["/usr/bin/clang++", str(clang_only)]})
        self.changed = {self.header}
        patches = self.per_compiler_dependencies({"gcc": {self.tu}, "clang": {self.tu, self.other, clang_only}})
        code, out, _ = self.run_with(patches)
        self.assertEqual(code, 0)
        self.assertEqual(sorted(self.compiled), sorted([
            f"g++:{TU}", f"clang++:{TU}", f"clang++:{OTHER}", "clang++:src/luminumbra_client/audio/ClangOnly.cpp"]))
        self.assertIn("4 compiler-unit pairs analyzed", out)

    def test_a_gcc_only_consumer_is_not_compiled_by_clang(self):
        self.write_baseline(Counter())
        self.changed = {self.header}
        code, _, _ = self.run_with(self.per_compiler_dependencies({"gcc": {self.tu, self.other}, "clang": {self.tu}}))
        self.assertEqual(code, 0)
        self.assertEqual(sorted(self.compiled), sorted([f"g++:{TU}", f"g++:{OTHER}", f"clang++:{TU}"]))

    def with_template(self, consumers, *, external=False):
        """A changed header template whose generated header only some units reach."""
        template = self.root / TEMPLATE
        template.parent.mkdir(parents=True, exist_ok=True)
        template.write_text("// generated\n", encoding="utf-8")
        outputs = {}
        for label in sr.COMPILERS:
            header = self.root / GENERATED.replace("build/", f"build/{label}/")
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text(f"// {label}\n", encoding="utf-8")
            stamp = header.with_name(header.name + ".sha256")
            stamp.write_text("".join(hashlib.sha256(p.read_bytes()).hexdigest() + "\n"
                                     for p in (template, header)), encoding="ascii")
            outputs[label] = header

        def dependencies(entry):
            label = "clang" if "clang" in entry["arguments"][0] else "gcc"
            generated = self.root / "vendor/core/EngineVersion.h" if external else outputs[label]
            return {entry["file"], generated} if entry["file"] in consumers else {entry["file"]}
        self.changed = {template}
        return [mock.patch.object(sr.CT, "select", REAL_SELECT),
                mock.patch.object(sr.CT, "dependencies", side_effect=dependencies),
                mock.patch.object(sr.CT, "configured_header_inputs", return_value=({}, True))]

    def test_external_header_with_same_suffix_is_not_a_template_consumer(self):
        self.write_baseline(Counter())
        code, _, err = self.run_with(self.with_template({self.tu}, external=True))
        self.assertEqual(code, 0, err)
        self.assertEqual(self.compiled, [])

    def test_external_header_with_same_suffix_is_not_an_owned_diagnostic(self):
        self.write_baseline(Counter())
        patches = self.with_template({self.tu})
        self.output[TU] = gcc_line(str(self.root / "vendor/core/EngineVersion.h"), 4, "conversion")
        code, out, err = self.run_with(patches)
        self.assertEqual(code, 0, err)
        self.assertIn("2 third-party ignored", out)

    def test_template_edit_requires_reconfigure_before_scanning(self):
        self.write_baseline(Counter())
        patches = self.with_template({self.tu})
        template = self.root / TEMPLATE
        original = template.stat()
        template.write_text("// edited after configure\n", encoding="utf-8")
        os.utime(template, ns=(original.st_atime_ns, original.st_mtime_ns))
        with mock.patch.object(sr.CT, "dependencies") as scan:
            code, _, err = self.main(tu=None)
        self.assertEqual(code, sr.EXIT_ERROR, err)
        self.assertIn(TEMPLATE, err)
        self.assertIn("cmake -S", err)
        scan.assert_not_called()
        self.assertEqual(self.compiled, [])
        template.write_text("// generated\n", encoding="utf-8")
        self.assertEqual(self.run_with(patches)[0], 0)

    def test_wrong_generated_output_in_second_build_requires_reconfigure(self):
        self.write_baseline(Counter())
        self.with_template({self.tu})
        header = self.root / GENERATED.replace("build/", "build/clang/")
        header.write_text("// stale\n", encoding="utf-8")
        code, _, err = self.main()
        self.assertEqual(code, sr.EXIT_ERROR, err)
        self.assertIn("build/clang", err.replace("\\", "/"))
        self.assertIn("cmake -S", err)
        self.assertEqual(self.compiled, [])

    def test_a_header_template_change_selects_the_units_that_include_the_generated_header(self):
        self.write_baseline(Counter())
        code, out, _ = self.run_with(self.with_template({self.tu}))
        self.assertEqual(code, 0)
        self.assertEqual(sorted(self.compiled), [f"clang++:{TU}", f"g++:{TU}"])
        self.assertIn("2 compiler-unit pairs analyzed", out)

    def test_a_template_nobody_includes_selects_nothing(self):
        self.write_baseline(Counter())
        code, out, _ = self.run_with(self.with_template(set()))
        self.assertEqual((code, self.compiled), (0, []))
        self.assertIn("0 compiler-unit pairs", out)

    def test_a_generated_header_diagnostic_fails_the_ratchet_against_its_template(self):
        self.write_baseline(Counter())
        patches = self.with_template({self.tu})
        self.output[TU] = gcc_line(str(self.root / GENERATED.replace("build/", "build/{compiler}/")), 4, "conversion")
        code, _, err = self.run_with(patches)
        self.assertEqual(code, sr.EXIT_VIOLATION)
        self.assertIn(f"{TU} [gcc] {TEMPLATE} -Wconversion", err)
        self.assertIn(f"{TU} [clang] {TEMPLATE} -Wconversion", err)

    def test_a_baselined_generated_header_diagnostic_is_quiet(self):
        self.write_baseline(Counter({(TU, "gcc", TEMPLATE, "conversion"): 1,
                                     (TU, "clang", TEMPLATE, "conversion"): 1}))
        patches = self.with_template({self.tu})
        self.output[TU] = gcc_line(str(self.root / GENERATED.replace("build/", "build/{compiler}/")), 4, "conversion")
        self.assertEqual(self.run_with(patches)[0], 0)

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

    # Deferrals that survive base-branch unit changes. The scenario below mirrors
    # the CI pull-request merge: main plays devel, "topic" is the pull request,
    # HEAD^1 is the base and HEAD^2 the branch tip the author ran locally.
    CMAKE = "test/CMakeLists.txt"
    ADDED = "src/luminumbra_client/audio/Added.cpp"
    REMOVED = "src/luminumbra_client/audio/Removed.cpp"

    def add_unit(self, relative):
        path = self.root / relative
        path.write_text("// unit\n", encoding="utf-8")
        for label in sr.COMPILERS:
            compiler = "/usr/bin/" + ("g++" if label == "gcc" else "clang++")
            self.entries[label].append({"file": path, "directory": self.root / "build/seed",
                                        "arguments": [compiler, str(path)]})
        return path

    def remove_unit(self, relative):
        path = self.root / relative
        path.unlink()
        for label in sr.COMPILERS:
            self.entries[label][:] = [entry for entry in self.entries[label] if entry["file"] != path]

    def consumers(self, full):
        """Every unit consumes the header (a full-tree selection), or every unit except Draw.cpp."""
        def dependencies(entry):
            return {entry["file"], self.header} if full or entry["file"] != self.other else {entry["file"]}
        return [mock.patch.object(sr.CT, "select", REAL_SELECT),
                mock.patch.object(sr.CT, "dependencies", side_effect=dependencies),
                mock.patch.object(sr.CT, "configured_header_inputs", return_value=({}, True)),
                mock.patch.object(sr.CT, "changed_paths", REAL_CHANGED_PATHS),
                mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "false", "GITHUB_EVENT_NAME": "pull_request",
                                             "GITHUB_BASE_REF": "devel", "GITHUB_HEAD_REF": "topic"})]

    def topic_history(self, full=True, extra_units=()):
        """A pull request that edits a shared header and its own CMake registration."""
        self.write_baseline(Counter())
        cmake = self.root / self.CMAKE
        cmake.parent.mkdir(parents=True, exist_ok=True)
        cmake.write_text("".join(f"add_test(existing_{index})\n" for index in range(8)), encoding="utf-8")
        for relative in extra_units:
            self.add_unit(relative)
        git = self.initial_history()
        git("checkout", "--quiet", "-b", "topic")
        self.header.write_text("// shared header edit\n", encoding="utf-8")
        with cmake.open("a", encoding="utf-8") as stream:
            stream.write("add_test(topic_registration)\n")
        git("commit", "--quiet", "-am", "topic edits header and cmake")
        return git

    def local_suggestion(self, full=True):
        """Run the documented local command at the branch tip and return the suggested schema 1 record."""
        code, _, err = self.run_with(self.consumers(full), "--base-ref", "main", "--max-pairs", "1")
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        return json.loads(re.search(r' as (\{"schema": 1, .*?\}) for review', err)[1])

    def commit_record(self, git, data, message="record deferral"):
        self.record("topic.json", data)
        git("add", DEFERRALS)
        git("commit", "--quiet", "-m", message)

    def ci_merge(self, git):
        git("checkout", "--quiet", "--detach", "main")
        git("merge", "--quiet", "--no-ff", "--no-edit", "topic")

    def ci_run(self, full=True, *extra):
        self.compiled.clear()
        return self.run_with(self.consumers(full), "--committed-only", "--base-ref", "HEAD^1",
                             "--max-pairs", "1", *extra)

    def test_full_tree_deferral_survives_a_devel_unit_addition(self):
        # Detector: before full_tree_inputs, the record suggested at the branch
        # tip pinned the unit list, so this devel-only addition rejected it (exit 4).
        git = self.topic_history()
        record = self.local_suggestion()
        self.commit_record(git, {**record, "reason": "cmake registration selects every unit"})
        git("checkout", "--quiet", "main")
        self.add_unit(self.ADDED)
        git("add", self.ADDED)
        git("commit", "--quiet", "-m", "devel adds an unrelated unit")
        self.ci_merge(git)
        code, out, err = self.ci_run()
        self.assertEqual(code, 0, err)
        self.assertIn("full_tree_inputs", record)
        self.assertIn(f"{DEFERRALS}/topic.json (full_tree_inputs {record['full_tree_inputs']})", err)
        self.assertIn("cmake registration selects every unit", err)
        self.assertIn("accepted deferral (schema 1)", out)
        self.assertNotIn("warning", err)
        self.assertEqual(len(self.compiled), 1)

    def test_full_tree_inputs_ignore_devel_edits_elsewhere_in_a_shared_cmake_file(self):
        git = self.topic_history()
        self.commit_record(git, {**self.local_suggestion(), "reason": "reviewed"})
        git("checkout", "--quiet", "main")
        cmake = self.root / self.CMAKE
        cmake.write_text(cmake.read_text(encoding="utf-8").replace("existing_0", "devel_renamed"), encoding="utf-8")
        self.add_unit(self.ADDED)
        git("add", ".")
        git("commit", "--quiet", "-m", "devel registers and renames tests")
        self.ci_merge(git)
        code, _, err = self.ci_run()
        self.assertEqual(code, 0, err)
        self.assertIn("full_tree_inputs", err)

    def test_full_tree_inputs_change_when_the_pull_requests_own_inputs_change(self):
        for edit in ("cmake", "header", "new cmake input", "unsampled source"):
            with self.subTest(edit=edit):
                self.setUp()
                git = self.topic_history()
                if edit == "unsampled source":
                    self.other.write_text("// first edit\n", encoding="utf-8")
                record = self.local_suggestion()
                self.commit_record(git, {**record, "reason": "reviewed"})
                if edit == "cmake":
                    cmake = self.root / self.CMAKE
                    cmake.write_text(cmake.read_text(encoding="utf-8").replace("topic_registration", "renamed"),
                                     encoding="utf-8")
                elif edit == "header":
                    self.header.write_text("// a different shared header edit\n", encoding="utf-8")
                elif edit == "unsampled source":
                    self.other.write_text("// second edit\n", encoding="utf-8")
                else:
                    (self.root / "cmake").mkdir()
                    (self.root / "cmake/extra.cmake").write_text("set(EXTRA ON)\n", encoding="utf-8")
                git("add", ".")
                git("commit", "--quiet", "-m", "topic changes its own inputs")
                self.assertNotEqual(self.local_suggestion(), record)
                self.ci_merge(git)
                code, _, err = self.ci_run()
                self.assertEqual(code, sr.EXIT_DEFERRED, err)
                self.assertIn(f"No schema 1 record matched ({DEFERRALS}/topic.json)", err)
                self.assertIn(f"--refresh-deferral {DEFERRALS}/topic.json", err)

    def test_full_tree_inputs_never_cover_a_partial_selection(self):
        git = self.topic_history()
        record = self.local_suggestion()
        self.commit_record(git, {**record, "reason": "reviewed"})
        self.ci_merge(git)
        self.assertEqual(self.ci_run(full=True)[0], 0)
        code, _, err = self.ci_run(False)
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.assertIn('as {"schema": 1, "selection": ', err)

    def test_a_full_tree_selection_without_changed_inputs_pins_the_unit_list(self):
        self.write_baseline(Counter())
        self.changed = {self.tu, self.other}
        code, _, err = self.main("--max-pairs", "1", tu=None)
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.assertIn('as {"schema": 1, "selection": ', err)
        self.assertNotIn("full_tree_inputs", err)

    def test_untracked_inputs_fingerprint_like_their_commit(self):
        self.write_baseline(Counter())
        git = self.initial_history()
        git("checkout", "--quiet", "-b", "topic")
        path = self.root / "cmake/extra.cmake"
        path.parent.mkdir()
        for content in (b"set(EXTRA ON)\n", b"set(EXTRA ON)", b""):
            with self.subTest(content=content):
                path.write_bytes(content)
                changed = {path, self.header}
                local = sr.full_tree_inputs_fingerprint(self.root, "main", changed, committed_only=False)
                git("add", "cmake")
                git("commit", "--quiet", "--allow-empty", "-m", "commit the input")
                committed = sr.full_tree_inputs_fingerprint(self.root, "main", changed, committed_only=True)
                self.assertEqual(local, committed)
                git("reset", "--quiet", "--soft", "main")
                git("rm", "--quiet", "--cached", "cmake/extra.cmake")
        self.assertIsNone(sr.full_tree_inputs_fingerprint(self.root, "main", {self.tu}, committed_only=True))

    def test_pair_only_selection_records_validate_but_require_refresh(self):
        git = self.topic_history()
        self.local_suggestion()
        self.ci_merge(git)
        digest = hashlib.sha256("\n".join(sorted(f"{label} {path}" for label in sr.COMPILERS
                                                 for path in (TU, OTHER))).encode()).hexdigest()
        git("checkout", "--quiet", "topic")
        self.commit_record(git, {"schema": 1, "selection": digest, "reason": "legacy exact review"})
        self.ci_merge(git)
        code, _, err = self.ci_run()
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.assertIn(f"--refresh-deferral {DEFERRALS}/topic.json", err)
        self.assertNotIn("warning", err)

    def test_stale_selection_from_devel_unit_changes_passes_with_the_replacement(self):
        for full, change in ((True, "added"), (False, "added"), (False, "removed")):
            with self.subTest(full=full, change=change):
                self.setUp()
                git = self.topic_history(extra_units=(self.REMOVED,))
                tip = self.local_suggestion(full)
                pairs = [f"{label} {path}" for label in sr.COMPILERS
                         for path in (TU, self.REMOVED, *([OTHER] if full else []))]
                previous = self.exact_digest(pairs, HEADER, self.CMAKE)
                self.commit_record(git, {"schema": 1, "selection": previous, "reason": "reviewed inputs"})
                git("checkout", "--quiet", "main")
                if change == "added":
                    self.add_unit(self.ADDED)
                else:
                    self.remove_unit(self.REMOVED)
                git("add", "-A", "src")
                git("commit", "--quiet", "-m", f"devel {change} a unit")
                self.ci_merge(git)
                with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}):
                    stack = contextlib.ExitStack()
                    with stack:
                        for patch in self.consumers(full)[:-1]:
                            stack.enter_context(patch)
                        code, out, err = self.main("--committed-only", "--base-ref", "HEAD^1", "--max-pairs", "1",
                                                   tu=None)
                self.assertEqual(code, 0, err)
                self.assertIn(f"strict ratchet warning: {DEFERRALS}/topic.json pins the stale selection {previous}",
                              err)
                self.assertIn("::warning title=Strict ratchet stale deferral::", out)
                self.assertIn(f"--refresh-deferral {DEFERRALS}/topic.json", err)
                self.assertIn("(stale_selection ", err)
                replacement = json.loads(re.search(r"Replace the record with (\{.*?\}) or run", err)[1])
                self.assertEqual(replacement["reason"], "reviewed inputs")
                if full:
                    self.assertEqual(replacement["full_tree_inputs"], tip["full_tree_inputs"])
                else:
                    self.assertIn("selection", replacement)
                    self.assertNotEqual(replacement["selection"], previous)

    def test_a_stale_selection_is_only_excused_by_base_side_unit_changes(self):
        git = self.topic_history(extra_units=(self.REMOVED,))
        tip = self.local_suggestion(False)
        # The pull request itself adds a consumer after its record was written.
        self.commit_record(git, {**tip, "reason": "outdated review"})
        self.add_unit(self.ADDED)
        git("add", self.ADDED)
        git("commit", "--quiet", "-m", "topic adds a consumer")
        self.ci_merge(git)
        code, _, err = self.ci_run(False)
        self.assertEqual(code, sr.EXIT_DEFERRED, err)
        self.assertNotIn("stale selection", err)
        # Outside a merge of the base, a moved selection is never excused.
        git("checkout", "--quiet", "topic")
        code, _, err = self.ci_run(False, "--base-ref", "main")
        self.assertEqual(code, sr.EXIT_DEFERRED, err)

    def test_refresh_rewrites_a_schema_1_record_in_place(self):
        git = self.topic_history()
        path = self.record("topic.json", {"schema": 1, "selection": "0" * 64, "reason": "keep this reason"})
        code, out, err = self.run_with(self.consumers(True), "--base-ref", "main", "--max-pairs", "1",
                                       "--refresh-deferral", f"{DEFERRALS}/topic.json")
        self.assertEqual(code, 0, err)
        self.assertIn("full-tree selection", out)
        data = json.loads(path.read_text(encoding="utf-8"))
        self.assertEqual(set(data), {"schema", "full_tree_inputs", "reason"})
        self.assertEqual((data["schema"], data["reason"]), (1, "keep this reason"))
        self.assertEqual(self.compiled, [])
        # The refreshed local record is what the local gate now accepts.
        code, _, err = self.run_with(self.consumers(True), "--base-ref", "main", "--max-pairs", "1")
        self.assertEqual(code, 0, err)
        self.assertIn(f"(full_tree_inputs {data['full_tree_inputs']})", err)
        code, out, _ = self.run_with(self.consumers(True), "--base-ref", "main", "--max-pairs", "1",
                                     "--refresh-deferral", f"{DEFERRALS}/topic.json")
        self.assertEqual(code, 0)
        self.assertIn("already pins the current full_tree_inputs", out)
        code, out, err = self.run_with(self.consumers(False), "--base-ref", "main", "--max-pairs", "1",
                                       "--refresh-deferral", f"{DEFERRALS}/topic.json")
        self.assertEqual(code, 0, err)
        self.assertIn("partial selection", out)
        selection = json.loads(path.read_text(encoding="utf-8"))["selection"]
        code, _, err = self.run_with(self.consumers(False), "--base-ref", "main", "--max-pairs", "1")
        self.assertEqual(code, 0, err)
        self.assertIn(f"(selection {selection})", err)
        git("add", ".")
        git("commit", "--quiet", "-m", "refreshed record")
        self.ci_merge(git)
        self.assertEqual(self.ci_run(False)[0], 0)
        code, out, _ = self.run_with(self.consumers(False), "--base-ref", "main", "--max-pairs", "9",
                                     "--refresh-deferral", f"{DEFERRALS}/topic.json")
        self.assertEqual(code, 0)
        self.assertIn("is not needed and was left unchanged", out)

    def test_refresh_refuses_schema_2_missing_records_and_other_modes(self):
        self.topic_history()
        self.record("topic.json", {"schema": 2, "reviewed": [f"gcc {TU}"], "reason": "reviewed"})
        for flags, message in (((), "only schema 1"), (("--all",), "needs the full diff"),
                               (("--tu", TU), "needs the full diff")):
            with self.subTest(flags=flags):
                code, _, err = self.run_with(self.consumers(True), "--base-ref", "main", *flags,
                                             "--refresh-deferral", f"{DEFERRALS}/topic.json")
                self.assertEqual(code, sr.EXIT_ERROR, err)
                self.assertIn(message, err)
        code, _, err = self.run_with(self.consumers(True), "--refresh-deferral", f"{DEFERRALS}/missing.json")
        self.assertEqual(code, sr.EXIT_ERROR)
        self.assertIn("expected an existing regular file", err)

    def test_schema_1_records_pin_exactly_one_fingerprint(self):
        digest = "a" * 64
        for data, valid in (({"schema": 1, "full_tree_inputs": digest, "reason": "r"}, True),
                            ({"schema": 1, "selection": digest, "full_tree_inputs": digest, "reason": "r"}, False),
                            ({"schema": 1, "full_tree_inputs": digest.upper(), "reason": "r"}, False),
                            ({"schema": 1, "reason": "r"}, False),
                            ({"schema": 2, "full_tree_inputs": digest, "reason": "r"}, False)):
            with self.subTest(data=data):
                content = json.dumps(data).encode()
                if valid:
                    self.assertEqual(sr.parse_override("x.json", content)["full_tree_inputs"], digest)
                else:
                    with self.assertRaises(sr.RatchetError):
                        sr.parse_override("x.json", content)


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
            paths = sr.diff_paths(args, self.root)
            units = sr.select_units(args, self.root, budget, {"gcc": [self.entry]}, paths)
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
