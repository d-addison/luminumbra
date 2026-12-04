#!/usr/bin/env python3
"""Release archive policy regressions for tar and ZIP packages."""

import contextlib
import io
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_package as validator


class PackageTests(unittest.TestCase):
    def test_forbidden_rules_and_portable_separators(self):
        paths = ["references", "references/x", "pkg/references", "pkg/references/x"]
        for rule in (".banso", "assets/audio", "res/audio", "vendor/steamworks"):
            for prefix in ("", "pkg/", "pkg/nested/"):
                paths.extend((prefix + rule, prefix + rule + "/x"))
        for suffix in ("aac", "flac", "m4a", "mp3", "ogg", "opus", "wav", "wma"):
            paths.extend(("pkg/sound." + suffix, "pkg/sound." + suffix.upper()))
        for name in paths:
            for spelling in (name, name.upper(), name.replace("/", "\\"), name.upper().replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertTrue(validator.is_forbidden(spelling))

    def test_allowed_lookalikes_and_shader_reference_fixtures(self):
        for name in ("pkg/test/rendering/shader_scenes/references/material.ppm",
                     "test/rendering/shader_scenes/references/material.ppm",
                     "docs/references.md", "pkg/my-references/x", "pkg/referencesX/y",
                     "pkg/assets/audioX/file", "pkg/res/audio.md", "pkg/vendor/steamworks.txt",
                     "pkg/.banso-config", "pkg/sound.wav.txt", "C:/pkg/docs/readme.txt"):
            for spelling in (name, name.replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertFalse(validator.is_forbidden(spelling))

    def test_references_ban_applies_at_any_depth(self):
        for name in ("pkg/subdir/references/x", "pkg/a/b/references/", "pkg/a/b/references",
                     "a/b/c/references/x.ppm", "pkg/docs/references/x",
                     "references/test/rendering/shader_scenes/references/x.ppm",
                     "x/y/test/rendering/shader_scenes/references/x.ppm",
                     "pkg/x/test/rendering/shader_scenes/references/x.ppm",
                     "pkg/test/rendering/other/references/x.ppm",
                     "pkg/test/rendering/shader_scenes/references/references/x.ppm",
                     "pkg/test/rendering/shader_scenes/references/sub/references/x.ppm",
                     "pkg/test/rendering/references/x.ppm",
                     "pkg/test/shader_scenes/references/x.ppm"):
            for spelling in (name, name.upper(), name.replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertTrue(validator.is_forbidden(spelling))

    def test_shader_fixture_allowance_stays_scoped_to_one_tree(self):
        for name in ("test/rendering/shader_scenes/references",
                     "test/rendering/shader_scenes/references/",
                     "pkg/test/rendering/shader_scenes/references/",
                     "pkg/test/rendering/shader_scenes/references/sub/material.ppm",
                     "pkg/test/rendering/shader_scenes/references_old/x.ppm",
                     "pkg/test/rendering/shader_scenes/referencesX/x.ppm"):
            for spelling in (name, name.upper(), name.replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertFalse(validator.is_forbidden(spelling))
        for name in ("pkg/test/rendering/shader_scenes/references/sound.wav",
                     "pkg/test/rendering/shader_scenes/references/.banso/state"):
            with self.subTest(name=name):
                self.assertTrue(validator.is_forbidden(name))

    def make_archive(self, path, entries):
        if path.suffix == ".zip":
            with zipfile.ZipFile(path, "w") as archive:
                for name in entries:
                    archive.writestr(name, b"fixture")
        else:
            with tarfile.open(path, "w:gz") as archive:
                for name in entries:
                    member = tarfile.TarInfo(name)
                    member.size = 7
                    archive.addfile(member, io.BytesIO(b"fixture"))

    def run_main(self, *paths):
        output = io.StringIO()
        with patch.object(sys, "argv", [validator.__file__, *map(str, paths)]), contextlib.redirect_stdout(output):
            result = validator.main()
        return result, output.getvalue()

    def test_main_and_cli_real_archives_and_multiple_inputs(self):
        with tempfile.TemporaryDirectory() as temp:
            paths = [Path(temp) / "source.tar.gz", Path(temp) / "package.zip"]
            clean = ["pkg/docs/readme.txt", "pkg/test/rendering/shader_scenes/references/material.ppm"]
            offenders = ["pkg/references/old.ppm", "pkg/.banso/state", "pkg\\sound.WAV"]
            for path in paths:
                self.make_archive(path, clean)
            for selected in ([paths[0]], [paths[1]], paths):
                with self.subTest(selected=selected):
                    rc, output = self.run_main(*selected)
                    self.assertEqual(rc, 0)
                    self.assertIn("PASS", output)
                    cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, *map(str, selected)],
                                         capture_output=True, text=True)
                    self.assertEqual(cli.returncode, 0, cli.stderr)
                    self.assertIn("PASS", cli.stdout)
            for index, path in enumerate(paths):
                # ZIP supports backslash member names; the policy normalizes them for either format.
                self.make_archive(path, clean + offenders)
                rc, output = self.run_main(path)
                self.assertEqual(rc, 1)
                self.assertEqual(output.count("forbidden package entry:"), len(offenders))
                self.assertNotIn("PASS", output)
                cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, *map(str, paths)],
                                     capture_output=True, text=True)
                self.assertEqual(cli.returncode, 1, cli.stderr)
                self.assertEqual(cli.stdout.count("forbidden package entry:"), (index + 1) * len(offenders))
                for name in offenders:
                    self.assertIn("forbidden package entry: " + name, output)
            rc, output = self.run_main(*paths)
            self.assertEqual(rc, 1)
            self.assertEqual(output.count("forbidden package entry:"), 2 * len(offenders))

    def test_unsupported_archive_still_raises_and_cli_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "unsupported.txt"
            path.write_bytes(b"not an archive")
            with self.assertRaisesRegex(ValueError, "unsupported archive"):
                validator.names(path)
            with self.assertRaisesRegex(ValueError, "unsupported archive"):
                self.run_main(path)
            cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, str(path)],
                                 capture_output=True, text=True)
            self.assertNotEqual(cli.returncode, 0)
            self.assertIn("unsupported archive", cli.stderr)


if __name__ == "__main__":
    unittest.main()
