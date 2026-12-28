#!/usr/bin/env python3
"""The audio dependency check accepts this repository and refuses each kind of drift."""

import json
import pathlib
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import check_audio_dependencies as gate  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
COPIED = (gate.RECORD, "THIRD_PARTY_LICENSES.md", "vendor/CMakeLists.txt",
          "tools/ci/deps-lock.json", "tools/ci/image/git.lock")


class AudioDependencies(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name)
        shutil.copytree(REPOSITORY / "vendor/steam-audio", self.root / "vendor/steam-audio")
        shutil.copytree(REPOSITORY / "vendor/steam-audio-sdk", self.root / "vendor/steam-audio-sdk")
        (self.root / "data").mkdir()
        for name in COPIED:
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(REPOSITORY / name, self.root / name)
        self.record = json.loads((self.root / gate.RECORD).read_text(encoding="utf-8"))

    def problems(self):
        (self.root / gate.RECORD).write_text(json.dumps(self.record), encoding="utf-8")
        return "\n".join(gate.check(self.root))

    def test_repository_copy_passes(self):
        self.assertEqual(self.problems(), "")

    def test_windows_line_endings_pass(self):
        path = self.root / "vendor/steam-audio/reverb_effect.cpp"
        path.write_bytes(path.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
        self.assertEqual(self.problems(), "")

    def test_tampered_hash_fails(self):
        files = self.record["libraries"][0]["files"]
        files["vendor/steam-audio/reverb_effect.cpp"] = "0" * 64
        self.assertIn("does not match its recorded sha256", self.problems())

    def test_edited_and_added_sources_fail(self):
        (self.root / "vendor/steam-audio/reverb_effect.h").write_text("changed\n", encoding="utf-8")
        (self.root / "vendor/steam-audio/extra.cpp").write_text("\n", encoding="utf-8")
        found = self.problems()
        self.assertIn("reverb_effect.h does not match", found)
        self.assertIn("extra.cpp is not in the record", found)

    def test_version_and_commit_drift_fail(self):
        library = self.record["libraries"][1]
        library["version"], library["commit"] = "0.11.23", "1" * 40
        found = self.problems()
        for source in ("vendor/CMakeLists.txt", "deps-lock.json", "git.lock"):
            self.assertIn(source, found)

    def test_refused_licence_and_missing_notice_fail(self):
        self.record["libraries"][0]["spdx"] = "GPL-3.0-only"
        (self.root / "THIRD_PARTY_LICENSES.md").write_text("none\n", encoding="utf-8")
        found = self.problems()
        self.assertIn("licence is not allowed", found)
        self.assertIn("has no row", found)

    def test_data_licence_rule(self):
        (self.root / "data/head.sofa").write_bytes(b"\0hrtf")
        self.assertIn("audio data is not in the record", self.problems())
        entry = {"name": "SADIE II", "path": "data/head.sofa", "spdx": "Apache-2.0",
                 "source": "https://example.invalid/sadie",
                 "sha256": gate.digest(self.root / "data/head.sofa")}
        self.record["data"] = [entry]
        self.assertEqual(self.problems(), "")
        entry["name"] = "Another set"
        self.assertIn("data licence is not allowed", self.problems())
        entry["spdx"] = "CC0-1.0"
        self.assertEqual(self.problems(), "")

    def test_release_pins_and_notices_are_checked(self):
        sdk = next(l for l in self.record["libraries"] if l["obtained"] == "release")
        hrtf = self.record["data"][0]
        for entry in (sdk, hrtf):
            entry["archive"]["sha256"], kept = "abc", entry["archive"]["sha256"]
            self.assertIn("every archive and file needs a sha256", self.problems())
            entry["archive"]["sha256"] = kept
        files = sdk["platforms"]["linux-x64"]
        files["../libphonon.so"] = files["lib/libphonon.so"]
        self.assertIn("unsafe path", self.problems())
        del files["../libphonon.so"]
        self.assertEqual(self.problems(), "")
        (self.root / "vendor/steam-audio-sdk/NOTICE.txt").write_text("changed\n", encoding="utf-8")
        self.assertIn("NOTICE.txt does not match", self.problems())
        (self.root / "vendor/steam-audio-sdk/NOTICE.txt").unlink()
        self.assertIn("NOTICE.txt is missing", self.problems())


if __name__ == "__main__":
    unittest.main()
