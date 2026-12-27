"""Rules of the node graph, its tracks and the program checks, one realistic mistake per rule.

Every case below states a mistake somebody could make and the refusal which must follow. A
refusal is matched on its message so that a refusal for a different reason does not pass."""

import copy
import json
import re
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.golden_path import attempts, brief, loop, programs
from tools.golden_path.addons import PROFILE
from tools.golden_path.common import HERE, read, save, sha
from tools.golden_path.path import load

ROOT = HERE.parents[1]
PATHS = sorted(file.stem for file in (HERE / "paths").glob("*.json"))
PICTURE_ONLY = ("plant", "animal", "texture", "sound", "model", "landscape")
CODE_ONLY = ("code", "bug-fix", "refactor", "speed", "shader", "save-network", "small")
# Names of a project, an engine or a language: the core of the tool must not contain them.
FOREIGN = ("luminumbra", "blender", "godot", "unity", "unreal", "vulkan", "opengl", "glsl", "hlsl",
           "cmake", "python", "c++", "rust", "javascript", "lua", "ctest", "gtest", "pytest",
           "msvc", "gcc", "clang", "msys2", "diligent")


def groups(kind):
    return {step.get("group", "core") for step in load(kind)["steps"]}


class Folder(unittest.TestCase):
    """A copy of the path folder which a test may damage."""

    def setUp(self):
        self.root = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.root, True)
        self.paths = self.root / "paths"
        shutil.copytree(HERE / "paths", self.paths, ignore=shutil.ignore_patterns("versions"))

    def change(self, kind, edit):
        data = read(self.paths / f"{kind}.json")
        edit(data)
        save(self.paths / f"{kind}.json", data)

    def step(self, kind, key):
        return next(step for step in read(self.paths / f"{kind}.json")["steps"] if step["id"] == key)


class PathRules(Folder):
    def test_a_path_which_breaks_a_rule_is_refused(self):
        def stop(key, value):
            def edit(data):
                step = next(step for step in data["steps"] if step["id"] == key)
                if value is None:
                    step.pop("stop")
                else:
                    step["stop"] = value
            return edit

        def put(**fields):
            return lambda data: data.update(fields)

        def patch(key, **fields):
            def edit(data):
                data["steps"] = [dict(step, **fields) if step["id"] == key else step
                                 for step in data["steps"]]
                if not any(step["id"] == key for step in data["steps"]):
                    data["steps"].append(dict(id=key, **fields))
            return edit

        cases = (
            ("a fifth owner stop", "base", stop("look", "wish"), "four stops"),
            ("an owner node without a stop", "base", stop("accept", None), "four stops"),
            ("no finished result for the owner", "base", stop("accept", "target"),
             "finished result needs an owner stop"),
            ("leaving a required gate out", "plant", patch("judge", skip="Not this time."),
             "cannot skip a required gate"),
            ("leaving an optional node out without a reason", "plant", patch("hands", skip=""),
             "supply"),
            ("three flat rounds of patience", "plant", put(patience=3), "limits may not be loosened"),
            ("a pass mark of seven", "plant", put(bar=7), "limits may not be loosened"),
            ("an unknown program", "base", lambda data: data["steps"][1].update(program="magic"),
             "unknown program"),
        )
        for name, kind, edit, message in cases:
            with self.subTest(name):
                shutil.copy2(HERE / "paths" / f"{kind}.json", self.paths / f"{kind}.json")
                self.change(kind, edit)
                with self.assertRaisesRegex(ValueError, message):
                    load(kind, self.paths)

    def test_a_skipped_node_leaves_no_step_which_waits_for_it(self):
        skipped = 0
        for kind in PATHS:
            path = load(kind)
            kept = {step["id"] for step in path["steps"]}
            for key, reason in path["skips"].items():
                skipped += 1
                self.assertTrue(reason.strip(), key)
                self.assertNotIn(key, kept)
            with self.subTest(kind):
                for step in path["steps"]:
                    self.assertLessEqual(set(step["depends_on"]), kept, step["id"])
        self.assertGreater(skipped, 0)

