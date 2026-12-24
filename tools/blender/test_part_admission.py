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
PARSE_REFUSAL = "Could not parse glTF file"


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


def texture(fixture, slot, pixels, *, coord=0, width=None, repeats=1):
    doc, binary = fixture
    width = width or len(pixels)

    def chunk(name, payload):
        return struct.pack(">I", len(payload)) + name + payload + struct.pack(">I", zlib.crc32(name + payload))

    rows = b"".join(b"\0" + b"".join(bytes(pixel) for pixel in pixels[i:i + width])
                    for i in range(0, len(pixels), width))
    header = struct.pack(">IIBBBBB", width, len(pixels) // width * repeats, 8, 6 if len(pixels[0]) == 4 else 2, 0, 0, 0)
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
           + chunk(b"IDAT", zlib.compress(rows * repeats)) + chunk(b"IEND", b""))
    binary += b"\0" * (-len(binary) % 4)
    doc["bufferViews"].append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(png)})
    doc.setdefault("images", []).append({"mimeType": "image/png", "bufferView": len(doc["bufferViews"]) - 1})
    doc.setdefault("textures", []).append({"source": len(doc["images"]) - 1})
    doc["materials"][0]["pbrMetallicRoughness"][slot] = {
        "index": len(doc["textures"]) - 1, "texCoord": coord}
    return doc, binary + png


