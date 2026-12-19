"""Exercise both admission binaries on the very same generated part bytes."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from fixtures.make_fixtures import make_document, write_glb
from test_validate_glb_kit import add_accessor, with_targets

DIELECTRIC = "matte_dielectric"
METAL = "painted_worn_metal"
CLASS_KEY = "luminumbra_material_class"
PROCESSOR = None


def surface(kind=None, *, roughness=0.7, metallic=0, grey=0.45):
    material = {"name": "part", "pbrMetallicRoughness": {
        "baseColorFactor": [grey, grey, grey, 1], "metallicFactor": metallic,
        "roughnessFactor": roughness}}
    if kind:
        material["extras"] = {CLASS_KEY: kind}
    return material


def part(*materials, morph=False):
    doc, binary = with_targets(1) if morph else make_document(skinned=False)
    if materials:
        doc["materials"] = list(materials)
        primitive = doc["meshes"][0]["primitives"][0]
        doc["meshes"][0]["primitives"] = [dict(primitive, material=i) for i in range(len(materials))]
    return doc, binary


def texture(fixture, slot, pixels, *, coord=0, width=None):
    doc, binary = fixture
    width = width or len(pixels)

    def chunk(name, payload):
        return struct.pack(">I", len(payload)) + name + payload + struct.pack(">I", zlib.crc32(name + payload))

    rows = b"".join(b"\0" + b"".join(bytes(pixel) for pixel in pixels[i:i + width])
                    for i in range(0, len(pixels), width))
    header = struct.pack(">IIBBBBB", width, len(pixels) // width, 8, 6 if len(pixels[0]) == 4 else 2, 0, 0, 0)
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
           + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
    binary += b"\0" * (-len(binary) % 4)
    doc["bufferViews"].append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(png)})
    doc.setdefault("images", []).append({"mimeType": "image/png", "bufferView": len(doc["bufferViews"]) - 1})
    doc.setdefault("textures", []).append({"source": len(doc["images"]) - 1})
    doc["materials"][0]["pbrMetallicRoughness"][slot] = {
        "index": len(doc["textures"]) - 1, "texCoord": coord}
    return doc, binary + png


class PartAdmission(unittest.TestCase):
    def check(self, fixture, rule=None, *, profile="kit", detail=None):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "part.glb"
            output = source.with_suffix(".lmorph" if profile == "morph" else ".lmesh")
            write_glb(source, *fixture)
            result = subprocess.run([sys.executable, "-B", str(HERE / "validate_glb.py"),
                                     "--profile", profile, str(source)], capture_output=True, text=True,
                                    encoding="utf-8")
            self.assertTrue(result.stdout, result.stderr)
            report = json.loads(result.stdout)
            expected = int(rule is not None)
            if PROCESSOR:
                command = [PROCESSOR, source, output]
                if profile != "ordinary":
                    command.append("--kit")
                native = subprocess.run(command, capture_output=True, text=True, encoding="utf-8")
                self.assertEqual((result.returncode, native.returncode), (expected, expected),
                                 (report["findings"], native.stderr))
                self.assertEqual(output.exists(), rule is None)
                if rule and profile != "ordinary":
                    self.assertIn(rule, native.stderr)
            self.assertEqual(result.returncode, expected, report)
            if rule:
                self.assertIn(rule, {item["rule_id"] for item in report["findings"]})
                if detail:
                    self.assertIn(detail, report["findings"][0]["message"])

    def test_static_animation(self):
        doc, binary = part()
        times, binary = add_accessor(doc, binary, [0, 1], "SCALAR", 5126, 2)
        values, binary = add_accessor(doc, binary, [0, 0, 0, 1, 0, 0], "VEC3", 5126, 2)
        doc["animations"] = [{"name": "move", "samplers": [{"input": times, "output": values}],
                              "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]}]
        self.check((doc, binary), "animation.static", profile="ordinary")

    def test_named_texcoord(self):
        doc, binary = texture(part(surface()), "baseColorTexture", [(200, 200, 200)], coord=1)
        self.check((doc, binary), "attribute.texcoord", profile="ordinary", detail="TEXCOORD_1")
        attributes = doc["meshes"][0]["primitives"][0]["attributes"]
        attributes["TEXCOORD_1"] = attributes.pop("TEXCOORD_0")
        self.check((doc, binary), profile="ordinary")
        del doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]
        self.check((doc, binary), "attribute.texcoord", profile="ordinary", detail="TEXCOORD_0")

    def test_matte_and_glossy(self):
        for kind, metallic, minimum in ((None, 0, .65), (DIELECTRIC, 0, .65), (METAL, 1, .45)):
            for delta in (0, -.001):
                with self.subTest(kind=kind, delta=delta):
                    self.check(part(surface(kind, metallic=metallic, roughness=minimum + delta)),
                               "material.roughness" if delta else None)
        self.check(part(surface(roughness=.1)), profile="ordinary")
        self.check(part(surface(), surface(roughness=.1)), "material.roughness")
        self.check(part(surface("unknown")), "material.class")
        self.check(part(surface("glass")), "material.class")
        self.check(part({"name": "white_metal_defaults"}), "material.metallic")
        self.check(part(surface(roughness=.1), morph=True), "material.roughness", profile="morph")
        self.check(part(surface(), morph=True), profile="morph")

    def test_glass_and_emission(self):
        glass = dict(surface("glass", roughness=0, metallic=1, grey=1), name="glass_window", alphaMode="BLEND")
        glass["pbrMetallicRoughness"]["baseColorFactor"][3] = .25
        self.check(part(glass))
        self.check(part(dict(glass, doubleSided=True)), "material.glass_double_sided")
        self.check(part(dict(glass, extras={})))  # Legacy glass name.
        self.check(part(dict(glass, extras={CLASS_KEY: METAL})), "material.class")
        self.check(part(dict(glass, alphaMode="MASK")), "material.glass_not_blend")
        for roughness, rule in ((.65, None), (.1, "material.roughness")):
            self.check(part(dict(surface(roughness=roughness), emissiveFactor=[1, 0, 0])), rule)
        self.check(part(dict(surface(), emissiveFactor=[2, 0, 0])), "material.emissive_factor")
        lamp = dict(surface(METAL, roughness=.45, metallic=1), emissiveFactor=[1, 0, 0])
        lamp["extras"]["luminumbra_emission"] = {"intensity": 8}
        self.check(part(lamp))
        lamp["extras"]["luminumbra_emission"]["intensity"] = 9
        self.check(part(lamp), "material.emission_sidecar")

    def test_class_limits(self):
        for material, rule in (
            (surface(metallic=.01), "material.metallic"),
            (surface(grey=.03), None), (surface(grey=.8), None),
            (surface(grey=.029), "material.luminance"), (surface(grey=.801), "material.luminance"),
            (surface(METAL, metallic=.5, grey=.1), None),
            (surface(METAL, metallic=.51, grey=.34), "material.luminance"),
            (surface(METAL, metallic=1, grey=.35), None),
            (surface(METAL, metallic=1.01), "material.metallic"),
        ):
            with self.subTest(material=material):
                self.check(part(material), rule)

    def test_extensions(self):
        for kind, extension, value, rule in (
            (DIELECTRIC, "clearcoat", {}, "material.clearcoat"),
            (METAL, "clearcoat", {}, "material.clearcoat"),
            (DIELECTRIC, "sheen", {}, "material.sheen"),
            (METAL, "sheen", {}, None),
            (METAL, "specular", {"specularFactor": 1}, None),
            (METAL, "transmission", {}, "extension.unsupported"),
            (DIELECTRIC, "specular", {"specularFactor": .5}, None),
            (DIELECTRIC, "specular", {"specularFactor": .51}, "material.specular"),
            (DIELECTRIC, "specular", {}, "material.specular"),
        ):
            with self.subTest(kind=kind, extension=extension, value=value):
                key = "KHR_materials_" + extension
                doc, binary = part(dict(surface(kind), extensions={key: value}))
                doc["extensionsUsed"] = [key]
                self.check((doc, binary), rule)

    def test_packed_percentiles(self):
        # A single row of 100 covered texels separates each percentile from the median.
        for kind, low, high in ((DIELECTRIC, 127, 166), (METAL, 76, 115)):
            for count, rule in ((4, None), (6, "material.roughness")):
                with self.subTest(kind=kind, count=count):
                    pixels = [(0, low, 0)] * count + [(0, high, 0)] * (100 - count)
                    self.check(texture(part(surface(kind, roughness=1)), "metallicRoughnessTexture", pixels), rule)
        for count, rule in ((1, None), (2, "material.metallic")):
            pixels = [(0, 255, 13)] * count + [(0, 255, 12)] * (100 - count)
            self.check(texture(part(surface()), "metallicRoughnessTexture", pixels), rule)
        self.check(texture(part(surface(roughness=.7)), "metallicRoughnessTexture", [(255, 220, 0)]),
                   "material.roughness")

    def test_used_texels(self):
        # Leave an unused, glossy atlas region outside the indexed UV triangle.
        doc, binary = texture(part(surface()), "metallicRoughnessTexture",
                              [(0, 255, 0), (0, 255, 0), (0, 0, 0), (0, 0, 0)], coord=1)
        self.check((doc, binary), "attribute.texcoord")
        attributes = doc["meshes"][0]["primitives"][0]["attributes"]
        attributes["TEXCOORD_1"], binary = add_accessor(doc, binary, [0, 0, .5, 0, 0, 1], "VEC2", 5126, 3)
        self.check((doc, binary))
        attributes["TEXCOORD_1"] = attributes["TEXCOORD_0"]
        self.check((doc, binary), "material.roughness")

    def test_interior_coverage_and_wrapping(self):
        # A glossy interior texel must count. The opposite corner is outside the triangle.
        for position, rule in ((5, "material.roughness"), (15, None)):
            pixels = [(0, 255, 0)] * 16
            pixels[position] = (0, 0, 0)
            self.check(texture(part(surface()), "metallicRoughnessTexture", pixels, width=4), rule)
        doc, binary = texture(part(surface()), "metallicRoughnessTexture", [(0, 255, 0), (0, 0, 0)])
        attrs = doc["meshes"][0]["primitives"][0]["attributes"]
        attrs["TEXCOORD_0"], binary = add_accessor(doc, binary, [1, 0, 1.5, 0, 1, 1], "VEC2", 5126, 3)
        self.check((doc, binary))  # REPEAT
        doc["textures"][0]["sampler"] = 0
        for mode in (33071, 33648):  # CLAMP_TO_EDGE, MIRRORED_REPEAT
            doc["samplers"] = [{"wrapS": mode}]
            self.check((doc, binary), "material.roughness")

    def test_repeated_draws_do_not_weight_percentiles(self):
        pixels = [(0, 255, 0)] * 99 + [(0, 0, 0)]
        doc, binary = texture(part(surface()), "metallicRoughnessTexture", pixels)
        rows = doc["meshes"][0]["primitives"]
        uv, binary = add_accessor(doc, binary, [.995, .5] * 3, "VEC2", 5126, 3)
        repeated = dict(rows[0], attributes=dict(rows[0]["attributes"], TEXCOORD_0=uv))
        rows.extend([repeated] * 10)
        self.check((doc, binary))

    def test_mixed_texture_grids(self):
        for start, rule in ((.5, None), (0, "material.luminance")):
            fixture = texture(part(surface(METAL, metallic=1)), "baseColorTexture",
                              [(0, 0, 0)] * 2 + [(255, 255, 255)] * 2, coord=1)
            doc, binary = texture(fixture, "metallicRoughnessTexture", [(0, 255, 255), (0, 255, 0)])
            attrs = doc["meshes"][0]["primitives"][0]["attributes"]
            attrs["TEXCOORD_1"], binary = add_accessor(
                doc, binary, [start, 0, start + .5, 0, start, 1], "VEC2", 5126, 3)
            self.check((doc, binary), rule)

    def test_linear_colour_and_metal_mask(self):
        # 64 sRGB becomes ~0.051 linear before multiplying by .45.
        self.check(texture(part(surface()), "baseColorTexture", [(64, 64, 64)]), "material.luminance")
        for mask, rule in (([0, 255], None), ([255, 0], "material.luminance")):
            fixture = texture(part(surface(METAL, metallic=1)), "baseColorTexture",
                              [(0, 0, 0), (255, 255, 255)])
            self.check(texture(fixture, "metallicRoughnessTexture", [(0, 255, b) for b in mask]), rule)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--processor", type=Path, required=True)
    options, remaining = parser.parse_known_args()
    PROCESSOR = options.processor
    unittest.main(argv=[sys.argv[0], *remaining])