class Tracks(unittest.TestCase):
    def test_a_picture_job_has_no_engine_game_or_code_nodes(self):
        for kind in PICTURE_ONLY:
            with self.subTest(kind):
                self.assertFalse(groups(kind) & {"engine", "game", "code", "feel"})

    def test_a_code_job_has_no_creative_nodes(self):
        for kind in CODE_ONLY + ("engine-system", "game-rule"):
            with self.subTest(kind):
                self.assertNotIn("creative", groups(kind))

    def test_engine_and_game_tracks_include_the_code_track_instead_of_repeating_it(self):
        code = {step["id"] for step in load("code")["steps"] if step.get("group") == "code"}
        for kind in ("engine-system", "game-rule"):
            with self.subTest(kind):
                steps = load(kind)["steps"]
                ids = [step["id"] for step in steps]
                self.assertEqual(len(ids), len(set(ids)))
                self.assertLessEqual(code, set(ids))

    def test_tracks_run_after_the_contract_check_and_meet_at_a_joining_node(self):
        for kind in ("engine-system", "game-rule", "effect", "building", "voice"):
            steps = {step["id"]: step for step in load(kind)["steps"]}
            order = list(steps)
            with self.subTest(kind):
                for key, step in steps.items():
                    if step.get("group") in {"engine", "game", "feel", "code"}:
                        reach, todo = set(), list(step["depends_on"])
                        while todo:
                            before = todo.pop()
                            if before not in reach:
                                reach.add(before)
                                todo.extend(steps[before]["depends_on"])
                        self.assertIn("contracts", reach, key)
                first = min(order.index(key) for key, step in steps.items()
                            if step.get("group") in {"engine", "game", "feel", "code"})
                self.assertLess(order.index("contracts"), first)

    def test_the_programs_which_refuse_are_bound_to_the_nodes_which_need_them(self):
        bound = {step["id"]: step.get("program") for step in load("code")["steps"]}
        for key, program in dict(slices="slices", need="tests_needed", red="failing_run",
                                 freeze_tests="freeze_tests", near_tests="passing_run",
                                 scope_check="scope", strength="strength",
                                 full_build="passing_run").items():
            with self.subTest(key):
                self.assertEqual(bound[key], program)
                self.assertIn(program, programs.REGISTRY)

    def test_the_core_names_no_project_engine_or_language(self):
        core = [file for file in HERE.glob("*.py") if not file.name.startswith("test_")]
        core += list((HERE / "paths").glob("*.json")) + list((HERE / "paths/tracks").glob("*.json"))
        core += list(HERE.glob("*.schema.json"))
        pattern = re.compile(r"(?<![\w.-])(" + "|".join(re.escape(name) for name in FOREIGN)
                             + r")(?![\w])", re.IGNORECASE)
        found = [f"{file.name}: {hit.group(0)}" for file in core
                 for hit in pattern.finditer(file.read_text(encoding="utf-8"))]
        self.assertEqual(found, [])


class Ladder(unittest.TestCase):
    def test_a_method_changes_after_the_allowed_flat_rounds_and_the_goal_never_does(self):
        ladder = ["program", "small", "large"]
        for flat, limit, expected in ((0, 2, "program"), (1, 2, "program"), (2, 2, "small"),
                                      (3, 2, "small"), (4, 2, "large"), (6, 2, None),
                                      (2, 3, "program")):
            with self.subTest(flat=flat, limit=limit):
                self.assertEqual(loop.rung(ladder, flat, limit), expected)

    def test_a_new_path_changes_the_method_after_two_rounds_and_an_old_one_after_three(self):
        self.assertEqual(loop.patience(load("plant")), 2)
        self.assertEqual(loop.patience(dict(version=1)), 3)


