"""Reject false evidence even when the submitted digest matches the file."""

import struct
import sys
import tempfile
import unittest
import wave
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.golden_path.common import HERE, local, note, read, save
from tools.golden_path.evidence import artifact, parts
from tools.golden_path.path import load


def sample(pixels, width=1):
    def chunk(tag, body):
        return (struct.pack(">I", len(body)) + tag + body +
                struct.pack(">I", zlib.crc32(tag + body)))

    header = struct.pack(">IIBBBBB", width, 1, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))


class EvidenceTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def test_png_requires_complete_scanlines_and_valid_filter(self):
        file = self.root / "view.png"
        for data in (sample(b"\x00abc", 2), sample(b"\x05abc"), sample(b"\x00abc")[:-1]):
            with self.subTest(data=data), self.assertRaises(ValueError):
                file.write_bytes(data)
                artifact(self.root, "view", file.name, "image/png")
        file.write_bytes(sample(b"\x00abc"))
        self.assertEqual(artifact(self.root, "view", file.name, "image/png")["path"], file.name)

    def test_constant_multibyte_frames_are_silent(self):
        file = self.root / "view.wav"

        def write(data):
            with wave.open(str(file), mode="wb") as stream:
                stream.setparams((2, 2, 44100, 0, "NONE", ""))
                stream.writeframes(data)

        write(b"\x00\x01\x02\x03" * 10)
        with self.assertRaises(ValueError):
            artifact(self.root, "view", file.name, "audio/wav")
        write(b"\x01\x00\x02\x00\x03\x00\x04\x00" * 10)
        self.assertEqual(artifact(self.root, "view", file.name, "audio/wav")["path"], file.name)

    def test_private_sources_and_notes_are_rejected(self):
        for folder in ("logs", "build", "scratch", "docs/internal"):
            (self.root / folder).mkdir(parents=True)
            name = f"{folder}/note.txt"
            (self.root / name).write_text("private", encoding="utf-8")
            with self.subTest(name=name), self.assertRaises(ValueError):
                local(self.root, name)
        for value in ("see /tmp/x", r"see C:\tmp\x", "data:image/png;base64,AA=="):
            with self.subTest(value=value), self.assertRaises(ValueError):
                note(value)

    def test_split_checks_order_and_budget(self):
        rows = [dict(id=key, what="panel", joins="hinged", budget="40 triangles")
                for key in ("left", "middle", "right")]
        self.assertEqual(parts({"parts": rows}), ["left", "middle", "right"])
        for change in ({"id": "right"}, {"depends": ["right"]}, {"budget": " "}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                parts({"parts": [dict(rows[0], **change), *rows[1:]]})

    def test_override_cannot_skip_review_or_use_a_future_dependency(self):
        save(self.root / "base.json", read(HERE / "paths/base.json"))
        source = read(HERE / "paths/plant.json")
        save(self.root / "plant.json", source)
        self.assertEqual(load("plant", self.root), load("plant"))
        for change in ({"depends_on": ["accept"]}, {"inputs": ["unknown"]},
                       {"feedback": "assemble"}, {"approve": "anyone"},
                       {"skip": "No reviewer available."}, {"check": " "}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                override = dict(id="judge", **change)
                save(self.root / "plant.json", dict(source, steps=[override]))
                load("plant", self.root)

    def test_inherited_check_changes_the_path_hash(self):
        source = read(HERE / "paths/base.json")
        step = next(row for row in source["steps"] if row["id"] == "budgets")
        step["check"] += " Also measure overdraw."
        save(self.root / "base.json", source)
        save(self.root / "plant.json", read(HERE / "paths/plant.json"))
        self.assertNotEqual(load("plant", self.root)["hash"], load("plant")["hash"])


if __name__ == "__main__":
    unittest.main()
