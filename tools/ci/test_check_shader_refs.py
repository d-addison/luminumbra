#!/usr/bin/env python3
"""Deterministic tests and the live repository check for tools/ci/check_shader_refs.py."""

from contextlib import redirect_stderr, redirect_stdout
import atexit
import errno
import functools
import importlib.util
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fault_paths import same_path


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_shader_refs", Path(__file__).with_name("check_shader_refs.py"))
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

ALLOWLIST = MODULE.ALLOWLIST


def names(text):
    return [match.group(1) for match in MODULE.NAME.finditer(text)]


@functools.lru_cache(maxsize=1)
def _git_template():
    directory = tempfile.TemporaryDirectory()
    atexit.register(directory.cleanup)
    root = Path(directory.name)
    subprocess.run(["git", "init", "-q"], cwd=root, check=True)
    return root / ".git"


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
    shutil.copytree(_git_template(), root / ".git")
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

    def test_wildcard_is_restricted_to_the_self_test(self):
        with self.assertRaises(ValueError) as caught:
            self.load([entry("docs/a.md", "*")])
        self.assertIn("docs/a.md", str(caught.exception))
        self.assertIn("tools/ci/test_check_shader_refs.py", str(caught.exception))
        allowed = self.load([entry("tools/ci/test_check_shader_refs.py", "*")])
        self.assertEqual(set(allowed["tools/ci/test_check_shader_refs.py"]), {"*"})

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
            entry("docs/a.md", "*"),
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

    def test_an_allowlist_that_cannot_be_opened_is_reported_as_unreadable(self):
        directory, root = repository({})
        self.addCleanup(directory.cleanup)
        with mock.patch.object(MODULE.os, "open", side_effect=PermissionError(errno.EACCES, "Permission denied")):
            with self.assertRaises(ValueError) as caught:
                MODULE.load_allowlist(root)
        self.assertEqual(str(caught.exception), f"cannot read {ALLOWLIST}: Permission denied")


