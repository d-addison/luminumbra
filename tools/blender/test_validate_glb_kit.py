#!/usr/bin/env python3
"""Kit and morph profile tests for the standalone luminumbra GLB validator.

Every refusal is paired with the accepted form, so a rule that stops firing and a rule that
fires too widely both turn a test red.
"""

from __future__ import annotations

import copy
import json
import re
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest import mock


HERE = Path(__file__).resolve().parent
VALIDATOR = HERE / "validate_glb.py"
FIXTURES = runpy.run_path(str(HERE / "fixtures" / "make_fixtures.py"))
sys.path.insert(0, str(HERE))
import kit_finish  # noqa: E402

VALIDATE = runpy.run_path(str(VALIDATOR))
Validator = VALIDATE["Validator"]


def base_document() -> tuple[dict[str, Any], bytes]:
    return FIXTURES["make_document"](skinned=False)


# Keep glass and emission tests focused on their own rules. Omitted glTF PBR
# factors default to white metal, outside the kit's dielectric band.
MATTE = {"metallicFactor": 0, "baseColorFactor": [0.4, 0.4, 0.4, 1]}


def with_material(material: dict[str, Any], **extra: Any) -> tuple[dict[str, Any], bytes]:
    document, binary = base_document()
    document["materials"] = [{"pbrMetallicRoughness": MATTE, **material}]
    document["meshes"][0]["primitives"][0]["material"] = 0
    document.update(extra)
    return document, binary


def add_accessor(document: dict[str, Any], binary: bytes, values: list[float], kind: str,
                 component: int, count: int, fmt: str = "f") -> tuple[int, bytes]:
    binary = bytes(binary) + b"\0" * ((-len(binary)) % 4)
    packed = struct.pack(f"<{len(values)}{fmt}", *values)
    document["bufferViews"].append(
        {"buffer": 0, "byteOffset": len(binary), "byteLength": len(packed)})
    document["accessors"].append({
        "bufferView": len(document["bufferViews"]) - 1,
        "componentType": component, "count": count, "type": kind})
    return len(document["accessors"]) - 1, binary + packed


def with_targets(count: int, attributes: tuple[str, ...] = ("POSITION", "NORMAL")
                 ) -> tuple[dict[str, Any], bytes]:
    document, binary = base_document()
    targets = []
    for index in range(min(count, 4)):
        target = {}
        for name in attributes:
            accessor, binary = add_accessor(
                document, binary, [0.01 * (index + 1)] * 9, "VEC3", 5126, 3)
            target[name] = accessor
        targets.append(target)
    while len(targets) < count:
        targets.append(copy.deepcopy(targets[len(targets) % 4]))
    document["meshes"][0]["primitives"][0]["targets"] = targets
    return document, binary


def rules(document: dict[str, Any], binary: bytes, profile: str) -> set[str]:
    validator = Validator(Path("fixture.glb"), document, binary, profile)
    validator.validate()
    return {finding["rule_id"] for finding in validator.findings}


GLASS = {
    "name": "glass_bottle",
    "alphaMode": "BLEND",
    "pbrMetallicRoughness": {"baseColorFactor": [0.8, 0.9, 1.0, 0.3]},
}


class WindTests(unittest.TestCase):
    def test_wind_accessor(self):
        for shape, component, fmt, normalized, count, error in (
            ("VEC4", 5121, "B", True, 3, None),
            ("VEC3", 5121, "B", True, 3, "accessor.format"),
            ("VEC4", 5123, "H", True, 3, "accessor.format"),
            ("VEC4", 5121, "B", False, 3, "attribute.wind_normalized"),
            ("VEC4", 5121, "B", True, 2, "attribute.count"),
        ):
            with self.subTest(shape=shape, component=component, normalized=normalized, count=count):
                doc, data = base_document()
                index, data = add_accessor(doc, data, [0, 73, 255, 128] * count,
                                           shape, component, count, fmt)
                doc["accessors"][index]["normalized"] = normalized
                doc["buffers"][0]["byteLength"] = len(data)
                doc["meshes"][0]["primitives"][0]["attributes"]["_WIND"] = index
                self.assertEqual(rules(doc, data, "kit"), {error} if error else set())

    def test_unknown_custom_attribute_is_refused_only_in_kit(self):
        doc, data = base_document()
        attrs = doc["meshes"][0]["primitives"][0]["attributes"]
        attrs["_GUST"] = attrs["POSITION"]
        self.assertEqual(rules(doc, data, "ordinary"), set())
        self.assertEqual(rules(doc, data, "kit"), {"attribute.custom"})