class PartAdmission(unittest.TestCase):
    # cgltf refuses some malformed extension shapes while parsing, before the
    # kit rules run. Such cases name the parser refusal as native_rule.
    def check(self, fixture, rule=None, *, profile="kit", detail=None, native_rule=None):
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
                    self.assertIn(native_rule or rule, native.stderr)
            self.assertEqual(result.returncode, expected, report)
            if rule:
                self.assertIn(rule, {item["rule_id"] for item in report["findings"]})
                if detail:
                    self.assertIn(detail, report["findings"][0]["message"])
            return report

    def test_kit_wind_requires_a_complete_normalized_stream(self):
        doc, binary = part()
        index, binary = add_accessor(doc, binary, [0, 127, 255, 23] * 3, "VEC4", 5121, 3, "B")
        primitives = doc["meshes"][0]["primitives"]
        attrs = primitives[0]["attributes"]
        attrs["_WIND"] = index
        self.check((doc, binary), "attribute.wind_normalized", native_rule="attribute.wind")
        doc["accessors"][index]["normalized"] = True
        self.check((doc, binary))
        attrs["_GUST"] = index
        self.check((doc, binary), "attribute.custom")
        del attrs["_GUST"]
        primitives.append(dict(primitives[0], attributes=dict(attrs)))
        del primitives[1]["attributes"]["_WIND"]
        self.check((doc, binary), "attribute.wind_missing", native_rule="attribute.wind")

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

    def test_hdr_overlay(self):
        extension = "KHR_materials_emissive_strength"
        lamp = dict(surface(), emissiveFactor=[1, .5, 0])
        for kind in (None, "thin_translucent", "polished_metal", "subsurface"):
            for strength in (0, 1, 3, 8):
                with self.subTest(kind=kind, strength=strength):
                    base = surface(kind, roughness=.3, metallic=1) if kind == "polished_metal" else surface(kind)
                    base.update(emissiveFactor=[1, .5, 0], extensions={extension: {"emissiveStrength": strength}})
                    doc, binary = part(base)
                    doc["extensionsUsed"] = doc["extensionsRequired"] = [extension]
                    record, = self.check((doc, binary))["finishes"]["materials"]
                    self.assertEqual(record["emissiveStrength"], strength)
        self.check(part(dict(lamp, extensions={extension: {}}), morph=True), profile="morph")
        for payload in ({"emissiveStrength": -.01}, {"emissiveStrength": 8.01},
                        {"emissiveStrength": True}, {"other": 1}, None, [1]):
            with self.subTest(payload=payload):
                native = None if isinstance(payload, dict) else PARSE_REFUSAL
                self.check(part(dict(lamp, extensions={extension: payload})), "material.emissive_strength",
                           native_rule=native)
        self.check(part(dict(surface(), extensions={extension: {}})), "material.emission_without_emissive")
        self.check(part(dict(lamp, extensions={extension: {"emissiveStrength": 2}},
                             extras={"luminumbra_emission": {"intensity": 2}})), "material.emissive_strength")
        self.check(part(dict(lamp, extensions={extension: {}, "KHR_materials_transmission": {}})),
                   "extension.unsupported")

    def test_subsurface_limits(self):
        volume = "KHR_materials_volume"
        wax = surface("subsurface")
        valid = {"thicknessFactor": .01, "attenuationDistance": .02, "attenuationColor": [1, .45, .1]}
        for override in ({"thicknessFactor": .0009}, {"thicknessFactor": .101}, {"thicknessFactor": True},
                         {"attenuationDistance": 0}, {"attenuationDistance": 1.01},
                         {"attenuationColor": [1, 1]}, {"attenuationColor": [1, -.1, 1]},
                         {"attenuationColor": [1, 1.01, 1]}):
            with self.subTest(override=override):
                native = PARSE_REFUSAL if override == {"attenuationColor": [1, 1]} else None
                self.check(part(dict(wax, extensions={volume: {**valid, **override}})), "material.volume",
                           native_rule=native)
        # Supply a real image so that even a native importer which resolves
        # texture references before kit admission reaches the layer restriction.
        mapped = dict(surface("subsurface"), extensions={volume: {**valid, "thicknessTexture": {"index": 0}}})
        self.check(texture(part(mapped), "baseColorTexture", [(200, 200, 200)]), "material.volume")
        self.check(part(dict(wax, extensions={"KHR_materials_transmission": {}})), "extension.unsupported")
        for thickness, distance in ((.001, 1), (.1, .001)):
            values = {"thicknessFactor": thickness, "attenuationDistance": distance}
            record, = self.check(part(dict(wax, extensions={volume: values})))["finishes"]["materials"]
            self.assertEqual(record["attenuationColor"], [1, 1, 1])
        self.check(part(dict(surface("thin_translucent"), extensions={volume: valid}), wax), "material.volume")
        self.check(part(dict(wax, extensions={volume: valid}), morph=True), profile="morph")
        self.check(part(dict(wax, extensions={"KHR_materials_diffuse_transmission":
                                             {"diffuseTransmissionFactor": .81}})), "material.diffuse_transmission")
        preset, = self.check(part(wax))["finishes"]["materials"]
        self.assertEqual(preset["thicknessFactor"], .01)
        self.assertEqual(preset["attenuationColor"], [1, .4, .2])
        self.assertEqual(preset["diffuseTransmissionFactor"], .35)

    def test_prefab_emission_readback(self):
        sys.path.insert(0, str(HERE / "authoring/service"))
        from luminumbra_author.contracts import Refusal
        from luminumbra_author.prefab import PrefabPlan, encode_glb
        for kind, sidecar in ((None, True), (None, False), ("subsurface", False)):
            with self.subTest(kind=kind, sidecar=sidecar):
                lamp = dict(surface(kind), emissiveFactor=[1, .5, .25])
                extras = lamp.setdefault("extras", {})
                extras["luminumbra.material_id"] = "lamp"
                extras["luminumbra_grain"] = "stone"
                if sidecar:
                    extras["luminumbra_emission"] = {"intensity": 6}
                else:
                    lamp["extensions"] = {"KHR_materials_emissive_strength": {"emissiveStrength": 6}}
                doc, binary = texture(part(lamp), "emissiveTexture", [(0, 0, 0), (255, 128, 255)])
                lamp["emissiveTexture"] = lamp["pbrMetallicRoughness"].pop("emissiveTexture")
                doc["extensionsUsed"] = doc["extensionsRequired"] = list(lamp.get("extensions", {}))
                doc["nodes"][0]["extras"] = {"luminumbra.object_id": "test.node"}
                doc["meshes"][0]["extras"] = {"luminumbra.asset_id": "test.mesh"}
                doc["buffers"][0]["byteLength"] = len(binary)
                plan = PrefabPlan(encode_glb(doc, binary), "fixture")
                self.assertTrue(plan.kit_finishes)
                self.assertEqual(plan.materials["lamp"]["grain"], "stone")
                report = self.check((doc, binary))["finishes"]
                binding, = report["materials"]
                self.assertEqual(binding["emissiveStrength"], 6)
                self.assertEqual(binding["emissiveFactor"], [1, .5, .25])
                self.assertEqual(binding["emissiveTexture"], lamp["emissiveTexture"])
                if PROCESSOR:
                    with tempfile.TemporaryDirectory() as directory:
                        source = Path(directory) / "part.glb"
                        output = source.with_suffix(".finishes.json")
                        write_glb(source, doc, binary)
                        subprocess.run([PROCESSOR, source, output, "--kit"], check=True, capture_output=True)
                        self.assertEqual(json.loads(output.read_bytes()), report)
                plan.bind_finishes(report)
                compiled = plan.materials["lamp"]
                self.assertEqual(compiled["emissive_strength"], 6)
                self.assertEqual(compiled["emissive"], [1, .5, .25])
                self.assertEqual(compiled["textures"]["emissiveTexture"]["encoding"], "srgb")
                self.assertEqual("finish" in compiled, kind is not None)
                if kind:
                    self.assertNotIn("emissiveStrength", compiled["finish"])
                binding["emissiveStrength"] = 5
                with self.assertRaises(Refusal):
                    plan.bind_finishes(report)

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

    def test_finish_classes(self):
        for kind, roughness, metallic, layer, factors in (
            ("glossy_dielectric", .32, 0, "ior", {"ior": 1.45}),
            ("clearcoat", .5, .4, "clearcoat", {"clearcoatFactor": .5, "clearcoatRoughnessFactor": .3}),
            ("eye", .5, 0, "clearcoat", {"clearcoatFactor": 1, "clearcoatRoughnessFactor": .08}),
            ("pearlescent", .25, 0, "iridescence", {"iridescenceFactor": .75, "iridescenceIor": 1.5,
                                                  "iridescenceThicknessMaximum": 330}),
            ("sheen", .8, 0, "sheen", {"sheenColorFactor": [.6, .4, .3], "sheenRoughnessFactor": .65}),
            ("thin_translucent", .5, 0, "diffuse_transmission", {"diffuseTransmissionFactor": .45}),
            ("subsurface", .6, 0, "volume", {"thicknessFactor": .008, "attenuationDistance": .03,
                                             "attenuationColor": [1, .6, .3]}),
            ("polished_metal", .08, 1, None, {}),
            ("iridescent_metal", .2, 1, "iridescence", {"iridescenceFactor": .8, "iridescenceIor": 1.4,
                                                       "iridescenceThicknessMaximum": 420}),
            ("brushed_metal", .28, 1, "anisotropy", {"anisotropyStrength": .8, "anisotropyRotation": 1.2}),
        ):
            with self.subTest(kind=kind):
                material = surface(kind, roughness=roughness, metallic=metallic)
                if layer:
                    material["extensions"] = {"KHR_materials_" + layer: factors}
                doc, binary = part(material)
                doc["extensionsUsed"] = doc["extensionsRequired"] = list(material.get("extensions", {}))
                report = self.check((doc, binary))
                self.check(part(dict(material, name="glass_lens")), "material.class")
                self.check(part(dict(material, extensions={"KHR_materials_transmission": {}})),
                           "extension.unsupported")
                self.check(part(dict(material, pbrMetallicRoughness=dict(
                    material["pbrMetallicRoughness"], roughnessFactor=.01))), "material.roughness")
                if PROCESSOR:
                    with tempfile.TemporaryDirectory() as directory:
                        source = Path(directory) / "part.glb"
                        output = source.with_suffix(".finishes.json")
                        write_glb(source, doc, binary)
                        subprocess.run([PROCESSOR, source, output, "--kit"], check=True, capture_output=True)
                        bindings = json.loads(output.read_bytes())
                        self.assertEqual(bindings, report["finishes"])
                        record, = bindings["materials"]
                        self.assertEqual(record["class"], kind)
                        for key, value in factors.items():
                            self.assertEqual(record[key], value)

    def test_tideback_without_extensions(self):
        # Generator base roughness and texture extrema. The percentage of
        # zero-valued texels is unknown, so exercise a zero fifth percentile.
        chitin = surface("glossy_dielectric", roughness=.45)
        joint = surface("glossy_dielectric", roughness=.47)
        eye = surface("eye", roughness=.105, grey=.002)
        pearl = surface("pearlescent", roughness=.23)
        self.check(part(chitin, joint, eye, pearl))
        for kind, middle, high in (("eye", 27, 76), ("pearlescent", 59, 108)):
            with self.subTest(kind=kind):
                samples = [0, middle, middle, middle, high]
                self.check(texture(part(surface(kind, roughness=1)), "metallicRoughnessTexture",
                                   [(0, green, 0) for green in samples]))

    def test_prefab_finish_bindings(self):
        sys.path.insert(0, str(HERE / "authoring/service"))
        from luminumbra_author.contracts import Refusal
        from luminumbra_author.prefab import PrefabPlan, encode_glb

        coat = dict(surface("eye", roughness=.5), extensions={
            "KHR_materials_clearcoat": {"clearcoatFactor": .9, "clearcoatRoughnessFactor": .08}})
        doc, binary = part(surface(), coat, surface("pearlescent", roughness=.3))
        doc["extensionsRequired"] = doc["extensionsUsed"] = list(coat["extensions"])
        doc["nodes"][0]["extras"] = {"luminumbra.object_id": "test.node"}
        doc["meshes"][0]["extras"] = {"luminumbra.asset_id": "test.mesh"}
        for material, key in zip(doc["materials"], ("dry", "eye", "pearl")):
            material.setdefault("extras", {})["luminumbra.material_id"] = key
        data = encode_glb(doc, binary)
        plan = PrefabPlan(data, "fixture")
        self.assertTrue(plan.kit_finishes)
        with self.assertRaises(Refusal):
            plan.bind_finishes({"schema": "luminumbra.kit_finishes.v1", "materials": []})
        if PROCESSOR:
            with tempfile.TemporaryDirectory() as directory:
                source = Path(directory) / "part.glb"
                output = source.with_suffix(".finishes.json")
                source.write_bytes(data)
                subprocess.run([PROCESSOR, source, output, "--kit"], check=True, capture_output=True)
                records = json.loads(output.read_bytes())
            plan.bind_finishes(records)
            self.assertNotIn("finish", plan.materials["dry"])
            self.assertEqual(plan.materials["eye"]["finish"]["clearcoatRoughnessFactor"], .08)
            self.assertEqual(plan.materials["pearl"]["finish"]["iridescenceFactor"], .65)
            records["materials"].reverse()
            with self.assertRaises(Refusal):
                plan.bind_finishes(records)

    def test_finish_limits(self):
        doc, binary = part(surface("glossy_dielectric", roughness=.5))
        doc["extensionsRequired"] = ["KHR_materials_anisotropy"]
        self.check((doc, binary), "extension.unsupported")
        for kind, layer, factors in (
            ("clearcoat", "clearcoat", {"clearcoatFactor": 1.01, "clearcoatRoughnessFactor": .15}),
            ("eye", "clearcoat", {"clearcoatFactor": .69, "clearcoatRoughnessFactor": .12}),
            ("eye", "clearcoat", {"clearcoatFactor": 1, "clearcoatRoughnessFactor": .19}),
            ("sheen", "sheen", {"sheenColorFactor": [0, 0, 0], "sheenRoughnessFactor": .2}),
            ("sheen", "sheen", {"sheenColorFactor": [1, .4, .5], "sheenRoughnessFactor": -.01}),
            ("glossy_dielectric", "ior", {"ior": 2}),
            ("glossy_dielectric", "specular", {"specularFactor": False}),
            ("glossy_dielectric", "specular", {"specularColorFactor": [1, .8, 1]}),
            ("glossy_dielectric", "clearcoat", {}),
            ("thin_translucent", "diffuse_transmission", {"diffuseTransmissionFactor": .9}),
            ("pearlescent", "iridescence", {"iridescenceFactor": .7, "iridescenceThicknessMaximum": 950}),
            ("brushed_metal", "anisotropy", {"anisotropyStrength": 1.3}),
        ):
            with self.subTest(kind=kind, layer=layer, factors=factors):
                material = surface(kind, roughness=.5, metallic=int(kind == "brushed_metal"))
                material["extensions"] = {"KHR_materials_" + layer: factors}
                self.check(part(material), "material." + layer)
        self.check(part(surface("clearcoat", roughness=.5)), "material.clearcoat")
        self.check(part(surface("sheen")), "material.sheen")
        self.check(part(surface("polished_metal", roughness=.2, metallic=.9)), "material.metallic")
        self.check(part(surface("glossy_dielectric", roughness=.65)), "material.roughness")
        self.check(part(surface("glossy_dielectric", roughness=.5, grey=.002)), "material.luminance")
        self.check(part(surface("thin_translucent"), morph=True), profile="morph")
        self.check(part(surface("pearlescent", roughness=.3), surface("thin_translucent"), surface()))
        self.check(part(dict(surface(), extensions={"KHR_materials_ior": {"ior": 1.5}})),
                   "extension.unsupported")
        for green, blue, rule in ((55, 255, None), (147, 255, "material.roughness"), (55, 254, "material.metallic")):
            fixture = part(surface("polished_metal", roughness=.8, metallic=1))
            self.check(texture(fixture, "metallicRoughnessTexture", [(0, green, blue)]), rule)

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