class ScanTests(unittest.TestCase):
    def test_failed_metadata_is_reported_without_stale_exemptions(self):
        files = {"docs/sub/a.md": "ghost.frag\n", "docs/b.md": "fine\n"}
        allowed = [entry("docs/sub/a.md", "ghost.frag", "spare.vert"),
                   entry("docs/b.md", "old.vert"), entry("docs/gone.md", "missing.comp")]
        directory, root = repository(files, allowed)
        self.addCleanup(directory.cleanup)
        blocked = (root / "docs/sub/a.md").resolve()
        for operation in ("stat", "resolve"):
            original = getattr(Path, operation)
            for error in (PermissionError(errno.EACCES, "Permission denied", str(blocked)),
                          OSError(errno.EIO, "Input/output error", str(blocked)),
                          OSError(errno.EINVAL, "Invalid argument", str(blocked)), PermissionError()):
                with self.subTest(operation=operation, error=error):
                    def metadata(path, *args, **kwargs):
                        if same_path(path, blocked):
                            raise error
                        return original(path, *args, **kwargs)

                    with mock.patch.object(Path, operation, metadata):
                        errors, stats = MODULE.scan(root)
                    reason = error.strerror or type(error).__name__
                    self.assertEqual(errors, sorted([
                        f"docs/sub/a.md: cannot read file ({reason}); not scanned",
                        ALLOWLIST + ": stale entry 'old.vert' for docs/b.md "
                                    "(no longer a missing-shader mention); remove it",
                        ALLOWLIST + ": stale entry 'missing.comp' for docs/gone.md (file is gone); remove it",
                    ]))
                    self.assertEqual(stats["files"], 1)
                    self.assertNotIn(str(root), "\n".join(errors))
                    out, err = io.StringIO(), io.StringIO()
                    with mock.patch.object(Path, operation, metadata), redirect_stdout(out), redirect_stderr(err):
                        self.assertEqual(MODULE.main(["--root", str(root)]), 1)
                    self.assertIn(f"docs/sub/a.md: cannot read file ({reason}); not scanned", err.getvalue())
                    self.assertNotIn(str(root), err.getvalue())

    def test_failed_shader_stat_is_not_an_existing_shader_or_stale_exemption(self):
        directory, root = repository({"res/shaders/blocked.frag": "ghost.vert\n",
                                      "docs/a.md": "blocked.frag\n"},
                                     [entry("res/shaders/blocked.frag", "ghost.vert")])
        self.addCleanup(directory.cleanup)
        blocked, original = (root / "res/shaders/blocked.frag").resolve(), Path.stat

        def metadata(path, *args, **kwargs):
            if same_path(path, blocked):
                raise PermissionError(errno.EACCES, "Permission denied")
            return original(path, *args, **kwargs)

        with mock.patch.object(Path, "stat", metadata):
            errors, stats = MODULE.scan(root)
        self.assertEqual(stats["shaders"], 0)
        self.assertEqual(len(errors), 2)
        self.assertTrue(errors[0].startswith("docs/a.md:1: names shader 'blocked.frag'"))
        self.assertEqual(errors[1], "res/shaders/blocked.frag: cannot read file (Permission denied); not scanned")

    def test_listing_distinguishes_missing_loops_and_unreadable_paths(self):
        directory, root = repository({"docs/a.md": ""})
        self.addCleanup(directory.cleanup)
        blocked, original = (root / "docs/a.md").resolve(), Path.stat
        loop = OSError(errno.EINVAL, "Cannot resolve filename")
        loop.winerror = 1921
        for error, ignored in (
                (OSError(errno.ENOENT, "gone"), True), (OSError(errno.ENOTDIR, "not a directory"), True),
                (OSError(errno.EISDIR, "directory"), True), (OSError(errno.ELOOP, "loop"), True),
                (RuntimeError("symlink loop"), True), (loop, True),
                (PermissionError(errno.EACCES, "denied"), False)):
            with self.subTest(error=error):
                def metadata(path, *args, **kwargs):
                    if same_path(path, blocked):
                        raise error
                    return original(path, *args, **kwargs)

                resolve = Path.resolve

                def resolution(path, *args, **kwargs):
                    if same_path(path, blocked) and kwargs.get("strict") and error is loop:
                        raise loop
                    return resolve(path, *args, **kwargs)

                with (mock.patch.object(Path, "stat", metadata),
                      mock.patch.object(Path, "resolve", resolution)):
                    errors, stats = MODULE.scan(root)
                self.assertEqual(stats["files"], 0)
                self.assertEqual(errors, [] if ignored else [
                    "docs/a.md: cannot read file (denied); not scanned"])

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

    def test_unstaged_shader_deletion_or_rename_does_not_supply_the_old_name(self):
        for rename in (False, True):
            with self.subTest(rename=rename):
                directory, root = repository({
                    "res/shaders/old.frag": "void main() {}\n",
                    "docs/a.md": "see old.frag\n",
                })
                self.addCleanup(directory.cleanup)
                shader = root / "res/shaders/old.frag"
                if rename:
                    shader.rename(root / "res/shaders/new.frag")
                else:
                    shader.unlink()
                errors, stats = MODULE.scan(root)
                self.assertEqual(len(errors), 1)
                self.assertTrue(errors[0].startswith("docs/a.md:1: names shader 'old.frag'"))
                self.assertEqual(stats["shaders"], int(rename))

    def test_unstaged_deleted_allowlisted_file_is_gone(self):
        directory, root = repository({"docs/a.md": "ghost.frag\n"}, [entry("docs/a.md", "ghost.frag")])
        self.addCleanup(directory.cleanup)
        (root / "docs/a.md").unlink()
        errors, _ = MODULE.scan(root)
        self.assertEqual(len(errors), 1)
        self.assertIn("for docs/a.md (file is gone)", errors[0])

    def test_a_staged_shader_rename_resolves_the_new_name(self):
        directory, root = repository({"res/shaders/old.frag": "", "docs/a.md": "new.frag\n"})
        self.addCleanup(directory.cleanup)
        (root / "res/shaders/old.frag").rename(root / "res/shaders/new.frag")
        subprocess.run(["git", "add", "-A"], cwd=root, check=True)
        errors, stats = MODULE.scan(root)
        self.assertEqual(errors, [])
        self.assertEqual(stats["shaders"], 1)

    def test_root_files_are_scanned_but_other_top_level_directories_are_not(self):
        errors, _ = self.scan({
            "README.md": "ghost.frag\n",
            "CMakeLists.txt": "set(SHADER ghost.frag)\n",
            "build/x.md": "ghost.frag\n",
            "vendor/x.md": "ghost.frag\n",
            "third_party/x.md": "ghost.frag\n",
        })
        self.assertEqual(len(errors), 2)
        self.assertTrue(errors[0].startswith("CMakeLists.txt:1:"))
        self.assertTrue(errors[1].startswith("README.md:1:"))

    def test_tracked_and_untracked_root_files_resolve_valid_shader_names(self):
        directory, root = repository({
            "res/shaders/real.frag": "",
            "README.md": "real.frag\n",
            "CMakeLists.txt": "set(SHADER res/shaders/real.frag)\n",
            ".gitignore": "ignored.md\n",
        })
        self.addCleanup(directory.cleanup)
        (root / "new.md").write_text("real.frag\n", encoding="utf-8")
        (root / "ignored.md").write_text("ghost.frag\n", encoding="utf-8")
        errors, stats = MODULE.scan(root)
        self.assertEqual(errors, [])
        self.assertEqual(stats["references"], 3)

    def test_untracked_root_file_with_a_stale_name_is_reported(self):
        directory, root = repository({})
        self.addCleanup(directory.cleanup)
        (root / "new.md").write_text("ghost.frag\n", encoding="utf-8")
        errors, _ = MODULE.scan(root)
        self.assertEqual(len(errors), 1)
        self.assertTrue(errors[0].startswith("new.md:1:"))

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
        wildcard_file = "tools/ci/test_check_shader_refs.py"
        files = {wildcard_file: '# ghost.frag and other.vert\n', "docs/b.md": "ghost.frag\n"}
        errors, _ = self.scan(files, [entry(wildcard_file, "*")])
        self.assertEqual(len(errors), 1)
        self.assertTrue(errors[0].startswith("docs/b.md:1:"))
        for present in (True, False):
            with self.subTest(present=present):
                errors, _ = self.scan({wildcard_file: "# fine\n"} if present else {},
                                      [entry(wildcard_file, "*")])
                self.assertEqual(len(errors), 1)
                self.assertTrue(errors[0].startswith(ALLOWLIST + ": stale entry '*' for " + wildcard_file))
                self.assertIn("no longer a missing-shader mention" if present else "file is gone", errors[0])

    def test_stale_allowlist_entries_fail(self):
        files = {"res/shaders/real.frag": "x\n", "docs/a.md": "see real.frag\n"}
        errors, _ = self.scan(files, [entry("docs/a.md", "real.frag"), entry("docs/gone.md", "ghost.frag")])
        self.assertEqual(len(errors), 2)
        joined = "\n".join(errors)
        self.assertIn("stale entry 'real.frag' for docs/a.md (no longer a missing-shader mention)", joined)
        self.assertIn("stale entry 'ghost.frag' for docs/gone.md (file is gone)", joined)

    def refuse_to_read(self, *blocked, error=None):
        """Patch the open path so the named files cannot be read; every other file opens."""
        real_open = MODULE.os.open
        error = error or PermissionError(errno.EACCES, "Permission denied")

        def opener(path, *args, **kwargs):
            if Path(path).name in blocked:
                raise error
            return real_open(path, *args, **kwargs)

        return mock.patch.object(MODULE.os, "open", side_effect=opener)

    def test_unreadable_allowlisted_file_is_reported_and_not_called_stale(self):
        files = {"docs/a.md": "ghost.frag\n", "docs/b.md": "ghost.frag\n"}
        allowed = [entry("docs/a.md", "ghost.frag", "spare.vert"), entry("docs/b.md", "ghost.frag")]
        for kind, error in (("denied", PermissionError(errno.EACCES, "Permission denied")),
                            ("sharing", PermissionError(errno.EACCES, "The process cannot access the file "
                                                                      "because it is being used by another process"))):
            with self.subTest(kind=kind), self.refuse_to_read("a.md", error=error):
                errors, stats = self.scan(files, allowed)
                self.assertEqual(errors, [f"docs/a.md: cannot read file ({error.strerror}); not scanned"])
                self.assertEqual(stats["files"], 1)  # only docs/b.md was scanned
                self.assertNotIn("stale", "\n".join(errors))

    def test_other_files_exemptions_are_still_validated_next_to_an_unreadable_one(self):
        files = {"docs/a.md": "ghost.frag\n", "docs/b.md": "fine\n", "docs/c.md": "ghost.frag\n"}
        allowed = [entry("docs/a.md", "ghost.frag"), entry("docs/b.md", "other.vert"),
                   entry("docs/c.md", "ghost.frag"), entry("docs/gone.md", "missing.comp")]
        with self.refuse_to_read("a.md"):
            errors, _ = self.scan(files, allowed)
        self.assertEqual(len(errors), 3)
        self.assertCountEqual(errors, [
            ALLOWLIST + ": stale entry 'missing.comp' for docs/gone.md (file is gone); remove it",
            ALLOWLIST + ": stale entry 'other.vert' for docs/b.md (no longer a missing-shader mention); remove it",
            "docs/a.md: cannot read file (Permission denied); not scanned"])

    def test_unreadable_file_without_an_exemption_is_still_reported(self):
        with self.refuse_to_read("a.md"):
            errors, _ = self.scan({"docs/a.md": "ghost.frag\n"})
        self.assertEqual(errors, ["docs/a.md: cannot read file (Permission denied); not scanned"])

    def test_ignored_content_keeps_its_old_behaviour_next_to_an_unreadable_file(self):
        files = {"docs/binary.md": "ghost.frag\0", "docs/locked.md": "ghost.frag\n"}
        allowed = [entry("docs/binary.md", "ghost.frag"), entry("docs/locked.md", "ghost.frag")]
        with self.refuse_to_read("locked.md"):
            errors, stats = self.scan(files, allowed)
        # Binary content is skipped silently, so its exemption is stale exactly as before;
        # only the file that failed to read is exempt from that judgement.
        self.assertEqual(errors, ["docs/locked.md: cannot read file (Permission denied); not scanned",
                                  ALLOWLIST + ": stale entry 'ghost.frag' for docs/binary.md "
                                              "(no longer a missing-shader mention); remove it"])
        self.assertEqual(stats["files"], 0)

    def refuse_to_stat(self, *blocked, error=None):
        """Patch stat so the named files fail to stat; every other path answers normally."""
        real_stat = MODULE.Path.stat
        error = error or PermissionError(errno.EACCES, "Permission denied")

        def stat(path, *args, **kwargs):
            if path.name in blocked:
                raise error
            return real_stat(path, *args, **kwargs)

        return mock.patch.object(MODULE.Path, "stat", autospec=True, side_effect=stat)

    def test_a_stat_denied_allowlisted_file_is_reported_once_and_not_called_stale(self):
        files = {"docs/a.md": "ghost.frag\n", "docs/b.md": "ghost.frag\n"}
        allowed = [entry("docs/a.md", "ghost.frag", "spare.vert"), entry("docs/b.md", "ghost.frag")]
        for kind, error in (("denied", PermissionError(errno.EACCES, "Permission denied")),
                            ("io", OSError(errno.EIO, "Input/output error"))):
            with self.subTest(kind=kind), self.refuse_to_stat("a.md", error=error):
                errors, stats = self.scan(files, allowed)
                self.assertEqual(errors, [f"docs/a.md: cannot read file ({error.strerror}); not scanned"])
                self.assertEqual(stats["files"], 1)  # only docs/b.md was scanned

    def test_a_stat_denied_file_without_an_exemption_is_still_reported(self):
        with self.refuse_to_stat("a.md"):
            errors, _ = self.scan({"docs/a.md": "ghost.frag\n"})
        self.assertEqual(errors, ["docs/a.md: cannot read file (Permission denied); not scanned"])

    def test_a_genuinely_gone_file_is_still_reported_as_gone(self):
        files = {"docs/a.md": "fine\n"}
        allowed = [entry("docs/a.md", "ghost.frag"), entry("docs/gone.md", "missing.comp")]
        errors, _ = self.scan(files, allowed)
        self.assertEqual(errors, [
            ALLOWLIST + ": stale entry 'ghost.frag' for docs/a.md (no longer a missing-shader mention); remove it",
            ALLOWLIST + ": stale entry 'missing.comp' for docs/gone.md (file is gone); remove it"])

    def test_a_file_deleted_after_listing_is_reported_gone_not_unreadable(self):
        directory, root = repository({"docs/a.md": "ghost.frag\n"}, [entry("docs/a.md", "ghost.frag")])
        self.addCleanup(directory.cleanup)
        (root / "docs/a.md").unlink()  # still in the git index, gone from disk
        errors, _ = MODULE.scan(root)
        self.assertEqual(errors, [ALLOWLIST + ": stale entry 'ghost.frag' for docs/a.md (file is gone); remove it"])

    def test_ignorable_stat_errors_are_still_ignored(self):
        files = {"docs/a.md": "ghost.frag\n"}
        allowed = [entry("docs/a.md", "ghost.frag")]
        for code in sorted(MODULE.IGNORED_ERRNOS):
            error = OSError(code, os.strerror(code))
            with self.subTest(errno=errno.errorcode[code]), self.refuse_to_stat("a.md", error=error):
                errors, stats = self.scan(files, allowed)
                self.assertEqual(errors, [ALLOWLIST + ": stale entry 'ghost.frag' for docs/a.md (file is gone); "
                                                      "remove it"])
                self.assertEqual(stats["files"], 0)

    def test_a_windows_directory_permission_error_on_stat_is_still_ignored(self):
        directory, root = repository({"docs/a.md": "fine\n"})
        self.addCleanup(directory.cleanup)
        real_is_dir = MODULE.Path.is_dir

        def is_dir(path, *args, **kwargs):
            return path.name == "a.md" or real_is_dir(path, *args, **kwargs)

        with self.refuse_to_stat("a.md"), mock.patch.object(MODULE.Path, "is_dir", autospec=True,
                                                            side_effect=is_dir):
            files, errors, unreadable = MODULE.listed(root)
        self.assertNotIn("docs/a.md", files)
        self.assertEqual((errors, unreadable), ([], set()))

    def test_a_stat_failure_on_a_parent_directory_is_reported(self):
        files = {"docs/deep/a.md": "ghost.frag\n"}
        allowed = [entry("docs/deep/a.md", "ghost.frag")]
        with self.refuse_to_stat("a.md"):
            errors, _ = self.scan(files, allowed)
        self.assertEqual(errors, ["docs/deep/a.md: cannot read file (Permission denied); not scanned"])

    def test_a_stat_failure_message_names_no_absolute_path(self):
        error = PermissionError(errno.EACCES, "Permission denied", "/secret/absolute/a.md")
        with self.refuse_to_stat("a.md", error=error):
            errors, _ = self.scan({"docs/a.md": "x\n"})
        self.assertEqual(errors, ["docs/a.md: cannot read file (Permission denied); not scanned"])

    def test_main_reports_a_stat_denied_file_as_a_failure(self):
        directory, root = repository({"docs/a.md": "ghost.frag\n"}, [entry("docs/a.md", "ghost.frag")])
        self.addCleanup(directory.cleanup)
        out, err = io.StringIO(), io.StringIO()
        with self.refuse_to_stat("a.md"), redirect_stdout(out), redirect_stderr(err):
            status = MODULE.main(["--root", str(root)])
        self.assertEqual(status, 1)
        self.assertIn("docs/a.md: cannot read file (Permission denied); not scanned", err.getvalue())
        self.assertNotIn("stale", err.getvalue())

    def test_main_reports_an_unreadable_file_as_a_failure(self):
        directory, root = repository({"docs/a.md": "ghost.frag\n"}, [entry("docs/a.md", "ghost.frag")])
        self.addCleanup(directory.cleanup)
        out, err = io.StringIO(), io.StringIO()
        with self.refuse_to_read("a.md"), redirect_stdout(out), redirect_stderr(err):
            status = MODULE.main(["--root", str(root)])
        self.assertEqual(status, 1)
        self.assertIn("docs/a.md: cannot read file (Permission denied); not scanned", err.getvalue())
        self.assertNotIn("stale", err.getvalue())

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