class GlassTests(unittest.TestCase):
    def check(self, material: dict[str, Any], expected: set[str], profile: str = "kit") -> None:
        self.assertEqual(rules(*with_material(material), profile), expected, material)

    def test_blended_glass_is_admitted(self) -> None:
        self.check(GLASS, set())
        self.check({**GLASS, "name": "glass"}, set())
        self.check({**GLASS, "doubleSided": False}, set())

    def test_glass_with_a_coverage_texture_may_use_a_unit_alpha_factor(self) -> None:
        document, binary = with_material({
            **GLASS, "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1],
                                              "baseColorTexture": {"index": 0}}},
            textures=[{}])
        self.assertEqual(rules(document, binary, "kit"), set())

    def test_blend_is_refused_for_anything_that_is_not_glass(self) -> None:
        self.check({"name": "banner", "alphaMode": "BLEND"}, {"material.blend_not_glass"})
        self.check({"name": "Glass_Bottle", "alphaMode": "BLEND"},
                   {"material.blend_not_glass"})
        self.check({"name": "stained_glass", "alphaMode": "BLEND"}, {"material.blend_not_glass"})

    def test_glass_must_really_blend(self) -> None:
        self.check({**GLASS, "alphaMode": "OPAQUE"}, {"material.glass_not_blend"})
        self.check({**GLASS, "alphaMode": "MASK"}, {"material.glass_not_blend"})
        material = dict(GLASS)
        del material["alphaMode"]
        self.check(material, {"material.glass_not_blend"})

    def test_glass_is_single_sided(self) -> None:
        self.check({**GLASS, "doubleSided": True}, {"material.glass_double_sided"})

    def test_glass_needs_real_translucency(self) -> None:
        for factor in ([1, 1, 1, 1], [1, 1, 1, 0], [1, 1, 1, -0.5], [1, 1, 1]):
            with self.subTest(factor=factor):
                self.check({**GLASS, "pbrMetallicRoughness": {"baseColorFactor": factor}},
                           {"material.glass_alpha"})
        self.check({**GLASS, "pbrMetallicRoughness": {}}, {"material.glass_alpha"})

    def test_unknown_alpha_mode_is_refused(self) -> None:
        self.check({"name": "x", "alphaMode": "TRANSLUCENT"}, {"material.alpha_mode"})

    def test_refractive_kit_glass_and_bounds(self) -> None:
        glass = {**GLASS, "extras": {"luminumbra_material_class": "glass"},
                 "pbrMetallicRoughness": {"metallicFactor": 0, "roughnessFactor": .25},
                 "extensions": {
                     "KHR_materials_transmission": {"transmissionFactor": .95},
                     "KHR_materials_volume": {"thicknessFactor": .4, "thicknessTexture": {"index": 0},
                                              "attenuationColor": [0, .6, 1], "attenuationDistance": 1},
                     "KHR_materials_ior": {"ior": 1.5}}}
        document, binary = with_material(glass, textures=[{}], extensionsUsed=list(glass["extensions"]),
                                         extensionsRequired=["KHR_materials_volume"])
        self.assertEqual(rules(document, binary, "kit"), set())
        self.assertIn("extension.unsupported", rules(document, binary, "ordinary"))
        for extension, field, values in (
            ("ior", "ior", [0, .99, 2.501, True, "1.5"]),
            ("volume", "thicknessFactor", [-.01, 2.01, False]),
            ("volume", "thicknessTexture", [{"index": 1}, {"index": False}, {"index": 0, "texCoord": 2}]),
            ("volume", "attenuationColor", [[1, 2, 1], [1, -.2, 1], [1, 1], [1, True, 1]]),
            ("volume", "attenuationDistance", [0, .0001, 1001, float("nan")]),
            ("transmission", "transmissionFactor", [0, 1.1, True]),
        ):
            for value in values:
                with self.subTest(field=field, value=value):
                    bad = copy.deepcopy(document)
                    bad["materials"][0]["extensions"]["KHR_materials_" + extension][field] = value
                    self.assertIn("material.glass_volume", rules(bad, binary, "kit"))
        for target, name in (("nodes", "KHR_materials_ior"), ("materials", "KHR_materials_dispersion")):
            bad = copy.deepcopy(document)
            bad[target][0].setdefault("extensions", {})[name] = {}
            self.assertIn("extension.unsupported", rules(bad, binary, "kit"))
        document["materials"][0]["name"] = "metal"
        self.assertIn("extension.unsupported", rules(document, binary, "kit"))

    def test_glass_finish_variants_are_admissible(self) -> None:
        data = json.loads((HERE / "kit_finish.glass.json").read_text(encoding="utf-8"))
        self.assertEqual(set(data["variants"]), {"clear", "tinted", "smoked", "frosted", "stained"})
        for name, variant in data["variants"].items():
            with self.subTest(variant=name):
                pbr = {"metallicFactor": 0, "roughnessFactor": variant.pop("roughnessFactor")}
                if "baseColorTexture" in variant:
                    pbr["baseColorTexture"] = variant.pop("baseColorTexture")
                extensions = {"KHR_materials_transmission": {"transmissionFactor": 1},
                              "KHR_materials_volume": {"thicknessFactor": .1, **variant}}
                material = {**GLASS, "pbrMetallicRoughness": pbr, "extensions": extensions,
                            "extras": {"luminumbra_material_class": data["class"]}}
                self.assertEqual(rules(*with_material(material, textures=[{}]), "kit"), set())

    def test_missing_glass_uv_has_one_specific_finding(self) -> None:
        for slot, extension in (("thicknessTexture", "volume"),
                                ("transmissionTexture", "transmission")):
            with self.subTest(slot=slot):
                extensions = {"KHR_materials_transmission": {"transmissionFactor": .95}}
                extensions.setdefault("KHR_materials_" + extension, {})[slot] = {
                    "index": 0, "texCoord": 1}
                document, binary = with_material({
                    **GLASS, "pbrMetallicRoughness": {"metallicFactor": 0},
                    "extensions": extensions}, textures=[{}], extensionsUsed=list(extensions))
                attributes = document["meshes"][0]["primitives"][0]["attributes"]
                attributes["TEXCOORD_1"] = attributes["TEXCOORD_0"]
                self.assertEqual(rules(document, binary, "kit"), set())
                del attributes["TEXCOORD_1"]
                validator = Validator(Path("glass.glb"), document, binary, "kit")
                validator.validate()
                self.assertEqual([f["rule_id"] for f in validator.findings],
                                 ["material.glass_volume"])
                self.assertIn("TEXCOORD_1", validator.findings[0]["message"])

        # An opaque base colour still requires its selected UV set.
        document, binary = with_material({})
        del document["meshes"][0]["primitives"][0]["attributes"]["TEXCOORD_0"]
        self.assertEqual(rules(document, binary, "kit"), {"attribute.texcoord"})

    def test_ktx2_glass_maps_are_bound_as_linear_data(self) -> None:
        # Constructing the kit validator installs its sibling module search path.
        Validator(Path("glass.glb"), {}, b"", "kit")
        import kit_basis

        for slot, extension in (("thicknessTexture", "volume"),
                                ("transmissionTexture", "transmission")):
            with self.subTest(slot=slot):
                extensions = {"KHR_materials_transmission": {"transmissionFactor": .95}}
                extensions.setdefault("KHR_materials_" + extension, {})[slot] = {"index": 0}
                document, binary = with_material({
                    **GLASS, "pbrMetallicRoughness": {"metallicFactor": 0},
                    "extensions": extensions}, extensionsUsed=[*extensions, kit_basis.EXTENSION],
                    extensionsRequired=[kit_basis.EXTENSION])
                payload = b"glass-map-payload"
                document["bufferViews"].append({"buffer": 0, "byteOffset": len(binary),
                                                "byteLength": len(payload)})
                document["images"] = [{"mimeType": "image/ktx2",
                                       "bufferView": len(document["bufferViews"]) - 1}]
                document["textures"] = [{"extensions": {kit_basis.EXTENSION: {"source": 0}}}]
                binary += payload
                document["buffers"][0]["byteLength"] = len(binary)
                # Isolate binding from the native decoder; codec integration has its own suite.
                decoded = (1, 1, 4, b"\xff" * 4)
                with mock.patch.object(kit_basis, "decode", return_value=decoded) as decode:
                    self.assertEqual(rules(document, binary, "kit"), set())
                    decode.assert_called_once_with(payload, "orm", None)
                    decode.reset_mock()
                    del extensions["KHR_materials_" + extension][slot]
                    self.assertEqual(rules(document, binary, "kit"), {"material.texture"})
                    decode.assert_not_called()

    def test_transmission_on_opaque_glass_stays_refused(self) -> None:
        document, binary = with_material({
            **GLASS, "alphaMode": "OPAQUE",
            "extensions": {"KHR_materials_transmission": {"transmissionFactor": 0.9}}})
        document["extensionsUsed"] = ["KHR_materials_transmission"]
        self.assertIn("extension.unsupported", rules(document, binary, "kit"))

    def test_the_ordinary_profile_keeps_its_old_behaviour(self) -> None:
        self.check({"name": "banner", "alphaMode": "BLEND"}, set(), "ordinary")
        self.check({**GLASS, "doubleSided": True}, set(), "ordinary")