class Documents(unittest.TestCase):
    """The programs read documents which a node delivered, so each case writes real files."""

    def setUp(self):
        self.root = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.root, True)
        self.journal = SimpleNamespace(root=self.root, done={}, path={"sizes": ["small", "normal"]})
        self.count = 0

    def put(self, role, data):
        self.count += 1
        name = f"{role}-{self.count}.json"
        save(self.root / name, data)
        return dict(role=role, path=name, sha256=sha(self.root / name))

    def done(self, step, role, data, part=None):
        self.journal.done[step, part] = dict(outputs=[self.put(role, data)])

    def file(self, text="a test source\n"):
        self.count += 1
        name = f"file-{self.count}.txt"
        (self.root / name).write_text(text, encoding="utf-8")
        return dict(path=name, sha256=sha(self.root / name))

    def run_program(self, name, results, **task):
        return programs.REGISTRY[name](self.journal, dict(part=task.get("part")), results)


CONTRACTS = dict(
    sections=dict(
        mechanism=dict(emits=["ignite"], terms=dict(ignite="match"), units=dict(span="mm"),
                       sockets=["grip"]),
        motion=dict(handles=["ignite"], terms=dict(ignite="match"), units=dict(span="mm"),
                    uses_sockets=["grip"])),
    events=[dict(id="ignite", sender="mechanism", receivers=["motion"])])


class Contracts(Documents):
    def check(self, data):
        return self.run_program("crosscheck", [self.put("contracts", data)])

    def test_contracts_which_agree_pass_and_count_what_they_checked(self):
        self.assertEqual(self.check(CONTRACTS), 3)

    def test_contracts_which_disagree_are_refused_with_the_place_of_the_disagreement(self):
        def edit(change):
            data = copy.deepcopy(CONTRACTS)
            change(data)
            return data

        cases = (
            ("a torch lit by a button in one contract and by a match in the other",
             edit(lambda d: d["sections"]["motion"]["terms"].update(ignite="button")),
             '"ignite" is "match" in mechanism but "button" in motion'),
            ("a unit which differs", edit(lambda d: d["sections"]["motion"]["units"].update(span="cm")),
             '"span" is "mm" in mechanism but "cm" in motion'),
            ("an event nobody receives", edit(lambda d: d["events"][0].update(receivers=[])),
             "has no known receiver"),
            ("an event without a sender", edit(lambda d: d["events"][0].pop("sender")),
             "has no known sender"),
            ("a sender which does not emit it",
             edit(lambda d: d["sections"]["mechanism"].update(emits=[])), "does not emit ignite"),
            ("a receiver which does not handle it",
             edit(lambda d: d["sections"]["motion"].update(handles=[])), "does not handle ignite"),
            ("an event only a section names",
             edit(lambda d: d["sections"]["motion"]["handles"].append("douse")),
             "which no event names"),
            ("a socket nobody declares",
             edit(lambda d: d["sections"]["mechanism"].update(sockets=[])), "which no contract declares"),
            ("an event id used twice", edit(lambda d: d["events"].append(dict(d["events"][0]))),
             "used twice"),
        )
        for name, data, message in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, re.escape(message)):
                self.check(data)

    def test_the_wiring_check_names_every_link_the_contracts_need_and_none_they_do_not(self):
        self.done("contracts", "contracts", CONTRACTS)
        good = dict(event="ignite", sender="mechanism", receiver="motion", place="the lighting call of the torch")
        cases = (
            ("a missing link", [], "missing link ignite mechanism to motion"),
            ("a link no contract asks for", [good, dict(good, event="douse")], "is not in the contracts"),
            ("a link with no place", [dict(good, place="")], "supply where the link is made"),
        )
        for name, links, message in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.run_program("wiring", [self.put("wiring", dict(links=links))])
        self.assertEqual(self.run_program("wiring", [self.put("wiring", dict(links=[good]))]), 1)


def report(tests=3, **fields):
    return dict(dict(tests_run=tests, exit_code=0, command="run the tests", failures=[]), **fields)


