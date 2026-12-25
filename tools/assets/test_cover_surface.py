#!/usr/bin/env python3
"""Tests for the cover surface validator (cover_kit_surface.v1)."""

from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "tools" / "blender"))

import cover_surface as cs  # noqa: E402

PARTS = {"fern": "scatter", "moss": "scatter", "rock_a": "prop", "rug": "surface"}


def ktx2(side: int, levels: int | None = None, *, magic: bytes = cs.KTX2_MAGIC, extra: int = 0) -> bytes:
    header = bytearray(80 + extra)
    header[:12] = magic
    header[20:24] = side.to_bytes(4, "little")
    header[24:28] = side.to_bytes(4, "little")
    header[40:44] = (side.bit_length() if levels is None else levels).to_bytes(4, "little")
    return bytes(header)


def rgba8(side: int, alpha_of_level) -> bytes:
    """A plain RGBA8 KTX2 whose alpha at each mip level is `alpha_of_level(level)`."""
    levels = side.bit_length()
    header = bytearray(80 + 24 * levels)
    header[:12] = cs.KTX2_MAGIC
    header[12:16] = (37).to_bytes(4, "little")
    header[20:24] = side.to_bytes(4, "little")
    header[24:28] = side.to_bytes(4, "little")
    header[40:44] = levels.to_bytes(4, "little")
    body = bytearray()
    for level in range(levels):
        edge = max(side >> level, 1)
        offset = len(header) + len(body)
        size = edge * edge * 4
        at = 80 + level * 24
        header[at:at + 8] = offset.to_bytes(8, "little")
        header[at + 8:at + 16] = size.to_bytes(8, "little")
        header[at + 16:at + 24] = size.to_bytes(8, "little")
        body += bytes([0, 0, 0, alpha_of_level(level)]) * (edge * edge)
    return bytes(header) + bytes(body)


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class Folder:
    """A directory of images and the document that names them."""

    def __init__(self, side: int = 64, parts=("fern",)):
        self.files: dict[str, bytes] = {}
        self.document = {"schema": cs.SCHEMA, "pages": [self.page(part, side) for part in parts]}

    def image(self, name: str, data: bytes) -> dict:
        self.files[name] = data
        return {"path": name, "sha256": digest(data)}

    def page(self, part: str, side: int) -> dict:
        return {kind: self.image(f"{part}_{kind}.ktx2", ktx2(side)) for kind in cs.MAPS} | {"part": part}

    def text(self) -> str:
        return json.dumps(self.document, sort_keys=True)

    def read(self, path: str) -> bytes:
        try:
            return self.files[path]
        except KeyError:
            raise FileNotFoundError(path) from None

    def load(self, parts=PARTS):
        text = self.text()
        return cs.load_cover_surface(text, hashlib.sha256(text.encode()).hexdigest(), self.read, parts)


