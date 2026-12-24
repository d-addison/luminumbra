"""World packs keep every finish and lose only the streams the static layout cannot hold."""

import copy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import prepare_kit_browser as browser

GLASS = {"KHR_materials_transmission": {"transmissionFactor": 1}, "KHR_materials_ior": {"ior": 1.5}}


def document(*materials):
    used = sorted({name for material in materials for name in material.get("extensions", {})})
    attributes = {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2, "TANGENT": 3, "COLOR_0": 4, "_WIND": 5}
    return {"extensionsUsed": used, "materials": list(materials),
            "meshes": [{"primitives": [{"attributes": dict(attributes)}, {"attributes": dict(attributes)}]}]}


class StaticProfile(unittest.TestCase):
    def fit(self, *materials):
        fitted = document(*copy.deepcopy(materials))
        browser.fit_static_profile(fitted)
        for primitive in fitted["meshes"][0]["primitives"]:
            self.assertEqual(primitive["attributes"],
                             {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2, "_WIND": 5})
        return fitted

    def test_plain_slots_drop_inert_specular_and_ior(self):
        fitted = self.fit({"name": "stone", "extensions": {"KHR_materials_ior": {"ior": 1.5}}})
        self.assertEqual(fitted["materials"], [{"name": "stone", "extensions": {}}])
        self.assertEqual(fitted["extensionsUsed"], [])

    def test_glass_keeps_its_extensions_beside_a_plain_slot(self):
        glass = {"name": "glass_pane", "alphaMode": "BLEND", "extensions": GLASS}
        fitted = self.fit(glass, {"name": "stone", "extensions": {"KHR_materials_ior": {"ior": 1.5}}})
        self.assertEqual(fitted["materials"][0], glass)
        self.assertEqual(fitted["materials"][1]["extensions"], {})
        self.assertEqual(fitted["extensionsUsed"], sorted(GLASS))

    def test_a_finished_document_keeps_every_material(self):
        ember = {"name": "ember", "extras": {"luminumbra_emission": {}},
                 "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 4}}}
        fitted = self.fit(ember)
        self.assertEqual(fitted["materials"], [ember])
        self.assertEqual(fitted["extensionsUsed"], ["KHR_materials_emissive_strength"])

    def test_a_document_without_materials_is_accepted(self):
        self.assertEqual(self.fit()["materials"], [])


if __name__ == "__main__":
    unittest.main()