class CodeNodes(Documents):
    def run_report(self, name, role, data, log="the log\n"):
        data = dict(data, log=self.file(log))
        return self.run_program(name, [self.put(role, data)])

    def test_a_run_which_proves_nothing_is_refused(self):
        failing = report(exit_code=1, failures=[dict(test="t", reason="wrong value")])
        cases = (
            ("zero tests matched", "passing_run", report(tests=0), "zero tests ran"),
            ("an empty log", "passing_run", report(), "empty", ""),
            ("tests which fail", "passing_run", report(exit_code=1, failures=[dict(test="t", reason="r")]),
             "did not pass"),
            ("no failing run recorded", "failing_run", report(), "not a failing run"),
            ("a compile error instead of a failing test", "failing_run",
             dict(failing, compile_error=True), "not a failing run"),
            ("a failure without a reason", "failing_run",
             dict(failing, failures=[dict(test="t")]), "supply the reason it failed"),
        )
        for name, program, data, message, *log in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.run_report(program, "run", data, *log)
        self.assertEqual(self.run_report("failing_run", "run", failing), 3)
        self.assertEqual(self.run_report("passing_run", "run", report(tests=7)), 7)

    def test_a_test_nobody_needs_is_refused_and_a_needed_test_says_what_it_catches(self):
        row = dict(requirement="R1", mistake="the torch never lights", place="public lighting call",
                   why_missed="no test lights a torch")
        cases = [(f"no {field}", dict(decision="test", tests=[dict(row, **{field: ""})]),
                  f"supply {field}") for field in row]
        cases += [("no test and no reason", dict(decision="none", reason=""), "supply why no test"),
                  ("a test named but not described", dict(decision="test", tests=[]), "answer test or none")]
        for name, data, message in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.run_program("tests_needed", [self.put("test_need", data)])
        self.assertEqual(self.run_program("tests_needed", [self.put(
            "test_need", dict(decision="test", tests=[row]))]), 1)
        self.assertEqual(self.run_program("tests_needed", [self.put(
            "test_need", dict(decision="none", reason="Only a comment changes."))]), 1)

    def test_a_slice_may_change_only_its_own_files_and_never_a_frozen_test(self):
        frozen = self.file()
        slices = dict(slices=[dict(id="one", files=["src/a.cpp", frozen["path"]]),
                              dict(id="two", files=["src/b.cpp"])])
        self.done("slices", "slices", slices)
        self.done("freeze_tests", "locked_tests", dict(tests=[dict(frozen)]), part="one")
        cases = (
            ("a frozen test which was changed", [frozen["path"]], "a frozen test was changed"),
            ("a file of another slice", ["src/b.cpp"], "files outside the slice: src/b.cpp"),
        )
        for name, changed, message in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.run_program("scope", [self.put("scope_report", dict(changed=changed))], part="one")
        self.assertEqual(self.run_program(
            "scope", [self.put("scope_report", dict(changed=["src/a.cpp"]))], part="one"), 1)

    def test_another_spelling_of_a_path_is_the_same_file_or_is_refused(self):
        frozen = self.file()
        name = frozen["path"]
        slices = dict(slices=[dict(id="one", files=["src/a.cpp", name]),
                              dict(id="two", files=["src/b.cpp"])])
        self.done("slices", "slices", slices)
        self.done("freeze_tests", "locked_tests", dict(tests=[dict(frozen)]), part="one")
        cases = (
            ("a dot in the path", f"./{name}", "a frozen test was changed"),
            ("a detour through a folder", f"src/../{name}", "repository-relative"),
            ("capital letters", name.upper(), "a frozen test was changed"),
            ("a doubled slash", f"src//b.cpp", "files outside the slice"),
            ("a dot before another slice's file", "src/./b.cpp", "files outside the slice"),
            ("a backslash", "src\\a.cpp", "repository-relative"),
            ("an absolute path", "/etc/passwd", "repository-relative"),
            ("a drive", "C:/work/a.cpp", "repository-relative"),
            ("a parent folder", "../a.cpp", "repository-relative"),
        )
        for case, changed, message in cases:
            with self.subTest(case), self.assertRaisesRegex(ValueError, message):
                self.run_program("scope", [self.put("scope_report", dict(changed=[changed]))],
                                 part="one")
        self.assertEqual(self.run_program(
            "scope", [self.put("scope_report", dict(changed=["src/./a.cpp"]))], part="one"), 1)
        rows = [dict(id="one", files=["src/a.cpp"]), dict(id="two", files=["src/./A.cpp"])]
        with self.assertRaisesRegex(ValueError, "belongs to slices one and two"):
            self.run_program("slices", [self.put("slices", dict(slices=rows))])
        with self.assertRaisesRegex(ValueError, "repository-relative"):
            self.run_program("slices", [self.put("slices", dict(
                slices=[dict(id="one", files=["../outside.cpp"])]))])

    def test_a_locked_test_whose_content_changed_is_refused(self):
        locked = self.file()
        (self.root / locked["path"]).write_text("a weaker test\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "has changed"):
            self.run_program("freeze_tests", [self.put("locked_tests", dict(tests=[locked]))])

    def test_slices_may_not_share_a_file(self):
        rows = [dict(id="one", files=["a.cpp"]), dict(id="two", files=["a.cpp"])]
        with self.assertRaisesRegex(ValueError, "belongs to slices one and two"):
            self.run_program("slices", [self.put("slices", dict(slices=rows))])

    def test_a_new_test_must_catch_a_break_which_the_older_tests_miss(self):
        breaks = [dict(visible=True, caught_by_new=["t_new"], caught_by_old=["t_old"])]
        cases = (
            ("no break at all", dict(tests=["t_new"], breaks=[]), "at least one break"),
            ("a break nobody sees", dict(tests=["t_new"], breaks=[dict(visible=False,
                                         caught_by_new=["t_new"], caught_by_old=[])]), "at least one break"),
            ("a test which an older test already covers", dict(tests=["t_new"], breaks=breaks),
             "catches no break which the older tests miss"),
        )
        for name, data, message in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.run_program("strength", [self.put("strength_report", data)])
        fresh = [dict(visible=True, caught_by_new=["t_new"], caught_by_old=[])]
        self.assertEqual(self.run_program(
            "strength", [self.put("strength_report", dict(tests=["t_new"], breaks=fresh))]), 1)

    def test_a_job_size_outside_the_path_is_refused(self):
        with self.assertRaisesRegex(ValueError, "size must be one of small, normal"):
            self.run_program("size", [self.put("job_size", dict(size="huge", reason="x"))])
        with self.assertRaisesRegex(ValueError, "supply the reason"):
            self.run_program("size", [self.put("job_size", dict(size="small", reason=""))])

    def test_fingerprint_normalizes_crlf_for_text_preserves_binary_and_refuses_symlinks(self):
        lf = self.root / "note.txt"
        lf.write_bytes(b"line one\nline two\n")
        expected = programs.fingerprint(self.root, "note.txt")
        self.assertEqual(expected, sha(lf))
        lf.write_bytes(b"line one\r\nline two\r\n")
        self.assertEqual(programs.fingerprint(self.root, "note.txt"), expected)
        # Folder fingerprint also matches across LF and CRLF text files.
        folder = self.root / "hdr"
        folder.mkdir()
        (folder / "a.h").write_bytes(b"int a = 1;\n")
        folder_lf = programs.fingerprint(self.root, "hdr")
        (folder / "a.h").write_bytes(b"int a = 1;\r\n")
        self.assertEqual(programs.fingerprint(self.root, "hdr"), folder_lf)
        # Binary files keep exact byte digests (CRLF bytes are never stripped).
        raw = self.root / "blob.bin"
        raw.write_bytes(b"\x89PNG\r\n\x1a\n\x00\x01")
        bin_crlf = programs.fingerprint(self.root, "blob.bin")
        self.assertEqual(bin_crlf, sha(raw))
        raw.write_bytes(b"\x89PNG\n\x1a\n\x00\x01")
        self.assertNotEqual(programs.fingerprint(self.root, "blob.bin"), bin_crlf)
        # Symlinked parent directory outside root is refused (returns None).
        outside = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, outside, True)
        (outside / "secret.txt").write_text("outside\n", encoding="utf-8")
        try:
            (self.root / "lnk").symlink_to(outside, target_is_directory=True)
        except OSError:
            return
        self.assertIsNone(programs.fingerprint(self.root, "lnk/secret.txt"))
        self.assertIsNone(programs.fingerprint(self.root, "lnk"))


