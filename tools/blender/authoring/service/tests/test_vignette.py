"""Mock the Blender GLB boundary and publish through the prefab service."""
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from luminumbra_author.contracts import Refusal, atomic_json, read_json
from luminumbra_author.prefab import PrefabPlan, PROFILE, encode_glb
from prefab_fixture import fixture
import test_service as helpers

CAMP = Path(__file__).resolve().parents[5] / "test/fixtures/world_content/vignette.json"


def marker(name, key, position, options):
    return {"name": "slot:" + name, "translation": position,
            "extras": {"luminumbra.object_id": "object." + key, "vignette_kit": "camp",
                       "vignette_id": "abandoned_camp", "vignette_row_step": 18,
                       "slot_options": json.dumps({"id": key, **options})}}


class VignettePublication(unittest.TestCase):
    setUp, open, wait = helpers.Project.setUp, helpers.Project.open, helpers.Project.wait

    def test_slot_only_collection_publishes_shared_camp_fixture(self):
        nodes = [
            marker("supply", "cache", [1, 0, 0], {
                "class": "authority", "cycle_stride": 1, "position_jitter": [.25, 0, .25],
                "yaw_jitter": 20, "loot_hook": "rations", "trace_stamps": ["drag"],
                "story": {"age": .5, "neglect": 1, "burn": 0, "flood_line": .2, "damage": .6},
                "story_jitter": {"age": .1}}),
            marker("gear", "lantern", [2, 1, 0], {
                "class": "authority", "support": "socket", "probability": 1, "cycle_stride": 3}),
            marker("litter", "leaves", [-1, 0, 0], {
                "cycle_stride": 9, "position_jitter": [.5, 0, .5], "trace_stamps": ["dirt"]}),
            marker("litter.001", "moss", [0, 1, 1], {"support": "surface", "cycle_stride": 27}),
            marker("litter.002", "stones", [0, 0, -1], {"cycle_stride": 81}),
        ]
        doc = {"asset": {"version": "2.0"}, "nodes": nodes,
               "scenes": [{"nodes": [4, 1, 0, 3, 2]}]}
        self.asset["profile"] = PROFILE
        atomic_json(self.project / "asset.json", self.asset)
        (self.project / "triangle.glb").write_bytes(encode_glb(doc, b""))
        service = self.open()
        with patch.object(service, "_invoke") as invoke:
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertEqual(result["status"], "succeeded", result)
        invoke.assert_not_called()
        self.assertEqual(set(result["outputs"]), {"vignette.json", "prefab.json"})
        generation = service.root / "generations" / result["job_id"]
        sidecar = read_json(generation / "vignette.json")
        self.assertEqual(sidecar, json.loads(CAMP.read_text(encoding="utf-8")))
        self.assertEqual(result["outputs"]["vignette.json"]["schema"], "luminumbra.vignette.v1")
        atomic_json(generation / "vignette.json", {})
        with self.assertRaises(Refusal):
            service.generation(result["job_id"])

    def test_nested_empty_uses_world_pose_and_preserves_mesh_tasks(self):
        doc, binary = fixture()
        node = marker("supply", "cache", [1, 0, -1], {"probability": .5})
        node["rotation"] = [0, 2**-.5, 0, 2**-.5]
        doc["nodes"][0]["children"].append(len(doc["nodes"]))
        doc["nodes"].append(node)
        plan = PrefabPlan(encode_glb(doc, binary), "asset.camp")
        self.assertEqual(len(plan.tasks), 4)
        slot = plan.vignette["slots"][0]
        self.assertEqual(slot["position"], [11, 2, 2])
        self.assertAlmostEqual(slot["yaw"], 90)
        self.assertEqual(slot["probability"], .5)
        self.assertNotIn("count", slot)

    def test_refuses_malformed_slots_before_publication(self):
        for name, options in (("", {}), ("bad-id", {}), ("gear", {"count": [3, 1]}),
                              ("gear", {"loot_hook": "food"}), ("gear", {"probability": True}),
                              ("gear", {"story": {"age": 1.5}}), ("gear", {"yaw_jitter": -1}),
                              ("gear", {"class": "interactive"}), ("gear", {"support": "air"})):
            with self.subTest(name=name, options=options), self.assertRaises(Refusal):
                doc, binary = fixture()
                doc["nodes"].append(marker(name, "cache", [0, 0, 0], options))
                doc["scenes"][0]["nodes"].append(len(doc["nodes"]) - 1)
                PrefabPlan(encode_glb(doc, binary), "asset.camp")
