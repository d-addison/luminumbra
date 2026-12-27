"""Reject false evidence even when the submitted digest matches the file."""

import json
import struct
import sys
import tempfile
import unittest
import wave
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.golden_path import context, loop
from tools.golden_path.addons import delivery
from tools.golden_path.common import HERE, digest, local, note, read, save, sha
from tools.golden_path.evidence import artifact, identity, parts
from tools.golden_path.media import png_parts
from tools.golden_path.addons.game import validate_glb_asset
from tools.golden_path.path import load


def sample(pixels, width=1, height=1):
    def chunk(tag, body):
        return (struct.pack(">I", len(body)) + tag + body +
                struct.pack(">I", zlib.crc32(tag + body)))

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))


def png_image(seed=1, width=16, height=16):
    color = (seed % 251, (seed * 7) % 251, (seed * 13) % 251)
    row = bytes([0]) + bytes(color) * (width - 1) + bytes(((color[0] + 1) % 251,)) + bytes(color[1:])
    return sample(row * height, width=width, height=height)


def glb_mesh(seed=1):
    """Minimal valid static GLB v2 accepted by both core media.glb and validate_glb.py."""
    scale = 1.0 + (seed % 100) * 0.01
    positions = struct.pack("<9f", 0.0, 0.0, 0.0, scale, 0.0, 0.0, 0.0, 1.0, 0.0)
    normals = struct.pack("<9f", 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0)
    uvs = struct.pack("<6f", 0.0, 0.0, 1.0, 0.0, 0.0, 1.0)
    indices = struct.pack("<3H", 0, 1, 2) + b"\x00\x00"
    binary = positions + normals + uvs + indices
    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "mesh", "mesh": 0}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2},
                                    "indices": 3}]}],
        "buffers": [{"byteLength": len(binary)}],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": len(positions)},
            {"buffer": 0, "byteOffset": len(positions), "byteLength": len(normals)},
            {"buffer": 0, "byteOffset": len(positions) + len(normals), "byteLength": len(uvs)},
            {"buffer": 0, "byteOffset": len(positions) + len(normals) + len(uvs), "byteLength": 6},
        ],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
             "min": [0.0, 0.0, 0.0], "max": [scale, 1.0, 0.0]},
            {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
            {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
            {"bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR"},
        ],
    }
    raw_json = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    raw_json += b" " * ((4 - len(raw_json) % 4) % 4)
    total = 12 + 8 + len(raw_json) + 8 + len(binary)
    return (struct.pack("<4sII", b"glTF", 2, total)
            + struct.pack("<II", len(raw_json), 0x4E4F534A) + raw_json
            + struct.pack("<II", len(binary), 0x004E4942) + binary)


class EvidenceTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def test_png_requires_complete_scanlines_valid_filter_and_minimum_size(self):
        file = self.root / "view.png"
        tiny = sample(b"\x00abc")
        for data in (sample(b"\x00abc", 2), sample(b"\x05abc"), tiny[:-1], tiny,
                     png_image(1, 15, 16)):
            with self.subTest(size=len(data)), self.assertRaises(ValueError):
                file.write_bytes(data)
                artifact(self.root, "view", file.name, "image/png")
        file.write_bytes(png_image(1, 16, 16))
        self.assertEqual(artifact(self.root, "view", file.name, "image/png",
                                  measurement=256)["path"], file.name)
        with self.assertRaisesRegex(ValueError, "wrong measurement"):
            artifact(self.root, "view", file.name, "image/png", measurement=255)

    def test_a_picture_is_the_same_picture_whatever_its_file_bytes(self):
        width = height = 16
        color = (7, 49, 91)
        rows = [bytes(color) * (width - 1) + bytes((color[0] + 1,) + color[1:])] * height

        def encode(rows, kind=0, text=False, pieces=1, level=6):
            def chunk(tag, body):
                return (struct.pack(">I", len(body)) + tag + body
                        + struct.pack(">I", zlib.crc32(tag + body)))

            lines, above = [], bytes(len(rows[0]))
            for row in rows:
                step = {0: lambda i: 0, 1: lambda i: row[i - 3] if i >= 3 else 0,
                        2: lambda i: above[i]}[kind]
                lines.append(bytes([kind]) + bytes((row[i] - step(i)) & 255
                                                   for i in range(len(row))))
                above = row
            packed = zlib.compress(b"".join(lines), level)
            cut = max(1, len(packed) // pieces)
            idat = b"".join(chunk(b"IDAT", packed[i:i + cut]) for i in range(0, len(packed), cut))
            header = struct.pack(">IIBBBBB", width, len(rows), 8, 2, 0, 0, 0)
            return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                    + (chunk(b"tEXt", b"note\0same picture") if text else b"")
                    + idat + chunk(b"IEND", b""))

        original = encode(rows)
        self.assertEqual(original, png_image(7))
        key = png_parts(original)[1]
        for name, data in dict(
                text=encode(rows, text=True), sub=encode(rows, kind=1), up=encode(rows, kind=2),
                chunked=encode(rows, pieces=5, level=0), packed=encode(rows, level=9)).items():
            with self.subTest(name):
                self.assertNotEqual(data, original)
                self.assertEqual(png_parts(data), (width * height, key))
        # Another picture is another picture, down to one pixel.
        touched = [bytes((rows[0][0] ^ 1,)) + rows[0][1:]] + rows[1:]
        self.assertNotEqual(png_parts(encode(touched, kind=1))[1], key)
        self.assertNotEqual(png_parts(png_image(8))[1], key)
        # Evidence is compared by that key, so a re-encoded picture is the same evidence.
        first, second = self.root / "a.png", self.root / "b.png"
        first.write_bytes(original)
        second.write_bytes(encode(rows, kind=1, text=True))
        ref = artifact(self.root, "view", first.name, "image/png")
        other = artifact(self.root, "view", second.name, "image/png")
        self.assertNotEqual(ref["sha256"], other["sha256"])
        self.assertEqual(identity(self.root, ref), identity(self.root, other))
        third = self.root / "c.png"
        third.write_bytes(png_image(8))
        self.assertNotEqual(identity(self.root, ref),
                            identity(self.root, artifact(self.root, "view", third.name, "image/png")))

    def test_flat_image_is_rejected_whatever_the_row_filter(self):
        file = self.root / "view.png"
        pixel = bytes((9, 8, 7))

        def encode(*rows):
            return sample(b"".join(bytes([kind]) + row for kind, row in rows),
                          width=16, height=len(rows))

        flat = pixel * 16

        def filtered(kind):
            """Every row of the flat image, written with filter `kind`."""
            rows, above = [], bytes(48)
            for _ in range(16):
                out = bytearray()
                for x, value in enumerate(flat):
                    left = flat[x - 3] if x >= 3 else 0
                    up = above[x]
                    corner = above[x - 3] if x >= 3 else 0
                    guess = left + up - corner
                    near = min((abs(guess - left), 0, left), (abs(guess - up), 1, up),
                               (abs(guess - corner), 2, corner))[2]
                    out.append((value - {0: 0, 1: left, 2: up, 3: (left + up) // 2,
                                         4: near}[kind]) & 255)
                rows.append((kind, bytes(out)))
                above = flat
            return encode(*rows)

        # The same wash written with every row filter is still flat.
        for name, kind in dict(none=0, sub=1, up=2, average=3, paeth=4).items():
            with self.subTest(name):
                file.write_bytes(filtered(kind))
                with self.assertRaisesRegex(ValueError, "no variation in image"):
                    artifact(self.root, "view", file.name, "image/png")
        up = bytes(48)
        # A single different pixel in the last row is enough, and rows may differ.
        lone = flat[:-3] + bytes((9, 8, 99))
        for name, data in {"last pixel": encode((0, flat), *[(2, up)] * 14, (0, lone)),
                           "second row": encode((0, flat), (0, lone), *[(2, up)] * 14)}.items():
            with self.subTest(name):
                file.write_bytes(data)
                self.assertEqual(artifact(self.root, "view", file.name, "image/png")["role"], "view")

    def test_wav_header_with_no_sample_rate_is_rejected(self):
        file = self.root / "view.wav"
        with wave.open(str(file), mode="wb") as stream:
            stream.setparams((1, 2, 44100, 0, "NONE", ""))
            stream.writeframes(b"\x01\x00\x02\x00" * 2)
        data = bytearray(file.read_bytes())
        data[24:32] = bytes(8)
        file.write_bytes(bytes(data))
        with self.assertRaisesRegex(ValueError, "10 ms"):
            artifact(self.root, "view", file.name, "audio/wav")

    def test_constant_multibyte_frames_and_short_wav_are_rejected(self):
        file = self.root / "view.wav"

        def write(data):
            with wave.open(str(file), mode="wb") as stream:
                stream.setparams((2, 2, 44100, 0, "NONE", ""))
                stream.writeframes(data)

        write(b"\x00\x01\x02\x03" * 500)
        with self.assertRaisesRegex(ValueError, "no variation"):
            artifact(self.root, "view", file.name, "audio/wav")
        write(b"\x01\x00\x02\x00\x03\x00\x04\x00" * 10)
        with self.assertRaisesRegex(ValueError, "10 ms"):
            artifact(self.root, "view", file.name, "audio/wav")
        write(b"\x01\x00\x02\x00\x03\x00\x04\x00" * 250)
        self.assertEqual(artifact(self.root, "view", file.name, "audio/wav",
                                  measurement=500)["path"], file.name)

    def test_glb_requires_valid_container_and_game_validator_profile(self):
        file = self.root / "part.glb"
        for bad in (b"not a glb at all", b"glTF" + b"\x00" * 20):
            with self.subTest(bad=bad[:8]), self.assertRaises(ValueError):
                file.write_bytes(bad)
                artifact(self.root, "component", file.name, "model/gltf-binary")
        # Container-valid GLB with empty meshes passes core media.glb but fails game profile.
        empty_json = b'{"asset":{"version":"2.0"}} '
        container_only = (struct.pack("<4sII", b"glTF", 2, 20 + len(empty_json))
                          + struct.pack("<II", len(empty_json), 0x4E4F534A) + empty_json)
        file.write_bytes(container_only)
        self.assertEqual(artifact(self.root, "component", file.name, "model/gltf-binary")["path"],
                         file.name)
        with self.assertRaisesRegex(ValueError, "invalid GLB"):
            artifact(self.root, "component", file.name, "model/gltf-binary",
                     checker=validate_glb_asset)
        file.write_bytes(glb_mesh(1))
        self.assertEqual(artifact(self.root, "component", file.name, "model/gltf-binary",
                                  checker=validate_glb_asset)["path"], file.name)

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

    def test_part_scope_cannot_swallow_owner_acceptance(self):
        save(self.root / "base.json", read(HERE / "paths/base.json"))
        source = read(HERE / "paths/plant.json")
        for key in ("gather", "assemble", "accept"):
            with self.subTest(step=key), self.assertRaisesRegex(ValueError, "scope"):
                save(self.root / "plant.json", dict(source, steps=[dict(id=key, scope="part")]))
                load("plant", self.root)
        # Defensive expansion guard rejects any trailing part-scoped step even if constructed directly.
        bad_path = {"steps": [{"id": "gather"}, {"id": "accept", "scope": "part"}]}
        with self.assertRaisesRegex(ValueError, "trailing"):
            list(loop.expand(bad_path, ["a"]))

    def test_context_rejects_unsupported_sources_and_unperformed_search(self):
        empty = digest([])
        base = [
            dict(item="ivy", source="search", decision="keep", reason="None.", path=None, sha256=empty),
            dict(item="ivy", source="search", decision="reuse", reason="None.", path=None, sha256=empty),
            dict(item="ivy", source="search", decision="change", reason="None.", path=None, sha256=empty),
            dict(item="ivy", source="path", decision="missing", reason="Due.", path=None, sha256=empty),
        ]
        context.validate(base, "ivy", sources=(("data", "keep"),), settings="search")
        with self.assertRaisesRegex(ValueError, "unperformed search"):
            context.validate(base, "ivy", sources=(("data", "keep"),), settings="reviewed")
        bad_source = [dict(base[0], source="invented"), *base[1:]]
        with self.assertRaisesRegex(ValueError, "unsupported context source"):
            context.validate(bad_source, "ivy", sources=(("data", "keep"),), settings="search")
        bad_reviewed = [dict(base[0], source="reviewed"), *base[1:]]
        with self.assertRaisesRegex(ValueError, "only missing"):
            context.validate(bad_reviewed, "ivy", sources=(("data", "keep"),), settings="reviewed+search")

    def test_delivery_resolves_ltex_and_kit_dependencies(self):
        (self.root / "data/textures").mkdir(parents=True)
        (self.root / "data/textures/coat.ltex").write_bytes(b"LTEX\x01\x02")
        (self.root / "data/models").mkdir(parents=True)
        (self.root / "data/models/beast.lmesh").write_bytes(b"LMESH\x01")
        save(self.root / "data/presentation.json", {
            "models": {"beast": {"mesh": "data/models/beast.lmesh",
                                 "albedo": "data/textures/coat.ltex"}},
            "species": {"beast": {"model": "beast"}},
        })
        mesh_path = self.root / "beast.glb"
        mesh_path.write_bytes(glb_mesh(2))
        assembly = artifact(self.root, "assembly", "beast.glb", "model/gltf-binary")
        refs = delivery.dependencies(self.root, "beast", "data/presentation.json", assembly)
        self.assertEqual([r["path"] for r in refs],
                         ["data/models/beast.lmesh", "data/textures/coat.ltex"])
        # Kit pin mismatch rejects an unreviewed assembly.
        manifest_path = self.root / "parts-library/manifests/kit-v1.json"
        save(manifest_path, {
            "glbs": {"near.glb": "f" * 64},
            "parts": [{"id": "cup", "lods": [{"level": 0, "glb": "near.glb"}]}],
        })
        save(self.root / "parts-library/pins.json", {
            "kit-v1": {"members": {
                "manifest.json": {"sha256": sha(manifest_path),
                                  "size": manifest_path.stat().st_size},
                "near.glb": {"sha256": "f" * 64},
            }}
        })
        save(self.root / "data/items.json",
             {"items": [{"id": "cup", "render": {"model_id": "kit-v1:cup", "material_id": 0}}]})
        with self.assertRaisesRegex(ValueError, "kit differs from reviewed assembly"):
            delivery.dependencies(self.root, "cup", "data/items.json", assembly)

    def kit_fixture(self, assembly):
        manifest = self.root / "parts-library/manifests/kit-v1.json"
        sounds = self.root / "parts-library/manifests/kit-v1.sound.json"
        save(manifest, {"glbs": {"near.glb": assembly["sha256"]},
                        "parts": [{"id": "cup", "lods": [{"level": 0, "glb": "near.glb"}]}]})
        save(sounds, {"bindings": [{"sound_id": "sound_cup", "event": "tap"}]})
        save(self.root / "parts-library/pins.json", {"kit-v1": {
            "part_sound": {"sha256": sha(sounds), "size": sounds.stat().st_size},
            "members": {"manifest.json": {"sha256": sha(manifest), "size": manifest.stat().st_size},
                        "near.glb": {"sha256": assembly["sha256"]}}}})
        return manifest, sounds

    def test_delivery_pins_the_kit_a_model_id_or_a_scatter_profile_names(self):
        (self.root / "cup.glb").write_bytes(glb_mesh(3))
        assembly = artifact(self.root, "assembly", "cup.glb", "model/gltf-binary")
        manifest, sounds = self.kit_fixture(assembly)
        kit_paths = ["parts-library/manifests/kit-v1.json", "parts-library/pins.json"]
        save(self.root / "data/items.json",
             {"items": [{"id": "cup", "render": {"model_id": "kit-v1:cup"}}]})
        refs = delivery.dependencies(self.root, "cup", "data/items.json", assembly)
        self.assertEqual([r["path"] for r in refs], kit_paths)
        # A profile names its kit part and sound without any path.
        save(self.root / "data/scatter.json", {"cover": {"profiles": {
            "cup": {"part": "cup", "sound_id": "sound_cup", "weight": 1}}}})
        refs = delivery.dependencies(self.root, "cup", "data/scatter.json", assembly)
        self.assertEqual([r["path"] for r in refs],
                         ["parts-library/manifests/kit-v1.json",
                          "parts-library/manifests/kit-v1.sound.json", "parts-library/pins.json"])
        # Changing the kit's sound table changes the pin, and the wrong mesh is not the kit part.
        sounds.write_bytes(sounds.read_bytes() + b" ")
        with self.assertRaisesRegex(ValueError, "wrong kit sound pin"):
            delivery.dependencies(self.root, "cup", "data/scatter.json", assembly)
        self.kit_fixture(assembly)
        (self.root / "other.glb").write_bytes(glb_mesh(4))
        other = artifact(self.root, "assembly", "other.glb", "model/gltf-binary")
        with self.assertRaisesRegex(ValueError, "kit differs from reviewed assembly"):
            delivery.dependencies(self.root, "cup", "data/scatter.json", other)

    def test_delivery_resolves_sound_clips_in_any_case_and_byte_order_marks(self):
        (self.root / "game-assets").mkdir()
        for name in ("a.mp3", "b.FLAC"):
            (self.root / "game-assets" / name).write_bytes(b"clip " + name.encode())
        data = json.dumps({"events": {"tap": {"layers": [
            {"clips": ["game-assets/a.mp3", "game-assets/b.FLAC"]}]}}}).encode()
        (self.root / "data").mkdir()
        (self.root / "data/sound_events.json").write_bytes(b"\xef\xbb\xbf" + data)
        (self.root / "tap.wav").write_bytes(b"x")
        refs = delivery.dependencies(self.root, "tap", "data/sound_events.json",
                                     dict(sha256="0" * 64, media_type="audio/wav"))
        self.assertEqual([r["path"] for r in refs], ["game-assets/a.mp3", "game-assets/b.FLAC"])


if __name__ == "__main__":
    unittest.main()