class CoverSurfaceTest(unittest.TestCase):
    def refused(self, folder: Folder, words: str, parts=PARTS):
        with self.assertRaises(cs.SurfaceError) as raised:
            folder.load(parts)
        self.assertIn(words, str(raised.exception))

    def test_a_minimal_page_is_valid_and_gets_defaults(self):
        result = Folder().load()
        self.assertEqual(result["side"], 64)
        page = result["pages"][0]
        self.assertEqual(page["part"], "fern")
        self.assertEqual(page["transmitted_light"], 0.0)
        self.assertEqual(page["alpha_cutoff"], 0.5)
        self.assertEqual(page["back_tint"], (1.0, 1.0, 1.0))
        self.assertEqual(page["thickness"], "none")
        self.assertTrue(page["double_sided"])

    def test_every_optional_field_is_read(self):
        folder = Folder(parts=("fern", "moss"))
        page = folder.document["pages"][0]
        page.update(transmitted_light=0.6, transmitted_tint=[0.9, 1, 0.4], back_tint=[0.8, 0.9, 0.8],
                    alpha_cutoff=0.4, thickness="orm_alpha", double_sided=False)
        result = folder.load()
        self.assertEqual([p["part"] for p in result["pages"]], ["fern", "moss"])
        first = result["pages"][0]
        self.assertEqual((first["transmitted_light"], first["alpha_cutoff"], first["thickness"],
                          first["double_sided"]), (0.6, 0.4, "orm_alpha", False))
        self.assertEqual(first["back_tint"], (0.8, 0.9, 0.8))

    def test_a_wrong_document_hash_is_refused(self):
        folder = Folder()
        with self.assertRaisesRegex(cs.SurfaceError, "sha256"):
            cs.load_cover_surface(folder.text(), "0" * 64, folder.read, PARTS)

    def test_schema_and_closed_fields(self):
        folder = Folder()
        folder.document["schema"] = "canopy_kit_surface.v1"
        self.refused(folder, "unsupported cover surface schema")
        folder = Folder()
        folder.document["extra"] = 1
        self.refused(folder, "unexpected surface fields")
        folder = Folder()
        folder.document["pages"][0]["emissive"] = {}
        self.refused(folder, "unexpected surface fields")
        folder = Folder()
        del folder.document["pages"][0]["normal"]
        self.refused(folder, "missing field normal")

    def test_page_count(self):
        folder = Folder()
        folder.document["pages"] = []
        self.refused(folder, "needs 1 to 16 pages")
        names = [f"p{i}" for i in range(cs.MAX_PAGES + 1)]
        folder = Folder(parts=names)
        self.refused(folder, "needs 1 to 16 pages", parts={n: "scatter" for n in names})
        sixteen = names[:cs.MAX_PAGES]
        self.assertEqual(len(Folder(parts=sixteen).load({n: "scatter" for n in sixteen})["pages"]), 16)

    def test_parts_must_be_scatter_parts_of_the_kit_and_unique(self):
        self.refused(Folder(parts=("ghost",)), "is not a scatter part of the kit")
        self.refused(Folder(parts=("rock_a",)), "is not a scatter part")
        self.refused(Folder(parts=("rug",)), "is not a scatter part")
        folder = Folder(parts=("fern", "fern"))
        self.refused(folder, "two cover surface page fern")

    def test_values_stay_in_range(self):
        for field, value, words in (("transmitted_light", 1.5, "transmitted_light out of range"),
                                    ("transmitted_light", -0.1, "transmitted_light out of range"),
                                    ("transmitted_light", "x", "must be a number"),
                                    ("transmitted_light", True, "must be a number"),
                                    ("transmitted_tint", [1, 1], "must have 3 numbers"),
                                    ("transmitted_tint", [1, 2, 1], "transmitted_tint out of range"),
                                    ("back_tint", [-1, 0, 0], "back_tint out of range"),
                                    ("alpha_cutoff", 0.0, "alpha_cutoff out of range"),
                                    ("alpha_cutoff", 1.0, "alpha_cutoff out of range"),
                                    ("thickness", "map", "thickness must be none or orm_alpha"),
                                    ("double_sided", 1, "double_sided must be a boolean")):
            folder = Folder()
            folder.document["pages"][0][field] = value
            self.refused(folder, words)

    def test_a_thickness_map_needs_light(self):
        folder = Folder()
        folder.document["pages"][0]["thickness"] = "orm_alpha"
        self.refused(folder, "has a thickness map but passes no light")
        folder.document["pages"][0]["transmitted_light"] = 0.3
        folder.load()

    def test_images_are_checked(self):
        folder = Folder()
        folder.files["fern_orm.ktx2"] = b"changed" * 20
        self.refused(folder, "orm does not match its sha256")
        folder = Folder()
        folder.document["pages"][0]["normal"]["path"] = "../normal.ktx2"
        self.refused(folder, "normal has an invalid path")
        folder = Folder()
        folder.document["pages"][0]["normal"]["path"] = "missing.ktx2"
        self.refused(folder, "normal is missing or oversized")
        folder = Folder()
        folder.document["pages"][0]["base_color"] = folder.image("c.ktx2", ktx2(64, magic=b"x" * 12))
        self.refused(folder, "base_color is not a KTX2 image")
        folder = Folder()
        folder.document["pages"][0]["base_color"] = folder.image("big.ktx2", b"\0" * ((8 << 20) + 1))
        self.refused(folder, "base_color is missing or oversized")

    def test_size_is_a_square_power_of_two_with_a_full_chain(self):
        for side in (2, 48, 2048):
            self.refused(Folder(side), f"{side}x{side}; it must be a square power of two from 4 to 1024")
        folder = Folder()
        folder.document["pages"][0]["orm"] = folder.image("o.ktx2", ktx2(64, 3))
        self.refused(folder, "orm has 3 of 7 mip levels")
        for side in (4, 1024):
            self.assertEqual(Folder(side).load()["side"], side)

    def test_pages_of_one_kit_share_a_side(self):
        folder = Folder(64, ("fern", "moss"))
        folder.document["pages"][1] = folder.page("moss", 128)
        self.refused(folder, "every page of a kit shares one side (64)")

    def test_a_cut_out_that_thins_in_the_smaller_mips_is_refused(self):
        # Full size is solid; every smaller mip is half transparent, below the 0.5 cut-off.
        folder = Folder()
        folder.document["pages"][0]["base_color"] = folder.image(
            "thin.ktx2", rgba8(64, lambda level: 255 if level == 0 else 100))
        self.refused(folder, "keeps its coverage")

    def test_a_cut_out_that_keeps_its_coverage_is_valid(self):
        folder = Folder()
        folder.document["pages"][0]["base_color"] = folder.image("keeps.ktx2", rgba8(64, lambda level: 255))
        self.assertEqual(folder.load()["side"], 64)

    def test_a_compressed_image_is_not_measured(self):
        # The synthetic images above carry no readable format, like a block-compressed file.
        self.assertIsNone(cs.coverage(ktx2(64), 64, 7, 0.5))

    def test_memory_limit(self):
        self.assertEqual(cs.memory_bytes(1, 1024), 3 * 1024 * 1024 * 4 // 3)
        self.assertEqual(cs.memory_bytes(16, 1024) // (1 << 20), 64)
        self.assertEqual(cs.memory_bytes(16, 1024, block_compressed=False) // (1 << 20), 256)
        self.assertLess(cs.memory_bytes(cs.MAX_PAGES, cs.MAX_SIDE, block_compressed=False), 512 << 20)

    def test_the_command_line_checks_a_kit_and_a_surface(self):
        manifest = {
            "schema": "luminumbra.asset_kit.v1", "kit_id": "cover_fixture", "material_version": 1,
            "acoustic_version": 1, "glbs": {"fern.glb": "0" * 64},
            "parts": [{"id": "fern", "kind": "scatter", "sound_id": "fern_rustle",
                       "lods": [{"level": 0, "glb": "fern.glb"}]}],
        }
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            folder = Folder(parts=("fern",))
            for name, data in folder.files.items():
                (root / name).write_bytes(data)
            text = folder.text()
            (root / "surface.json").write_text(text, encoding="utf-8")
            sha = hashlib.sha256(text.encode()).hexdigest()
            kit = root / "kit.json"
            kit.write_text(json.dumps(manifest), encoding="utf-8")
            for pin, code in ((sha, 0), ("0" * 64, 1)):
                run = subprocess.run([sys.executable, "-I", "-B", str(HERE / "asset_kit.py"), str(kit),
                                      "--cover-surface", str(root), pin], capture_output=True, text=True)
                self.assertEqual(run.returncode, code, run.stderr)
            plain = subprocess.run([sys.executable, "-I", "-B", str(HERE / "asset_kit.py"), str(kit)],
                                   capture_output=True, text=True)
            self.assertEqual((plain.returncode, plain.stdout.strip()), (0, "valid"), plain.stderr)


if __name__ == "__main__":
    unittest.main()
