#!/usr/bin/env python3
"""Staging copies exactly the recorded files and refuses anything altered."""

import hashlib
import json
import pathlib
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import stage_steam_audio as tool  # noqa: E402


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Deployment(unittest.TestCase):
    def test_programs_depend_on_one_runtime_copy(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        module = (root / "cmake/steam-audio.cmake").read_text(encoding="utf-8")
        configure, deploy = module.split("function(luminumbra_deploy_steam_audio target)")
        self.assertIn("add_custom_target(luminumbra_steam_audio_files DEPENDS", configure)
        self.assertIn("${runtime_dir}/steam-audio/notices/${notice}", configure)
        self.assertIn("add_dependencies(${target} luminumbra_steam_audio_files)", deploy)
        self.assertNotIn("POST_BUILD", module)
        # The standalone probes and the engine both need a destination before configuration.
        for project in (root, root / "tools/audio/qualification"):
            with self.subTest(project=project):
                script = (project / "CMakeLists.txt").read_text(encoding="utf-8")
                before, _ = script.split("luminumbra_configure_steam_audio()")
                self.assertIn("set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ", before)


class Stage(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name)
        self.archives = self.root / "archives"
        self.archives.mkdir()
        (self.root / "vendor").mkdir()
        (self.root / "vendor/NOTICE.txt").write_text("notice", encoding="utf-8")
        self.entry = {"name": "Steam Audio SDK", "version": "1", "obtained": "release",
                      "notices": ["vendor/NOTICE.txt"],
                      "platforms": {"any": {"include/a.h": {"member": "x/a.h", "sha256": digest(b"header")}},
                                    "linux-x64": {"lib/a.so": {"member": "x/a.so", "sha256": digest(b"linux")}},
                                    "windows-x64": {"bin/a.dll": {"member": "x/a.dll", "sha256": digest(b"dll")}}}}
        self.path = self.archives / tool.archive_name(self.entry)
        self.write_archive()

    def write_archive(self, header=b"header"):
        with zipfile.ZipFile(self.path, "w") as archive:
            for name, data in (("x/a.h", header), ("x/a.so", b"linux"), ("x/a.dll", b"dll"),
                               ("x/other", b"unrecorded")):
                archive.writestr(name, data)
        data = self.path.read_bytes()
        self.entry["archive"] = {"url": "https://invalid.example/a.zip", "bytes": len(data),
                                 "sha256": digest(data)}

    def stage(self, platform="linux-x64"):
        (self.root / "vendor/audio-dependencies.json").write_text(
            json.dumps({"libraries": [self.entry], "data": []}), encoding="utf-8")
        output = self.root / "out"
        tool.stage(self.root, self.archives, output, platform)
        return sorted(p.relative_to(output).as_posix() for p in output.rglob("*") if p.is_file())

    def refused(self, message):
        with self.assertRaisesRegex(tool.StageError, message):
            self.stage()
        self.assertEqual([p.name for p in self.root.iterdir() if p.name.startswith("out")], [])

    def test_only_recorded_files_of_the_platform(self):
        self.assertEqual(self.stage(), ["include/a.h", "lib/a.so", "notices/NOTICE.txt"])

    def test_windows_platform(self):
        self.assertEqual(self.stage("windows-x64"), ["bin/a.dll", "include/a.h", "notices/NOTICE.txt"])

    def test_altered_archive_is_refused(self):
        data = bytearray(self.path.read_bytes())
        data[40] ^= 1
        self.path.write_bytes(data)
        self.refused("recorded size and sha256")

    def test_altered_member_is_refused(self):
        self.write_archive(header=b"changed")
        self.refused("include/a.h does not match")

    def test_missing_archive_is_not_downloaded(self):
        self.path.unlink()
        self.refused("is missing")


if __name__ == "__main__":
    unittest.main()
