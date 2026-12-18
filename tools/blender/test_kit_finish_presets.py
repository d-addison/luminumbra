#!/usr/bin/env python3
"""Blender preset library parity with the engine finish classes, checked without Blender."""

from __future__ import annotations

import collections
from copy import deepcopy
import json
from pathlib import Path
import sys
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "shaderball"))
import band_check
import kit_finish
import kit_finish_presets as presets


class FakeCollection(dict):
    def new(self, name, *_):
        self[name] = FakeBlock(name)
        return self[name]


class FakeSocket:
    default_value = None


class FakeNodes(list):
    def clear(self):
        del self[:]

    def new(self, kind):
        node = type("Node", (), {})()
        node.kind = kind
        node.inputs = collections.defaultdict(FakeSocket)
        node.outputs = collections.defaultdict(FakeSocket)
        self.append(node)
        return node


class FakeLinks(list):
    def new(self, source, target):
        self.append((source, target))


class FakeInterface:
    def __init__(self):
        self.sockets = []

    def new_socket(self, name, in_out, socket_type):
        self.sockets.append((name, in_out, socket_type))


class FakeBlock(dict):
    def __init__(self, name):
        super().__init__()
        self.name = name
        self.nodes, self.links, self.interface = FakeNodes(), FakeLinks(), FakeInterface()
        self.use_nodes = False


class FakeBpy:
    def __init__(self):
        self.data = type("Data", (), {})()
        self.data.node_groups = FakeCollection()
        self.data.materials = FakeCollection()


class KitFinishPresets(unittest.TestCase):
    def setUp(self):
        self.table = json.loads(kit_finish.TABLE_PATH.read_bytes()) if hasattr(kit_finish, "TABLE_PATH") \
            else kit_finish.TABLE
        self.document = json.loads(presets.PRESETS_PATH.read_bytes())

    def test_committed_library_matches_the_table(self):
        self.assertEqual(presets.PRESETS_PATH.read_text(encoding="utf-8"),
                         presets.render(presets.build_presets()))
        self.assertEqual(presets.main([]), 0)

    def test_every_engine_class_has_a_preset_with_equal_limits(self):
        self.assertEqual(set(self.document["classes"]), set(self.table["classes"]))
        self.assertEqual(self.document["default"], self.table["default"])
        self.assertEqual(self.document["extensions"], self.table["extensions"])
        for name, limits in self.table["classes"].items():
            self.assertEqual(self.document["classes"][name]["limits"], limits, name)
            self.assertEqual(self.document["classes"][name]["material_property"],
                             {kit_finish.CLASS_KEY: name})

    def test_class_without_a_recipe_fails_closed(self):
        table = deepcopy(self.table)
        table["classes"]["invented_finish"] = {"roughness_median_min": 0.1}
        with self.assertRaisesRegex(ValueError, "invented_finish"):
            presets.build_presets(table)

    def test_stale_library_is_detected(self):
        table = deepcopy(self.table)
        table["classes"]["matte_dielectric"]["roughness_median_min"] = 0.7
        self.assertNotEqual(presets.render(presets.build_presets(table)),
                            presets.PRESETS_PATH.read_text(encoding="utf-8"))

    def test_reference_samples_sit_inside_their_class_bands(self):
        for name, entry in self.document["classes"].items():
            if entry.get("capture") == "pending":
                continue
            limits = self.table["classes"][name]
            self.assertLessEqual(entry["ball"]["metallic"], limits.get("metallic_max", 1), name)
            want_ball = band_check.expected_measure(entry, "ball")
            want_cloth = band_check.expected_measure(entry, "cloth")
            for want in (want_ball, want_cloth):
                if "roughness_p5_min" in limits:
                    self.assertGreaterEqual(want["roughness"][0], limits["roughness_p5_min"], name)
                if "roughness_median_min" in limits:
                    self.assertGreaterEqual(sum(want["roughness"]) / 2, limits["roughness_median_min"] - 1e-9, name)
                if "metallic_texture_p99_max" in limits:
                    self.assertLessEqual(want["metallic"][1], limits["metallic_texture_p99_max"], name)
            if "luminance_min" in limits:
                gate = limits.get("luminance_when_metallic_above")
                for shape, want in (("ball", want_ball), ("cloth", want_cloth)):
                    metal_max = want["metallic"][1]
                    if gate is not None and metal_max <= gate:
                        continue
                    self.assertGreaterEqual(want["luma"][1] if gate is not None else want["luma"][0],
                                            limits["luminance_min"], f"{name} {shape}")
                    self.assertLessEqual(want["luma"][1], limits.get("luminance_max", 1.0), f"{name} {shape}")

    def test_preview_never_uses_a_forbidden_extension(self):
        weight = {"KHR_materials_clearcoat": "Coat Weight", "KHR_materials_sheen": "Sheen Weight"}
        for name, entry in self.document["classes"].items():
            for extension in self.table["classes"][name].get("forbid", []):
                self.assertEqual(entry["principled"][weight[extension]], 0.0, f"{name} {extension}")
            if "specular_max" in self.table["classes"][name]:
                self.assertLessEqual(entry["principled"]["Specular IOR Level"],
                                     self.table["classes"][name]["specular_max"], name)

    def test_principled_inputs_equal_the_engine_sample(self):
        for name, entry in self.document["classes"].items():
            ball = entry["ball"]
            p = entry["principled"]
            self.assertEqual(p["Base Color"][:3], ball["base_color"], name)
            self.assertEqual(p["Metallic"], ball["metallic"], name)
            self.assertEqual(p["Roughness"], ball["roughness"], name)

    def test_install_builds_one_group_and_material_per_class(self):
        bpy = FakeBpy()
        created = presets.install(bpy, self.document)
        self.assertEqual(set(created), set(self.table["classes"]))
        self.assertEqual(presets.install(bpy, self.document), created)
        for name in created:
            self.assertEqual(bpy.data.materials["LUM_" + name][kit_finish.CLASS_KEY], name)
            group = bpy.data.node_groups[presets.GROUP_PREFIX + name]
            self.assertEqual(len(group.nodes), 2)
            self.assertEqual(len(group.links), 1)
            principled = group.nodes[0]
            self.assertEqual(principled.inputs["Roughness"].default_value,
                             self.document["classes"][name]["principled"]["Roughness"])


if __name__ == "__main__":
    unittest.main()
