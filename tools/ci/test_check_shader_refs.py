#!/usr/bin/env python3
"""Deterministic tests and the live repository check for tools/ci/check_shader_refs.py."""

from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_shader_refs", Path(__file__).with_name("check_shader_refs.py"))
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

ALLOWLIST = MODULE.ALLOWLIST


def names(text):
    return [match.group(1) for match in MODULE.NAME.finditer(text)]


def repository(files, allowed=()):
    """Build a throwaway git repository; `allowed` is a list of allowlist entries."""
    directory = tempfile.TemporaryDirectory()
    root = Path(directory.name)
    files = dict(files)
    files[ALLOWLIST] = json.dumps({"entries": list(allowed)})
    for relative, text in files.items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    subprocess.run(["git", "init", "-q"], cwd=root, check=True)
    subprocess.run(["git", "add", "-A"], cwd=root, check=True)
    return directory, root


def entry(file, *listed, reason="fixture"):
    return {"file": file, "names": sorted(listed), "reason": reason}


class TokenTests(unittest.TestCase):
    def test_bare_and_path_qualified_names_are_found(self):
        self.assertEqual(names("see skybox.frag and res/shaders/water.vert."),
                         ["skybox.frag", "res/shaders/water.vert"])
        self.assertEqual(names('"pilot/a-b_c.comp", `x.geom`, (shared.glsl)'),
                         ["pilot/a-b_c.comp", "x.geom", "shared.glsl"])
        self.assertEqual(names("../up/one.frag ./here.vert /abs/two.comp"),
                         ["../up/one.frag", "./here.vert", "/abs/two.comp"])
        self.assertEqual(names("res/shaders/sky.improved.gen.glsl"), ["res/shaders/sky.improved.gen.glsl"])

    def test_extension_patterns_and_artifacts_are_not_names(self):
        for text in ("*.frag", "glob .vert files", "{frag,vert}", "sky.frag.spv", "a.fragment",
                     "shader.compute", "x.glslang", "name.frag_old", "FOO.FRAG"):
            with self.subTest(text=text):
                self.assertEqual(names(text), [])

    def test_a_name_is_not_taken_from_inside_a_longer_token(self):
        self.assertEqual(names("lib.skybox.frag"), ["lib.skybox.frag"])
        self.assertEqual(names("object.frag = 1"), ["object.frag"])


class SegmentTests(unittest.TestCase):
    def test_cpp_reads_comments_and_strings_but_not_member_access(self):
        text = ('entry.vert = mesh.second;\n'
                'load("res/shaders/a.frag"); // b.frag\n'
                '/* c.frag\n   d.vert */\n'
                'const char* raw = R"x(e.comp\nf.geom)x";\n'
                "char quote = '\"'; auto after = \"g.glsl\";\n")
        found = MODULE.references("src/a.cpp", text)
        self.assertEqual(found, [(2, "res/shaders/a.frag"), (2, "b.frag"), (3, "c.frag"), (4, "d.vert"),
                                 (5, "e.comp"), (6, "f.geom"), (7, "g.glsl")])

    def test_a_slash_pair_inside_a_string_does_not_start_a_comment(self):
        self.assertEqual(MODULE.references("src/a.cpp", 'f("//x.frag"); g(y.vert);\n'), [(1, "//x.frag")])

    def test_shader_files_are_read_as_comments_only(self):
        text = "vec3 c = v.comp;\n// matches skybox.frag\n#include \"shared.glsl\"\n"
        self.assertEqual(MODULE.references("res/shaders/a.frag", text), [(2, "skybox.frag"), (3, "shared.glsl")])

    def test_python_reads_strings_and_comments_but_not_attributes(self):
        text = ('entry.vert = 1\n'
                'x = "a.frag"  # b.vert\n'
                'y = """c.comp\nd.geom"""\n'
                'z = f"{x}/e.glsl"\n')
        self.assertEqual(MODULE.references("tools/a.py", text),
                         [(2, "a.frag"), (2, "b.vert"), (3, "c.comp"), (4, "d.geom"), (5, "/e.glsl")])

    def test_invalid_python_and_other_text_are_read_whole(self):
        self.assertEqual(MODULE.references("tools/a.py", "def (:\n  a.frag"), [(2, "a.frag")])
        self.assertEqual(MODULE.references("docs/a.md", "one\nuses `b.vert`\n"), [(2, "b.vert")])
        self.assertEqual(MODULE.references("test/a.json", '{"p": "res/shaders/c.comp"}'),
                         [(1, "res/shaders/c.comp")])


