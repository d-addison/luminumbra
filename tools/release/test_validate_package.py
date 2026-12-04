#!/usr/bin/env python3
"""Release archive policy regressions for tar and ZIP packages."""

import contextlib
import io
import re
import stat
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
    SENTINELS = ("res/shaders/g_buffer.vert", "data/audio/music.bank.json",
                 "worlds/atlas/presets/default.json")

    def test_binary_runtime_layouts(self):
        for suffix, extension in ((".tar.gz", ""), (".zip", ".exe")):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                executables = ["pkg/bin/luminumbra_" + app + "_app" + extension
                               for app in ("client", "server")]
                cases = {
                    "old install": (executables + ["pkg/share/luminumbra/" + name
                                                  for name in self.SENTINELS
                                                  if not name.startswith("data/audio/")], False),
                    "share layout with metadata": (executables + ["pkg/share/luminumbra/" + name
                                                                for name in self.SENTINELS], False),
                    "root install": (executables + ["pkg/" + name for name in self.SENTINELS], True),
                    "split roots": (executables + ["pkg/bin/" + self.SENTINELS[0]] +
                                    ["pkg/" + name for name in self.SENTINELS[1:]], False),
                    "server outside root": ([executables[0], "other/" + executables[1]] +
                                            ["pkg/" + name for name in self.SENTINELS], False),
                    "no wrapper": ([name.removeprefix("pkg/") for name in executables] +
                                   list(self.SENTINELS), True),
                    "client only": ([executables[0]] + ["pkg/" + name for name in self.SENTINELS], True),
                    "server only": ([executables[1]] + ["pkg/" + name for name in self.SENTINELS], True),
                    "mixed case": (executables + ["pkg/" + name.upper() for name in self.SENTINELS],
                                   bool(extension)),
                }
                for missing in self.SENTINELS:
                    cases["missing " + missing] = (
                        executables + ["pkg/" + name for name in self.SENTINELS if name != missing], False)
                for label, (entries, accepted) in cases.items():
                    with self.subTest(suffix=suffix, case=label):
                        self.make_archive(path, entries)
                        rc, output = self.run_main(path)
                        self.assertEqual(rc, 0 if accepted else 1, output)
                        if not accepted:
                            self.assertIn("no packaged runtime root", output)

    def test_runtime_sentinels_follow_source_and_refuse_drift(self):
        self.assertEqual(validator.runtime_sentinels(), self.SENTINELS)
        source = (Path(__file__).resolve().parents[2] /
                  "src/luminumbra_client/app/RuntimeRoot.cpp").read_text(encoding="utf-8")
        # Changing both C++ paths changes archive validation without a Python list edit.
        updated = source.replace("res/shaders/g_buffer.vert", "res/shaders/weather_system.frag")
        with patch.object(Path, "read_text", return_value=updated):
            self.assertEqual(validator.runtime_sentinels()[0], "res/shaders/weather_system.frag")
            members = [("pkg/bin/luminumbra_client_app", "file")] + [
                ("pkg/" + name, "file") for name in self.SENTINELS]
            self.assertEqual(len(validator.runtime_layout_errors(members)), 1)
        for invalid in ("", source.replace("HasRuntimeAssets", "UnknownDiscovery"),
                        source[:source.index("std::filesystem::path ResolveRuntimeRoot")],
                        source.replace("res/shaders/g_buffer.vert", "../outside"),
                        source.replace("res/shaders/g_buffer.vert", "."),
                        source.replace("res/shaders/g_buffer.vert", ""),
                        source.replace("res/shaders/g_buffer.vert", "other", 1)):
            with self.subTest(source=invalid[:40]), patch.object(Path, "read_text", return_value=invalid):
                with self.assertRaisesRegex(ValueError, "cannot read runtime-root sentinels"):
                    validator.runtime_sentinels()
        with patch.object(Path, "read_text", side_effect=PermissionError("unreadable")):
            with self.assertRaises(PermissionError):
                validator.runtime_sentinels()

    def test_runtime_paths_and_member_types(self):
        for suffix in (".tar.gz", ".zip"):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                valid = ["pkg/bin/luminumbra_client_app.exe", "pkg/bin/luminumbra_server_app.exe"] + [
                    "pkg/" + name for name in self.SENTINELS]
                for transform in (lambda name: name, lambda name: "./" + name,
                                  lambda name: name.replace("/", "\\"), lambda name: name.upper()):
                    self.make_archive(path, [transform(name) for name in valid])
                    self.assertEqual(self.run_main(path)[0], 0)
                self.make_archive(path, valid + ["pkg/DATA/audio/music.bank.json"])
                self.assertEqual(self.run_main(path)[0], 1)
                for invalid in ("../pkg/bin/luminumbra_client_app.exe",
                                "/pkg/bin/luminumbra_client_app.exe",
                                "C:/pkg/bin/luminumbra_client_app.exe",
                                "C:pkg/bin/luminumbra_client_app.exe",
                                "//server/share/bin/luminumbra_client_app.exe"):
                    self.make_archive(path, valid + [invalid])
                    self.assertEqual(self.run_main(path)[0], 1, invalid)
                # A directory, link, special entry or duplicate cannot stand in for
                # a regular sentinel, executable or one of their parent directories.
                for target in (valid[0], *valid[2:], "pkg/data"):
                    for kind in ("dir", "link", "special", "duplicate", "file-directory", "link-directory"):
                        with self.subTest(suffix=suffix, target=target, kind=kind):
                            members = [name for name in valid if name != target or kind == "duplicate"]
                            self.make_archive(path, members)
                            if suffix == ".zip":
                                with zipfile.ZipFile(path, "a") as archive:
                                    directory = kind in ("dir", "file-directory", "link-directory")
                                    member = zipfile.ZipInfo(target + ("/" if directory else ""))
                                    member.create_system = 3
                                    member.external_attr = {"dir": stat.S_IFDIR, "link": stat.S_IFLNK,
                                                            "special": stat.S_IFIFO,
                                                            "file-directory": stat.S_IFREG,
                                                            "link-directory": stat.S_IFLNK,
                                                            "duplicate": stat.S_IFREG}[kind] << 16
                                    # Parent duplicates need two entries to be ambiguous too.
                                    if kind == "duplicate" and target not in valid:
                                        archive.writestr(member, b"")
                                    if kind == "duplicate":
                                        with self.assertWarns(UserWarning):
                                            archive.writestr(member, b"")
                                    else:
                                        archive.writestr(member, b"")
                            else:
                                # Tar append is unavailable for gzip, so rewrite this fixture.
                                with tarfile.open(path, "w:gz") as archive:
                                    for name in members:
                                        archive.addfile(tarfile.TarInfo(name), io.BytesIO())
                                    member = tarfile.TarInfo(target)
                                    member.type = {"dir": tarfile.DIRTYPE, "link": tarfile.SYMTYPE,
                                                   "special": tarfile.FIFOTYPE,
                                                   "file-directory": tarfile.DIRTYPE,
                                                   "link-directory": tarfile.SYMTYPE,
                                                   "duplicate": tarfile.REGTYPE}[kind]
                                    member.linkname = "outside"
                                    if kind == "duplicate" and target not in valid:
                                        archive.addfile(member)
                                    archive.addfile(member)
                            expected = 0 if target == "pkg/data" and (kind == "dir" or
                                            suffix == ".tar.gz" and kind == "file-directory") else 1
                            self.assertEqual(self.run_main(path)[0], expected)

    def test_cmake_runtime_install_keeps_metadata_and_omits_private_directories(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
        install = re.search(r"  install\(DIRECTORY data res worlds\b.*?\)\n", cmake, re.DOTALL)
        self.assertIsNotNone(install)
        with tempfile.TemporaryDirectory() as temp:
            source, build, stage = (Path(temp) / name for name in ("source", "build", "stage"))
            kept = self.SENTINELS + ("data/audio/sfx_main.bank.json", "data/audioX/keep.json",
                                     "res/audioX/keep.json", "res/captures.json")
            omitted = ("res/audio/private.bank", "captures/frame.json", "data/captures/frame.json")
            for name in kept + omitted:
                destination = source / name
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_text("fixture", encoding="utf-8")
            (source / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\nproject(RuntimeLayout LANGUAGES NONE)\n" +
                install[0] + "\n", encoding="utf-8")
            for command in (["cmake", "-S", str(source), "-B", str(build)],
                            ["cmake", "--install", str(build), "--prefix", str(stage)]):
                result = subprocess.run(command, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            for name in kept:
                self.assertTrue((stage / name).is_file(), name)
            for name in omitted:
                self.assertFalse((stage / name).exists(), name)

    def test_pipeline_registers_and_runs_archive_validation_for_both_platforms(self):
        root = Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        for platform, suffix in (("linux", ".tar.gz"), ("windows", ".zip")):
            # Split at a sibling job, keeping the nested steps in this job.
            job = re.search(r"\n  binary-" + platform + r":\n(.*?)(?=\n  [a-z][\w-]*:|\Z)",
                            workflow, re.DOTALL)[1]
            self.assertLess(job.index("--target package"), job.index("tools/release/validate_package.py"))
            self.assertLess(job.index("tools/release/validate_package.py"), job.index("actions/attest-"))
            self.assertIn(suffix, job)
        self.assertIn('"tools/release/test_validate_package.py",',
                      (root / "tools/ci/ci_paths.py").read_text(encoding="utf-8"))
        cmake = (root / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(cmake, r"add_test\(NAME ReleasePackageRuntimeLayout\s+"
                         r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B '
                         r"\$\{CMAKE_SOURCE_DIR\}/tools/release/test_validate_package.py\)")

    def test_empty_source_and_truncated_archives(self):
        with tempfile.TemporaryDirectory() as temp:
            for suffix in (".tar.gz", ".zip"):
                path = Path(temp) / ("package" + suffix)
                self.make_archive(path, [])
                self.assertEqual(self.run_main(path)[0], 0)
                self.make_archive(path, ["pkg/bin/luminumbra_client_app"] +
                                  ["pkg/" + name for name in self.SENTINELS])
                contents = path.read_bytes()
                path.write_bytes(contents[:len(contents) // 2])
                cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, str(path)],
                                     capture_output=True, text=True)
                self.assertNotEqual(cli.returncode, 0, cli.stdout + cli.stderr)
                self.assertNotIn("PASS", cli.stdout)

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