class ReadTextTests(unittest.TestCase):
    def test_failed_directory_probe_preserves_the_original_read_failure(self):
        original = Path.stat
        for operation in ("open", "fstat"):
            for probe_error in (PermissionError(errno.EACCES, "probe denied"),
                                OSError(errno.EIO, "probe failed"), RuntimeError("symlink loop")):
                with self.subTest(operation=operation, probe_error=probe_error):
                    state = {"failed": False}

                    def refuse(*args, **kwargs):
                        state["failed"] = True
                        raise OSError(errno.EIO, "original failure")

                    def metadata(path, *args, **kwargs):
                        if state["failed"] and path.name == "a.md":
                            raise probe_error
                        return original(path, *args, **kwargs)

                    with (mock.patch.object(MODULE.os, operation, side_effect=refuse),
                          mock.patch.object(Path, "stat", metadata)):
                        with self.assertRaises(MODULE.ReadFailureError) as caught:
                            MODULE.read_text(self.root, "docs/a.md")
                    self.assertEqual(str(caught.exception),
                                     "docs/a.md: cannot read file (original failure); not scanned")

    def setUp(self):
        directory, self.root = repository({"docs/a.md": ""})
        self.addCleanup(directory.cleanup)

    def test_missing_directory_empty_binary_and_invalid_utf8_inputs(self):
        self.assertIsNone(MODULE.read_text(self.root, "docs/missing.md"))
        self.assertIsNone(MODULE.read_text(self.root, "docs"))
        self.assertEqual(MODULE.read_text(self.root, "docs/a.md"), "")
        for data in (b"ghost.frag\0", b"ghost.frag\xff"):
            with self.subTest(data=data):
                (self.root / "docs/a.md").write_bytes(data)
                self.assertIsNone(MODULE.read_text(self.root, "docs/a.md"))

    def test_size_limit_and_growth_after_the_size_check(self):
        path = self.root / "docs/a.md"
        with mock.patch.object(MODULE, "MAX_INPUT", 16):
            path.write_bytes(b"x" * 16)
            self.assertEqual(MODULE.read_text(self.root, "docs/a.md"), "x" * 16)
            original_info = path.stat()
            path.write_bytes(b"x" * 17)
            self.assertIsNone(MODULE.read_text(self.root, "docs/a.md"))
            with mock.patch.object(MODULE.os, "fstat", return_value=original_info):
                self.assertIsNone(MODULE.read_text(self.root, "docs/a.md"))

    def test_unreadable_file_is_a_read_failure_not_ignored_content(self):
        with (mock.patch.object(MODULE.os, "open", side_effect=PermissionError(errno.EACCES, "Permission denied")),
              mock.patch.object(Path, "open", side_effect=PermissionError(errno.EACCES, "Permission denied"))):
            with self.assertRaises(MODULE.ReadFailureError) as caught:
                MODULE.read_text(self.root, "docs/a.md")
        self.assertEqual(str(caught.exception), "docs/a.md: cannot read file (Permission denied); not scanned")
        self.assertNotIn(str(self.root), str(caught.exception))

    def test_a_read_error_without_a_message_still_names_its_kind(self):
        with mock.patch.object(MODULE.os, "open", side_effect=PermissionError):
            with self.assertRaises(MODULE.ReadFailureError) as caught:
                MODULE.read_text(self.root, "docs/a.md")
        self.assertEqual(str(caught.exception), "docs/a.md: cannot read file (PermissionError); not scanned")

    def test_io_failure_while_reading_is_a_read_failure(self):
        with mock.patch.object(MODULE.os, "fstat", side_effect=OSError(errno.EIO, "Input/output error")):
            with self.assertRaises(MODULE.ReadFailureError) as caught:
                MODULE.read_text(self.root, "docs/a.md")
        self.assertIn("Input/output error", str(caught.exception))

    def test_vanished_and_non_file_errors_stay_ignored(self):
        for code in (errno.ENOENT, errno.ENOTDIR, errno.EISDIR, errno.ELOOP):
            with self.subTest(code=code):
                with mock.patch.object(MODULE.os, "open", side_effect=OSError(code, os.strerror(code))):
                    self.assertIsNone(MODULE.read_text(self.root, "docs/a.md"))
        # Windows reports a directory as PermissionError; it is still not a file.
        with mock.patch.object(MODULE.os, "open", side_effect=PermissionError(errno.EACCES, "Access is denied")):
            self.assertIsNone(MODULE.read_text(self.root, "docs"))

    def test_windows_invalid_argument_requires_proof_of_a_symlink_loop(self):
        path = self.root / "docs/a.md"
        loop = OSError(errno.EINVAL, "Cannot resolve filename")
        loop.winerror = 1921  # ERROR_CANT_RESOLVE_FILENAME from strict Windows realpath.
        resolution_errors = (loop, OSError(errno.ELOOP, "loop"), RuntimeError("symlink loop"))
        for error in resolution_errors:
            with self.subTest(error=error):
                with (mock.patch.object(MODULE, "contained_path", return_value=path),
                      mock.patch.object(MODULE.os, "open", side_effect=OSError(errno.EINVAL, "Invalid argument")),
                      mock.patch.object(Path, "resolve", side_effect=error) as resolve):
                    self.assertIsNone(MODULE.read_text(self.root, "docs/a.md"))
                    resolve.assert_called_once_with(strict=True)

    def test_invalid_argument_and_failed_loop_probes_stay_read_failures(self):
        path = self.root / "docs/a.md"
        for error in (None, OSError(errno.EINVAL, "Invalid argument"),
                      PermissionError(errno.EACCES, "denied"), OSError(errno.EIO, "I/O failure")):
            with self.subTest(error=error):
                with (mock.patch.object(MODULE, "contained_path", return_value=path),
                      mock.patch.object(MODULE.os, "open", side_effect=OSError(errno.EINVAL, "Invalid argument")),
                      mock.patch.object(Path, "resolve", return_value=path, side_effect=error)):
                    with self.assertRaises(MODULE.ReadFailureError):
                        MODULE.read_text(self.root, "docs/a.md")

    def test_directory_replacing_a_shader_is_not_in_the_inventory(self):
        directory, root = repository({"res/shaders/old.frag": "", "docs/a.md": "old.frag\n"})
        self.addCleanup(directory.cleanup)
        (root / "res/shaders/old.frag").unlink()
        (root / "res/shaders/old.frag").mkdir()
        errors, stats = MODULE.scan(root)
        self.assertEqual(len(errors), 1)
        self.assertTrue(errors[0].startswith("docs/a.md:1:"))
        self.assertEqual(stats["shaders"], 0)