class ResolutionTests(unittest.TestCase):
    def setUp(self):
        self.shaders = MODULE.Shaders(["res/shaders/skybox.frag", "res/shaders/pilot/leaf.vert",
                                       "res/shaders.txt", "src/other.frag"])

    def test_bare_names_match_any_shader_file_name(self):
        self.assertTrue(self.shaders.exists("skybox.frag"))
        self.assertTrue(self.shaders.exists("leaf.vert"))
        self.assertFalse(self.shaders.exists("other.frag"), "only files under res/shaders count")

    def test_shader_directory_paths_must_match_exactly(self):
        self.assertTrue(self.shaders.exists("res/shaders/skybox.frag"))
        self.assertTrue(self.shaders.exists("res/shaders/pilot/leaf.vert"))
        self.assertTrue(self.shaders.exists("build/shaders/skybox.frag"))
        self.assertFalse(self.shaders.exists("res/shaders/leaf.vert"))
        self.assertFalse(self.shaders.exists("res/shaders/enhanced_skybox.frag"))

    def test_other_directories_fall_back_to_the_file_name(self):
        self.assertTrue(self.shaders.exists("build/out/skybox.frag"))
        self.assertFalse(self.shaders.exists("build/out/gone.frag"))


class AllowlistTests(unittest.TestCase):
    def load(self, entries):
        directory, root = repository({}, entries)
        self.addCleanup(directory.cleanup)
        return MODULE.load_allowlist(root)

    def test_valid_entries_load_per_file(self):
        allowed = self.load([entry("a.py", "a.frag", "b.vert")])
        self.assertEqual(set(allowed["a.py"]), {"a.frag", "b.vert"})

    def test_malformed_entries_are_refused(self):
        bad = [
            {"file": "a.py", "names": ["a.frag"]},
            entry("a.py", "a.frag", reason="   "),
            {"file": "a.py", "names": [], "reason": "x"},
            {"file": "a.py", "names": ["b.frag", "a.frag"], "reason": "x"},
            {"file": "a.py", "names": ["a.frag", "a.frag"], "reason": "x"},
            {"file": "", "names": ["a.frag"], "reason": "x"},
            {"file": "a.py", "names": [3], "reason": "x"},
            {"file": "a.py", "names": ["*", "a.frag"], "reason": "x"},
        ]
        for item in bad:
            with self.subTest(item=item), self.assertRaises(ValueError):
                self.load([item])
        with self.assertRaises(ValueError):
            self.load([entry("a.py", "a.frag"), entry("a.py", "b.frag")])

    def test_a_missing_or_unreadable_list_is_an_error(self):
        directory, root = repository({})
        self.addCleanup(directory.cleanup)
        (root / ALLOWLIST).write_text("[]", encoding="utf-8")
        with self.assertRaises(ValueError):
            MODULE.load_allowlist(root)
        (root / ALLOWLIST).unlink()
        with self.assertRaises(ValueError):
            MODULE.load_allowlist(root)