class EmissionTests(unittest.TestCase):
    def check(self, material: dict[str, Any], expected: set[str], **extra: Any) -> None:
        self.assertEqual(rules(*with_material(material, **extra), "kit"), expected, material)

    def test_core_emission_is_admitted(self) -> None:
        self.check({"name": "lamp", "emissiveFactor": [1.0, 0.6, 0.1]}, set())
        self.check({"name": "lamp", "emissiveTexture": {"index": 0}}, set(), textures=[{}])

    def test_the_sidecar_carries_intensity_above_one(self) -> None:
        for intensity in (0, 0.5, 1, 3, 8):
            with self.subTest(intensity=intensity):
                self.check({"name": "lamp", "emissiveFactor": [1, 1, 1],
                            "extras": {"luminumbra_emission": {"intensity": intensity}}}, set())

    def test_the_sidecar_is_bounded_and_strict(self) -> None:
        lamp = {"name": "lamp", "emissiveFactor": [1, 1, 1]}
        for sidecar in ({"intensity": 8.5}, {"intensity": 9}, {"intensity": -1},
                        {"intensity": float("inf")}, {"intensity": True}, {"intensity": "3"},
                        {}, {"intensity": 2, "radius": 3}, 3):
            with self.subTest(sidecar=sidecar):
                self.check({**lamp, "extras": {"luminumbra_emission": sidecar}},
                           {"material.emission_sidecar"})

    def test_grain_is_one_of_the_named_reliefs(self) -> None:
        for grain in ("none", "cloth", "wood", "leather", "stone"):
            self.check({"name": "body", "extras": {"luminumbra_grain": grain}}, set())
        for grain in ("Wood", "", "oak", None, 1, ["wood"]):
            with self.subTest(grain=grain):
                self.check({"name": "body", "extras": {"luminumbra_grain": grain}}, {"material.grain"})

    def test_every_reader_knows_the_same_grains(self) -> None:
        root = Path(__file__).resolve().parents[2]
        header = (root / "src/luminumbra_common/authoring/MaterialGrain.h").read_text(encoding="utf-8")
        names = re.search(r"kGrainNames\{([^}]*)\}", header).group(1)
        native = tuple(name.strip().strip('"') for name in names.split(","))
        self.assertEqual(native, kit_finish.GRAINS)
        sys.path.insert(0, str(root / "tools/blender/authoring/service"))
        from luminumbra_author import formats
        self.assertEqual((formats.GRAIN_KEY, formats.GRAINS), (kit_finish.GRAIN_KEY, kit_finish.GRAINS))
        row = json.loads((root / "docs/schemas/matlib.v1.schema.json").read_text(encoding="utf-8"))["$defs"]["material"]
        self.assertEqual(tuple(row["properties"]["grain"]["enum"]), kit_finish.GRAINS)

    def test_intensity_needs_something_to_scale(self) -> None:
        self.check({"name": "soil", "extras": {"luminumbra_emission": {"intensity": 3}}},
                   {"material.emission_without_emissive"})
        self.check({"name": "soil", "emissiveFactor": [0, 0, 0],
                    "extras": {"luminumbra_emission": {"intensity": 3}}},
                   {"material.emission_without_emissive"})
        self.check({"name": "soil", "extras": {"luminumbra_emission": {"intensity": 0}}}, set())

    def test_emissive_factor_follows_the_core_range(self) -> None:
        for factor in ([2, 0, 0], [-0.1, 0, 0], [1, 1], "red", [float("nan"), 0, 0]):
            with self.subTest(factor=factor):
                self.check({"name": "lamp", "emissiveFactor": factor}, {"material.emissive_factor"})

    def test_emissive_texture_must_exist(self) -> None:
        self.check({"name": "lamp", "emissiveTexture": {"index": 3}}, {"material.emissive_texture"},
                   textures=[{}])
        self.check({"name": "lamp", "emissiveTexture": {"index": 0}}, {"material.emissive_texture"})
        self.check({"name": "lamp", "emissiveTexture": {}}, {"material.emissive_texture"},
                   textures=[{}])

    def test_unknown_sidecar_fields_are_refused_but_foreign_extras_are_not(self) -> None:
        self.check({"name": "lamp", "extras": {"luminumbra_glow": {}}}, {"material.extras_unknown"})
        self.check({"name": "lamp", "extras": {"blender": {"anything": 1}}}, set())

    def test_emissive_strength_is_kit_only(self) -> None:
        document, binary = with_material({
            "name": "lamp", "emissiveFactor": [1, 1, 1],
            "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 5}}})
        self.assertEqual(rules(document, binary, "kit"), set())
        self.assertIn("extension.unsupported", rules(document, binary, "ordinary"))


class MorphTests(unittest.TestCase):
    def test_a_morph_primitive_is_admitted_in_the_morph_profile_only(self) -> None:
        document, binary = with_targets(2)
        self.assertEqual(rules(document, binary, "morph"), set())
        self.assertEqual(rules(document, binary, "ordinary"), {"primitive.morph_targets"})
        self.assertEqual(rules(document, binary, "kit"), {"primitive.morph_targets"})

    def test_position_only_and_normal_only_targets_are_admitted(self) -> None:
        for attributes in (("POSITION",), ("NORMAL",)):
            with self.subTest(attributes=attributes):
                self.assertEqual(rules(*with_targets(1, attributes), "morph"), set())

    def test_the_target_count_is_one_to_sixty_four(self) -> None:
        self.assertEqual(rules(*with_targets(1), "morph"), set())
        self.assertEqual(rules(*with_targets(64), "morph"), set())
        self.assertEqual(rules(*with_targets(65), "morph"), {"morph.target_count"})
        self.assertEqual(rules(*base_document(), "morph"), {"morph.target_count"})
        document, binary = with_targets(1)
        document["meshes"][0]["primitives"][0]["targets"] = []
        self.assertEqual(rules(document, binary, "morph"), {"morph.target_count"})

    def test_only_position_and_normal_deltas_are_admitted(self) -> None:
        for name in ("TANGENT", "COLOR_0", "TEXCOORD_0"):
            with self.subTest(name=name):
                document, binary = with_targets(1)
                accessor, binary = add_accessor(
                    document, binary, [0.0] * 9, "VEC3", 5126, 3)
                document["meshes"][0]["primitives"][0]["targets"][0][name] = accessor
                self.assertEqual(rules(document, binary, "morph"), {"morph.target_attribute"})

    def test_an_empty_target_is_refused(self) -> None:
        document, binary = with_targets(1)
        document["meshes"][0]["primitives"][0]["targets"] = [{}]
        self.assertEqual(rules(document, binary, "morph"), {"morph.target_empty"})

    def test_base_tangents_colours_and_extra_uv_sets_are_refused(self) -> None:
        for name, kind in (("TANGENT", "VEC4"), ("COLOR_0", "VEC4"), ("TEXCOORD_1", "VEC2")):
            with self.subTest(name=name):
                document, binary = with_targets(1)
                width = 4 if kind == "VEC4" else 2
                accessor, binary = add_accessor(
                    document, binary, [0.0] * (3 * width), kind, 5126, 3)
                document["meshes"][0]["primitives"][0]["attributes"][name] = accessor
                self.assertEqual(rules(document, binary, "morph"), {"morph.base_attribute"})

    def test_delta_accessors_must_be_dense_float_vec3_of_the_base_count(self) -> None:
        document, binary = with_targets(1)
        target = document["meshes"][0]["primitives"][0]["targets"][0]
        short, binary = add_accessor(document, binary, [0.0] * 6, "VEC3", 5126, 2)
        target["POSITION"] = short
        self.assertEqual(rules(document, binary, "morph"), {"morph.target_vertex_count"})

        document, binary = with_targets(1)
        document["meshes"][0]["primitives"][0]["targets"][0]["POSITION"] = (
            document["meshes"][0]["primitives"][0]["attributes"]["TEXCOORD_0"])
        self.assertEqual(rules(document, binary, "morph"), {"accessor.format"})

        document, binary = with_targets(1)
        wrong, binary = add_accessor(document, binary, [0, 0, 0] * 3, "VEC3", 5123, 3, "H")
        document["meshes"][0]["primitives"][0]["targets"][0]["NORMAL"] = wrong
        self.assertEqual(rules(document, binary, "morph"), {"accessor.format"})

    def test_sparse_deltas_are_refused(self) -> None:
        document, binary = with_targets(1)
        accessor = document["meshes"][0]["primitives"][0]["targets"][0]["POSITION"]
        document["accessors"][accessor]["sparse"] = {"count": 1}
        self.assertIn("accessor.sparse", rules(document, binary, "morph"))

    def test_non_finite_deltas_are_refused(self) -> None:
        document, binary = with_targets(1)
        accessor, binary = add_accessor(
            document, binary, [float("nan")] + [0.0] * 8, "VEC3", 5126, 3)
        document["meshes"][0]["primitives"][0]["targets"][0]["POSITION"] = accessor
        self.assertEqual(rules(document, binary, "morph"), {"accessor.non_finite"})

    def test_skins_and_animations_are_refused(self) -> None:
        document, binary = FIXTURES["make_document"](skinned=True)
        accessor, binary = add_accessor(document, binary, [0.0] * 9, "VEC3", 5126, 3)
        document["meshes"][0]["primitives"][0]["targets"] = [{"POSITION": accessor}]
        self.assertIn("morph.skinned", rules(document, binary, "morph"))

        document, binary = with_targets(1)
        document["animations"] = [{"channels": [], "samplers": []}]
        self.assertIn("morph.animation", rules(document, binary, "morph"))

    def test_mesh_weights_match_the_target_count(self) -> None:
        document, binary = with_targets(2)
        document["meshes"][0]["weights"] = [0.0, 0.5]
        self.assertEqual(rules(document, binary, "morph"), set())
        document["meshes"][0]["weights"] = [0.0]
        self.assertEqual(rules(document, binary, "morph"), {"morph.weights"})

    def test_one_primitive_only(self) -> None:
        document, binary = with_targets(1)
        document["meshes"][0]["primitives"].append(
            copy.deepcopy(document["meshes"][0]["primitives"][0]))
        self.assertIn("morph.single_primitive", rules(document, binary, "morph"))

    def test_extensions_stay_refused_in_the_morph_profile(self) -> None:
        document, binary = with_targets(1)
        document["extensionsUsed"] = ["KHR_mesh_quantization"]
        self.assertIn("extension.unsupported", rules(document, binary, "morph"))
        del document["extensionsUsed"]
        material = {**GLASS, "extras": {"luminumbra_material_class": "glass"},
                    "extensions": {"KHR_materials_transmission": {"transmissionFactor": 1}}}
        document["materials"] = [material]
        document["meshes"][0]["primitives"][0]["material"] = 0
        self.assertIn("extension.unsupported", rules(document, binary, "morph"))

    def test_the_morph_profile_also_applies_the_kit_material_rules(self) -> None:
        document, binary = with_targets(1)
        document["materials"] = [{"name": "banner", "alphaMode": "BLEND", "pbrMetallicRoughness": MATTE}]
        document["meshes"][0]["primitives"][0]["material"] = 0
        self.assertEqual(rules(document, binary, "morph"), {"material.blend_not_glass"})


class SkinnedMorphTests(unittest.TestCase):
    def test_shared_glb_requires_the_explicit_profile(self) -> None:
        fixture = HERE.parents[1] / "test/fixtures/skinned_morph.glb"
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "creature.glb"
            FIXTURES["write_glb"](path, *FIXTURES["skinned_morph_document"]())
            self.assertEqual(path.read_bytes(), fixture.read_bytes())
        report, status = VALIDATE["report_for_path"](fixture, "skinned_morph")
        self.assertEqual(status, 0, report)
        self.assertEqual(report["profile"], "skinned_morph")
        for profile in ("ordinary", "kit", "morph"):
            with self.subTest(profile=profile):
                self.assertEqual(VALIDATE["report_for_path"](fixture, profile)[1], 1)

    def test_target_bounds_and_skin_binding(self) -> None:
        for count in (0, 1, 4, 5):
            with self.subTest(count=count):
                doc, binary = FIXTURES["skinned_morph_document"]()
                mesh = doc["meshes"][0]
                primitive = mesh["primitives"][0]
                primitive["targets"] = primitive["targets"][:1] * count
                mesh["extras"]["targetNames"] = [f"Target{i}" for i in range(count)]
                del mesh["weights"], doc["nodes"][2]["weights"], doc["animations"]
                findings = rules(doc, binary, "skinned_morph")
                self.assertEqual(findings, set() if 1 <= count <= 4 else {"morph.target_count"})

    def test_authored_morph_levels_share_binding_and_keep_skin_budgets(self) -> None:
        doc, binary = FIXTURES["skinned_morph_document"]()
        doc["asset"]["extras"] = {"body_role": "creature"}
        doc["meshes"][0]["extras"]["body_lod"] = 0
        for level in range(1, 4):
            mesh = copy.deepcopy(doc["meshes"][0])
            mesh["extras"]["body_lod"] = level
            doc["meshes"].append(mesh)
            doc["nodes"].append(dict(doc["nodes"][2], mesh=level))
            doc["scenes"][0]["nodes"].append(level + 2)
        self.assertEqual(rules(doc, binary, "skinned_morph"), set())
        doc["meshes"][-1]["extras"]["targetNames"].reverse()
        self.assertIn("morph.binding", rules(doc, binary, "skinned_morph"))
        doc["meshes"][-1]["extras"]["targetNames"].reverse()
        doc["nodes"][-1]["weights"] = [0.5, 0.75]
        self.assertIn("morph.binding", rules(doc, binary, "skinned_morph"))
        doc["nodes"][-1]["weights"] = doc["nodes"][2]["weights"]
        damaged = bytearray(binary)
        struct.pack_into("<2f", damaged, doc["bufferViews"][5]["byteOffset"], 0.5, 0.5)
        struct.pack_into("<2B", damaged, doc["bufferViews"][4]["byteOffset"], 0, 1)
        self.assertEqual(rules(doc, bytes(damaged), "skinned_morph"), {"skin.lod.influences"})
        doc["meshes"].pop()
        doc["nodes"].pop()
        doc["scenes"][0]["nodes"].pop()
        self.assertIn("skin.lod.chain", rules(doc, binary, "skinned_morph"))

    def test_bad_metadata_geometry_and_channels(self) -> None:
        cases = (
            ("morph.name", lambda d: d["meshes"][0].pop("extras")),
            ("morph.name", lambda d: d["meshes"][0]["extras"].update(targetNames=["", "Jaw"])),
            ("morph.name", lambda d: d["meshes"][0]["extras"].update(targetNames=["Jaw"] * 2)),
            ("morph.weights", lambda d: d["meshes"][0].update(weights=[1, -1])),
            ("morph.weights", lambda d: d["nodes"][2].update(weights=[True, 0])),
            ("morph.weights", lambda d: d["nodes"][2].update(weights=[1])),
            ("morph.instance", lambda d: d["nodes"][2].pop("skin")),
            ("morph.profile", lambda d: d.pop("skins")),
            ("geometry.mixed_static_skinned",
             lambda d: d["meshes"][0]["primitives"][0]["attributes"].pop("JOINTS_0")),
            ("morph.delta", lambda d: d["accessors"][7].update(normalized=True)),
            ("attribute.accessor",
             lambda d: d["meshes"][0]["primitives"][0]["targets"][0].update(POSITION=True)),
            ("morph.target_vertex_count", lambda d: d["accessors"][7].update(count=2)),
            ("accessor.format", lambda d: d["accessors"][8].update(type="VEC2")),
            ("morph.weights", lambda d: d["accessors"][-1].update(count=3)),
            ("morph.sampler", lambda d: d["animations"][0]["samplers"][1].update(output=8)),
            ("morph.channel",
             lambda d: d["animations"][0]["channels"][1]["target"].update(node=0)),
            ("morph.channel", lambda d: d["animations"][0]["channels"].append(
                d["animations"][0]["channels"][1])),
        )
        for expected, mutate in cases:
            with self.subTest(expected=expected, mutation=mutate):
                doc, binary = FIXTURES["skinned_morph_document"]()
                mutate(doc)
                self.assertIn(expected, rules(doc, binary, "skinned_morph"))

    def test_invalid_binary_values(self) -> None:
        for index, value, expected in ((7, float("nan"), "accessor.non_finite"),
                                       (10, 1, "morph.times"), (12, 1.1, "morph.weights"),
                                       (12, float("inf"), "morph.weights")):
            doc, binary = FIXTURES["skinned_morph_document"]()
            damaged = bytearray(binary)
            struct.pack_into("<f", damaged, doc["bufferViews"][index]["byteOffset"], value)
            self.assertIn(expected, rules(doc, bytes(damaged), "skinned_morph"))


class CommandLineTests(unittest.TestCase):
    def run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, "-B", str(VALIDATOR), *args], check=False,
                              capture_output=True, text=True, encoding="utf-8")

    def test_profile_selection_end_to_end(self) -> None:
        document, binary = with_targets(2)
        with tempfile.TemporaryDirectory(prefix="luminumbra_glb_kit_") as directory:
            path = Path(directory) / "morph.glb"
            FIXTURES["write_glb"](path, document, binary)
            ordinary = self.run_cli(str(path))
            self.assertEqual(ordinary.returncode, 1, ordinary.stdout)
            report = json.loads(ordinary.stdout)
            self.assertEqual(report["validation_profile"], "ordinary")
            self.assertIn("primitive.morph_targets", {f["rule_id"] for f in report["findings"]})
            morph = self.run_cli("--profile", "morph", str(path))
            self.assertEqual(morph.returncode, 0, morph.stdout)
            report = json.loads(morph.stdout)
            self.assertEqual((report["valid"], report["validation_profile"]), (True, "morph"))

    def test_bad_profile_is_a_usage_error(self) -> None:
        for args in (["--profile", "fancy", "x.glb"], ["--profile"], ["x.glb", "--profile"]):
            with self.subTest(args=args):
                result = self.run_cli(*args)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(json.loads(result.stderr)["error"], "usage")


if __name__ == "__main__":
    unittest.main(verbosity=2)
