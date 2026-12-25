"""World packs keep every finish and lose only the streams the static layout cannot hold."""

import copy
from pathlib import Path
import sys
import tempfile
import unittest

sys.path[:0] = [str(Path(__file__).resolve().parent),
                str(Path(__file__).resolve().parents[2] / "test/fixtures/fracture")]
import make_fracture_fixture
import prepare_kit_browser as browser
from validate_glb import parse_glb_bytes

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


class FractureFragments(unittest.TestCase):
    def test_every_fragment_is_one_model_in_its_own_frame(self):
        with tempfile.TemporaryDirectory() as work:
            source, _ = make_fracture_fixture.generate(Path(work))
            pieces = dict(browser.fragment_glbs(source))
        _, _, sidecar = make_fracture_fixture.build()
        self.assertEqual(sorted(pieces), [fragment["id"] for fragment in sidecar["fragments"]])
        for data in pieces.values():
            fitted, _ = parse_glb_bytes(data)
            root, node = fitted["nodes"]
            self.assertEqual((root["children"], node["mesh"], len(fitted["meshes"])), ([1], 0, 1))
            self.assertNotIn("translation", node)
            self.assertNotIn("rotation", node)


if __name__ == "__main__":
    unittest.main()