class ScanTests(unittest.TestCase):
    def scan(self, files, allowed=()):
        directory, root = repository(files, allowed)
        self.addCleanup(directory.cleanup)
        return MODULE.scan(root)

    def test_existing_names_pass(self):
        errors, stats = self.scan({
            "res/shaders/sky.frag": "// matches lighting.frag\nvoid main() {}\n",
            "res/shaders/lighting.frag": "// matches sky.frag\n",
            "src/a.cpp": 'const char* k = "res/shaders/sky.frag";\n',
            "docs/a.md": "see `lighting.frag`\n",
        })
        self.assertEqual(errors, [])
        self.assertEqual(stats["shaders"], 2)
        self.assertEqual(stats["references"], 4)

    def test_a_renamed_shader_is_named_at_every_stale_mention(self):
        files = {
            "res/shaders/sky.frag": "void main() {}\n",
            "res/shaders/lighting.frag": "// MUST match old_sky.frag verbatim\n\n// again old_sky.frag\n",
            "src/a.cpp": 'const char* k = "res/shaders/old_sky.frag";\n',
            "tools/a.py": "PATH = 'res/shaders/old_sky.frag'\n",
            "test/a.json": '{"inputs": {"res/shaders/old_sky.frag": "0"}}\n',
            ".github/workflows/ci.yml": "paths: ['res/shaders/old_sky.frag']\n",
        }
        errors, _ = self.scan(files)
        self.assertEqual(
            [error.split(" names shader ")[0] for error in errors],
            [".github/workflows/ci.yml:1:", "res/shaders/lighting.frag:1:", "res/shaders/lighting.frag:3:",
             "src/a.cpp:1:", "test/a.json:1:", "tools/a.py:1:"])
        self.assertTrue(all("'old_sky.frag'" in error or "'res/shaders/old_sky.frag'" in error
                            for error in errors))
        self.assertIn(ALLOWLIST, errors[0])

    def test_untracked_and_ignored_files_follow_git(self):
        directory, root = repository({"res/shaders/a.frag": "x\n", ".gitignore": "build/\n"})
        self.addCleanup(directory.cleanup)
        (root / "build").mkdir()
        (root / "build/skip.py").write_text("X = 'ghost.frag'\n", encoding="utf-8")
        (root / "tools").mkdir(exist_ok=True)
        (root / "tools/new.py").write_text("X = 'ghost.frag'\n", encoding="utf-8")
        errors, _ = MODULE.scan(root)
        self.assertEqual(len(errors), 1)
        self.assertTrue(errors[0].startswith("tools/new.py:1:"))

    def test_member_access_and_binary_files_are_ignored(self):
        directory, root = repository({"src/a.cpp": "void f() { entry.vert = 1; }\n"})
        self.addCleanup(directory.cleanup)
        (root / "data").mkdir()
        (root / "data/blob.bin").write_bytes(b"ghost.frag\0\xff")
        subprocess.run(["git", "add", "-A"], cwd=root, check=True)
        self.assertEqual(MODULE.scan(root)[0], [])

    def test_allowlisted_mentions_pass_only_in_their_file(self):
        files = {"docs/a.md": "old name: ghost.frag\n", "docs/b.md": "old name: ghost.frag\n"}
        errors, stats = self.scan(files, [entry("docs/a.md", "ghost.frag")])
        self.assertEqual(len(errors), 1)
        self.assertTrue(errors[0].startswith("docs/b.md:1:"))
        self.assertEqual(stats["allowed"], 1)

    def test_an_allowlisted_name_does_not_cover_other_names(self):
        errors, _ = self.scan({"docs/a.md": "ghost.frag and other.vert\n"}, [entry("docs/a.md", "ghost.frag")])
        self.assertEqual(len(errors), 1)
        self.assertIn("'other.vert'", errors[0])

    def test_the_wildcard_exempts_one_whole_file_and_goes_stale_with_it(self):
        files = {"docs/a.md": "ghost.frag and other.vert\n", "docs/b.md": "ghost.frag\n", "docs/c.md": "fine\n"}
        errors, _ = self.scan(files, [entry("docs/a.md", "*"), entry("docs/c.md", "*")])
        self.assertEqual(len(errors), 2)
        self.assertTrue(errors[0].startswith("docs/b.md:1:"))
        self.assertTrue(errors[1].startswith(ALLOWLIST + ": stale entry '*' for docs/c.md"))

    def test_stale_allowlist_entries_fail(self):
        files = {"res/shaders/real.frag": "x\n", "docs/a.md": "see real.frag\n"}
        errors, _ = self.scan(files, [entry("docs/a.md", "real.frag"), entry("docs/gone.md", "ghost.frag")])
        self.assertEqual(len(errors), 2)
        joined = "\n".join(errors)
        self.assertIn("stale entry 'real.frag' for docs/a.md (no longer a missing-shader mention)", joined)
        self.assertIn("stale entry 'ghost.frag' for docs/gone.md (file is gone)", joined)

    def test_the_allowlist_file_is_not_scanned_for_names(self):
        errors, _ = self.scan({}, [entry("docs/a.md", "ghost.frag")])
        self.assertEqual([error for error in errors if "names shader" in error], [])

    def test_main_reports_red_then_green(self):
        directory, root = repository({"res/shaders/new.frag": "// matches old.frag\n"})
        self.addCleanup(directory.cleanup)
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            self.assertEqual(MODULE.main(["--root", str(root)]), 1)
        self.assertIn("res/shaders/new.frag:1: names shader 'old.frag'", err.getvalue())
        self.assertIn("1 problem(s)", err.getvalue())
        (root / "res/shaders/new.frag").write_text("// matches new.frag\n", encoding="utf-8")
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            self.assertEqual(MODULE.main(["--root", str(root)]), 0)
        self.assertIn("shader references ok", out.getvalue())
        self.assertEqual(err.getvalue(), "")

    def test_main_reports_a_broken_allowlist(self):
        directory, root = repository({})
        self.addCleanup(directory.cleanup)
        (root / ALLOWLIST).write_text("not json", encoding="utf-8")
        err = io.StringIO()
        with redirect_stderr(err):
            self.assertEqual(MODULE.main(["--root", str(root)]), 1)
        self.assertIn("cannot read " + ALLOWLIST, err.getvalue())


class RegistrationTests(unittest.TestCase):
    def test_the_check_runs_in_the_python_lane_and_ctest(self):
        spec = importlib.util.spec_from_file_location("shader_refs_ci_paths", ROOT / "tools/ci/ci_paths.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        self.assertEqual(gate.PYTHON_TESTS.count("tools/ci/test_check_shader_refs.py"), 1)
        self.assertIn("tools/ci/check_shader_refs.py", gate.PYTHON_MODULES)
        self.assertIn(("tools/ci/test_check_shader_refs.py",), gate.python_test_commands(ROOT))
        cmake = re.sub(r"\s+", " ", (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8"))
        self.assertIn('add_test(NAME ShaderReferenceContract COMMAND "${Python3_EXECUTABLE}" -I -B '
                      '${CMAKE_SOURCE_DIR}/tools/ci/test_check_shader_refs.py)', cmake)


class LiveRepositoryTests(unittest.TestCase):
    def test_repository_names_only_existing_shaders(self):
        errors, stats = MODULE.scan(ROOT)
        self.assertEqual(errors, [])
        self.assertGreater(stats["shaders"], 0)
        self.assertGreater(stats["references"], 0)

    def test_the_stale_skybox_name_stays_out_of_shader_sources(self):
        for shader in ("foliage.frag", "lighting_pass.frag"):
            text = (ROOT / "res/shaders" / shader).read_text(encoding="utf-8")
            self.assertNotIn("enhanced_skybox", text)
            self.assertIn("skybox.frag", text)


if __name__ == "__main__":
    unittest.main()