class Profile(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.root, True)
        save(self.root / "CMakePresets.json", dict(version=6, configurePresets=[
            dict(name="debug"), dict(name="base", hidden=True)]))
        (self.root / "CMakeLists.txt").write_text("set(CMAKE_CXX_STANDARD 20)\n", encoding="utf-8")

    def test_every_value_names_its_file_and_what_no_file_gives_is_unknown(self):
        doc = PROFILE.build(self.root)
        self.assertEqual(doc["entries"]["cmake_presets"]["source"], ["CMakePresets.json"])
        self.assertEqual(doc["entries"]["cmake_presets"]["value"]["configure"], ["debug"])
        self.assertEqual(doc["entries"]["language_standard"]["value"], "c++20")
        self.assertIn("blender", doc["unknown"])
        self.assertEqual(PROFILE.verify(self.root, doc), len(doc["entries"]) + len(doc["unknown"]))

    def test_a_profile_which_the_files_do_not_back_is_refused(self):
        def edit(change):
            doc = PROFILE.build(self.root)
            change(doc)
            return doc

        cases = (
            ("a value from memory", edit(lambda d: d["entries"]["language_standard"].update(value="c++23")),
             "does not match what the files say"),
            ("a value without a source", edit(lambda d: d["entries"]["language_standard"].update(source=[])),
             "must name the files"),
            ("a source which is no file", edit(lambda d: d["entries"]["language_standard"].update(
                source=["Missing.txt"])), "must name the files"),
            ("a name which is neither entry nor unknown",
             edit(lambda d: d["unknown"].remove("blender")), "either an entry or unknown"),
            ("an unknown which the files give", edit(lambda d: (
                d["unknown"].append("language_standard"), d["entries"].pop("language_standard"))),
             "listed as unknown but the files give it"),
        )
        for name, doc, message in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                PROFILE.verify(self.root, doc)

    def test_a_profile_goes_stale_when_a_file_changes(self):
        doc = PROFILE.build(self.root)
        (self.root / "CMakeLists.txt").write_text("set(CMAKE_CXX_STANDARD 23)\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "does not match what the files say"):
            PROFILE.verify(self.root, doc)

    def test_the_real_tree_has_a_verified_profile_with_every_source_present(self):
        doc = PROFILE.build(ROOT)
        self.assertGreater(len(doc["entries"]), 5)
        self.assertGreater(PROFILE.verify(ROOT, doc), 5)

    def test_a_node_gets_only_the_parts_it_names(self):
        doc = PROFILE.build(self.root)
        sections = dict(mechanism=dict(emits=[]), motion=dict(handles=[]))
        journal = SimpleNamespace(root=self.root, done={})
        for step, role, data in (("profile", "project_profile", doc),
                                 ("contracts", "contracts", dict(sections=sections))):
            save(self.root / f"{role}.json", data)
            journal.done[step, None] = dict(outputs=[dict(role=role, path=f"{role}.json")])
        wanted = dict(profile=["language_standard", "blender"], contracts=["motion", "gone"])
        got = brief.facts(journal, dict(needs=wanted))
        self.assertEqual(got["profile"]["language_standard"]["value"], "c++20")
        self.assertEqual(got["profile"]["blender"], "unknown")
        self.assertEqual(sorted(got["profile"]), sorted(wanted["profile"]))
        self.assertEqual(got["contracts"], dict(motion=sections["motion"], gone="unknown"))
        self.assertEqual(brief.facts(journal, dict(needs={})), {})


class Records(unittest.TestCase):
    """The record of an attempt: only the rules which a wrong record would break."""

    def block(self, **fields):
        base = dict(result="passed", reason="Done.", limit=None, commit="a" * 40,
                    maker=dict(kind="program", name="maker", version="1"), judge=None,
                    usage=dict(waiting_seconds=None, tokens=None, cost=None, peak_memory=None),
                    checked=dict(), findings=[])
        return dict(base, **fields)

    def build(self, data, passed=True, counted=None):
        task = dict(step="check", part=None, role="tool", inputs=[], outputs=dict(report="application/json"))
        proofs = [dict(role="report", path="r.json", sha256="1" * 64),
                  dict(role="receipt", path="x.json", sha256="2" * 64)]
        return attempts.build(task, 1, None, data, proofs, passed, "2026-12-27T10:00:00Z",
                              "2026-12-27T10:01:00Z", counted)

    def test_a_pass_which_checked_nothing_is_refused_and_a_failure_may_have_checked_nothing(self):
        for counted, message in ((0, "at least one item"), (None, "none counted for report")):
            with self.subTest(counted=counted), self.assertRaisesRegex(ValueError, message):
                self.build(self.block(), counted=counted)
        self.assertEqual(self.build(self.block(checked=dict(report=4)))["proofs"][0]["checked"], 4)
        failed = self.build(self.block(result="failed", reason="Two tests failed."), passed=False, counted=0)
        self.assertEqual(failed["result"], "failed")

    def test_the_result_must_agree_with_the_work_and_a_limit_must_be_named(self):
        small = dict(checked=dict(report=1))
        cases = (
            ("passed while the work failed", self.block(**small), False, "result must say passed"),
            ("failed while the work passed", self.block(result="failed", reason="no", **small), True,
             "result must say passed"),
            ("a limit without limit_reached", self.block(limit="tokens", **small), True, "name the limit"),
            ("limit_reached without a limit", self.block(result="limit_reached", reason="stopped"), False,
             "name the limit"),
            ("no reason for a refusal", self.block(result="refused", reason=""), False, "supply"),
            ("a guessed cost", self.block(usage=dict(cost=-1), **small), True, "not a guess"),
            ("an odd commit", self.block(commit="main", **small), True, "exact commit"),
        )
        for name, data, passed, message in cases:
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                self.build(data, passed=passed)

    def test_a_maker_cannot_judge_their_own_work(self):
        me = dict(kind="large_model", name="writer", version="5")
        same = self.block(maker=me, judge=dict(me, version="6"), checked=dict(report=1))
        with self.assertRaisesRegex(ValueError, "cannot judge their own work"):
            self.build(same)
        other = self.block(maker=me, judge=dict(me, name="reviewer"), checked=dict(report=1))
        self.assertEqual(self.build(other)["judge"]["name"], "reviewer")

    def test_unknown_values_stay_null_and_unknown_fields_survive(self):
        record = self.build(self.block(checked=dict(report=1), future="kept"))
        self.assertEqual((record["tokens"], record["cost"], record["peak_memory"]), (None, None, None))
        self.assertEqual(record["future"], "kept")
        self.assertEqual(attempts.known(dict(a=1, extra=2), dict(a=0)), dict(a=1))

    def test_an_old_record_reads_as_the_new_one_with_nothing_invented(self):
        def old(result, who="maker"):
            return dict(event="attempt", step="build", part="leaf", exit_result=result,
                        approval=dict(who=who, role="tool"), tool_version="1",
                        inputs=[dict(role="target", sha256="3" * 64)],
                        outputs=[dict(role="component", path="c.bin", sha256="4" * 64)],
                        started="2026-01-01T00:00:00Z", ended="2026-01-01T00:01:00Z")

        events = [dict(event="gather", for_step="build"), old(1), old(0), dict(event="restart")]
        first, second = attempts.migrate(events)
        self.assertEqual((first["number"], first["parent"], first["result"]), (1, None, "failed"))
        self.assertEqual((second["number"], second["parent"], second["result"]), (2, 1, "passed"))
        for block in (first, second):
            self.assertTrue(block["migrated"])
            self.assertEqual((block["commit"], block["tokens"], block["cost"], block["peak_memory"]),
                             (None, None, None, None))
            self.assertEqual(block["proofs"][0]["checked"], None)
            attempts.check(block)
        self.assertEqual(attempts.migrate([event for event in events if event["event"] == "gather"]), [])


if __name__ == "__main__":
    unittest.main()