@unittest.skipUnless(hasattr(os, "symlink"), "symlinks are unavailable")
class SymlinkTests(unittest.TestCase):
    def setUp(self):
        directory, self.root = repository({"res/shaders/real.frag": "", "docs/a.md": ""})
        self.addCleanup(directory.cleanup)
        outside = tempfile.TemporaryDirectory()
        self.addCleanup(outside.cleanup)
        self.outside = Path(outside.name) / "target.md"
        self.outside.write_text("leak.frag\n", encoding="utf-8")

    def symlink(self, relative, target, *, directory=False):
        link = self.root / relative
        try:
            link.symlink_to(target, target_is_directory=directory)
        except OSError as error:
            if os.name == "nt":
                self.skipTest(f"symlink creation unavailable: {error}")
            raise

    def test_external_symlink_is_refused_without_disclosing_target_or_content(self):
        self.symlink("docs/link.md", self.outside)
        for staged in (False, True):
            with self.subTest(staged=staged):
                if staged:
                    subprocess.run(["git", "add", "docs/link.md"], cwd=self.root, check=True)
                errors, _ = MODULE.scan(self.root)
                self.assertEqual(errors, ["docs/link.md: symlink resolves outside the repository; not read"])
                self.assertNotIn("leak.frag", "\n".join(errors))
                self.assertNotIn(str(self.outside), "\n".join(errors))
        with self.assertRaises(ValueError) as caught:
            MODULE.read_text(self.root, "docs/link.md")
        self.assertEqual(str(caught.exception), errors[0])

    def test_link_retargeted_after_listing_is_checked_again_before_reading(self):
        load_allowlist = MODULE.load_allowlist

        def retarget(root):
            allowed = load_allowlist(root)
            (root / "docs/a.md").unlink()
            self.symlink("docs/a.md", self.outside)
            return allowed

        with mock.patch.object(MODULE, "load_allowlist", side_effect=retarget):
            errors, _ = MODULE.scan(self.root)
        self.assertEqual(errors, ["docs/a.md: symlink resolves outside the repository; not read"])

    def swap_parent_after_validation(self, relative, parent):
        """Replace `parent` with a symlink to an outside copy of `relative`, once, right
        after contained_path() has accepted `relative` and before it is opened."""
        outside = tempfile.TemporaryDirectory()
        self.addCleanup(outside.cleanup)
        target = Path(outside.name) / PurePosixPath(relative).relative_to(parent)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text("leak.frag\n", encoding="utf-8")
        contained_path = MODULE.contained_path
        state = {"armed": False, "swapped": False}

        def validate_then_swap(root, name):
            path = contained_path(root, name)
            if state["armed"] and name == relative and not state["swapped"]:
                state["swapped"] = True
                (root / parent).rename(root / (parent + ".real"))
                try:
                    (root / parent).symlink_to(outside.name, target_is_directory=True)
                except OSError as error:
                    if os.name == "nt":
                        self.skipTest(f"symlink creation unavailable: {error}")
                    raise
            return path

        read_text = MODULE.read_text

        def read_armed(root, name):
            state["armed"] = True
            try:
                return read_text(root, name)
            finally:
                state["armed"] = False

        return state, validate_then_swap, read_armed

    def test_parent_swapped_for_an_external_link_after_validation_is_not_read(self):
        directory, root = repository({"res/shaders/real.frag": "", "docs/sub/a.md": "ghost.frag\n"})
        self.addCleanup(directory.cleanup)
        state, validate_then_swap, read_armed = self.swap_parent_after_validation(
            "docs/sub/a.md", "docs/sub")
        with (mock.patch.object(MODULE, "contained_path", side_effect=validate_then_swap),
              mock.patch.object(MODULE, "read_text", side_effect=read_armed)):
            errors, _ = MODULE.scan(root)
        self.assertTrue(state["swapped"])
        self.assertEqual(errors, ["docs/sub/a.md: symlink resolves outside the repository; not read"])
        self.assertNotIn("leak.frag", "\n".join(errors))

    def test_swapped_parent_is_refused_without_a_kernel_handle_path_too(self):
        directory, root = repository({"docs/sub/a.md": "ghost.frag\n"})
        self.addCleanup(directory.cleanup)
        state, validate_then_swap, read_armed = self.swap_parent_after_validation(
            "docs/sub/a.md", "docs/sub")
        with (mock.patch.object(MODULE, "contained_path", side_effect=validate_then_swap),
              mock.patch.object(MODULE, "handle_path", return_value=None),
              self.assertRaises(MODULE.OutsideRepositoryError)):
            read_armed(root, "docs/sub/a.md")
        self.assertTrue(state["swapped"])

    def test_unavailable_handle_location_fails_closed_for_an_inside_file(self):
        (self.root / "docs/a.md").write_text("ghost.frag\n", encoding="utf-8")
        with mock.patch.object(MODULE, "handle_path", return_value=None):
            with self.assertRaises(MODULE.UnverifiableLocationError) as caught:
                MODULE.read_text(self.root, "docs/a.md")
            errors, _ = MODULE.scan(self.root)
        self.assertIsInstance(caught.exception, MODULE.OutsideRepositoryError)
        self.assertEqual(errors, [MODULE.UNVERIFIABLE_MESSAGE])
        self.assertNotIn("ghost.frag", "\n".join(errors))

    def test_aborted_scan_does_not_report_unscanned_exemptions_as_stale(self):
        files = {"docs/a.md": "ghost.frag\n", "docs/b.md": "other.vert\n"}
        allowed = [entry("docs/a.md", "ghost.frag"), entry("docs/b.md", "other.vert"),
                   entry("docs/gone.md", "missing.comp")]
        directory, root = repository(files, allowed)
        self.addCleanup(directory.cleanup)
        real_handle_path = MODULE.handle_path

        def allowlist_only(descriptor):
            """Name the allowlist's location, then lose it for every scanned file."""
            state["calls"] += 1
            return real_handle_path(descriptor) if state["calls"] % 2 else None

        def run(call):
            state["calls"] = 0
            with mock.patch.object(MODULE, "handle_path", side_effect=allowlist_only):
                return call()

        state = {"calls": 0}
        errors, _ = run(lambda: MODULE.scan(root))
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            status = run(lambda: MODULE.main(["--root", str(root)]))
        self.assertEqual(errors, [MODULE.UNVERIFIABLE_MESSAGE])
        self.assertNotIn("stale", "\n".join(errors) + err.getvalue())
        self.assertEqual(status, 1)
        self.assertIn(MODULE.UNVERIFIABLE_MESSAGE, err.getvalue())

    def test_completed_scan_still_reports_stale_entries_next_to_used_ones(self):
        files = {"docs/a.md": "ghost.frag\n", "docs/b.md": "fine\n"}
        directory, root = repository(files, [entry("docs/a.md", "ghost.frag"), entry("docs/b.md", "other.vert")])
        self.addCleanup(directory.cleanup)
        errors, _ = MODULE.scan(root)
        self.assertEqual(len(errors), 1)
        self.assertIn("stale entry 'other.vert' for docs/b.md (no longer a missing-shader mention)", errors[0])

    def test_swap_back_and_forth_around_the_fallback_recheck_is_not_trusted(self):
        """The window the path-based fallback left open: the parent points outside at
        open time, is restored while the path is validated again, and points outside
        again when the validated path is stat()ed."""
        directory, root = repository({"docs/sub/a.md": "ghost.frag\n"})
        self.addCleanup(directory.cleanup)
        outside = tempfile.TemporaryDirectory()
        self.addCleanup(outside.cleanup)
        (Path(outside.name) / "a.md").write_text("leak.frag\n", encoding="utf-8")
        parent, real = root / "docs/sub", root / "docs/sub.real"
        contained_path, real_stat = MODULE.contained_path, os.stat
        calls = {"validate": 0, "armed": False}

        def link_outside():
            try:
                parent.symlink_to(outside.name, target_is_directory=True)
            except OSError as error:
                if os.name == "nt":
                    self.skipTest(f"symlink creation unavailable: {error}")
                raise

        def validate_and_race(base, name):
            calls["validate"] += 1
            if calls["validate"] == 2:
                parent.unlink()  # restored while the path is validated again
                real.rename(parent)
            path = contained_path(base, name)
            if calls["validate"] == 1:
                parent.rename(real)  # open() will now follow the outside link
                link_outside()
            elif calls["validate"] == 2:
                calls["armed"] = True  # the next stat() is the fallback's
            return path

        def stat_and_race(target, *args, **kwargs):
            if calls["armed"]:
                calls["armed"] = False
                parent.rename(real)  # outside again before the stat
                link_outside()
            return real_stat(target, *args, **kwargs)

        with (mock.patch.object(MODULE, "contained_path", side_effect=validate_and_race),
              mock.patch.object(MODULE, "handle_path", return_value=None),
              mock.patch.object(MODULE.os, "stat", side_effect=stat_and_race)):
            try:
                text = MODULE.read_text(root, "docs/sub/a.md")
            except MODULE.OutsideRepositoryError:
                text = None
        self.assertIsNone(text)

    def test_handle_location_is_judged_against_the_checkout(self):
        outside = self.outside.parent
        with open(self.root / "docs/a.md", "rb") as inside, open(self.outside, "rb") as external:
            if MODULE.handle_path(inside.fileno()) is None:
                self.skipTest("the platform cannot name an open handle's location")
            self.assertEqual(MODULE.handle_path(inside.fileno()), (self.root / "docs/a.md").resolve())
            self.assertTrue(MODULE.handle_path(external.fileno()).is_relative_to(outside.resolve()))

    def test_internal_symlinks_are_read_and_supply_shader_names(self):
        (self.root / "docs/a.md").write_text("ghost.frag\n", encoding="utf-8")
        self.symlink("docs/link.md", Path("a.md"))
        self.symlink("res/shaders/alias.frag", Path("real.frag"))
        (self.root / "docs/valid.md").write_text("alias.frag\n", encoding="utf-8")
        errors, stats = MODULE.scan(self.root)
        self.assertEqual(len(errors), 2)
        self.assertTrue(errors[0].startswith("docs/a.md:1:"))
        self.assertTrue(errors[1].startswith("docs/link.md:1:"))
        self.assertEqual(stats["shaders"], 2)
        with mock.patch.object(MODULE, "MAX_INPUT", 3):
            self.assertIsNone(MODULE.read_text(self.root, "docs/link.md"))

    def test_external_shader_symlink_does_not_supply_a_shader(self):
        self.symlink("res/shaders/alias.frag", self.outside)
        (self.root / "docs/a.md").write_text("alias.frag\n", encoding="utf-8")
        errors, stats = MODULE.scan(self.root)
        self.assertEqual(len(errors), 2)
        self.assertTrue(errors[0].startswith("docs/a.md:1: names shader 'alias.frag'"))
        self.assertEqual(errors[1], "res/shaders/alias.frag: symlink resolves outside the repository; not read")
        self.assertEqual(stats["shaders"], 1)

    def test_dangling_internal_shader_link_is_absent(self):
        self.symlink("res/shaders/alias.frag", Path("missing.frag"))
        (self.root / "docs/a.md").write_text("alias.frag\n", encoding="utf-8")
        errors, stats = MODULE.scan(self.root)
        self.assertEqual(len(errors), 1)
        self.assertTrue(errors[0].startswith("docs/a.md:1: names shader 'alias.frag'"))
        self.assertEqual(stats["shaders"], 1)

    def test_dangling_external_link_is_still_refused(self):
        self.outside.unlink()
        self.symlink("docs/link.md", self.outside)
        errors, _ = MODULE.scan(self.root)
        self.assertEqual(errors, ["docs/link.md: symlink resolves outside the repository; not read"])

    def test_symlinked_parent_directory_is_checked(self):
        self.symlink("docs/linked", self.outside.parent, directory=True)
        with self.assertRaises(ValueError) as caught:
            MODULE.read_text(self.root, "docs/linked/target.md")
        self.assertEqual(str(caught.exception),
                         "docs/linked/target.md: symlink resolves outside the repository; not read")

    def test_symlink_loop_is_ignored(self):
        self.symlink("res/shaders/loop.frag", Path("loop.frag"))
        errors, stats = MODULE.scan(self.root)
        self.assertEqual(errors, [])
        self.assertEqual(stats["shaders"], 1)
        self.assertIsNone(MODULE.read_text(self.root, "res/shaders/loop.frag"))

    def test_external_allowlist_symlink_is_refused_without_reading_it(self):
        (self.root / ALLOWLIST).unlink()
        self.symlink(ALLOWLIST, self.outside)
        errors, _ = MODULE.scan(self.root)
        self.assertEqual(errors, [f"{ALLOWLIST}: symlink resolves outside the repository; not read"])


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
