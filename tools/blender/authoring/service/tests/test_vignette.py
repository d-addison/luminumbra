"""Mock the Blender GLB boundary and publish through the prefab service."""
import copy
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from luminumbra_author.contracts import Refusal, atomic_json, read_json
from luminumbra_author.prefab import PrefabPlan, PROFILE, encode_glb
from luminumbra_author.vignette import link_storyline, validate_vignette
from prefab_fixture import fixture
import test_service as helpers

CAMP = Path(__file__).resolve().parents[5] / "test/fixtures/world_content/vignette.json"
SCHEMA_PATH = Path(__file__).resolve().parents[5] / "docs/schemas/vignette.v1.schema.json"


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

    def _compile_storyline_member(self, vignette_id, storyline_meta, slot_pool="supply",
                                  slot_id="cache", slot_options=None):
        node = {
            "name": "slot:" + slot_pool,
            "translation": [0, 0, 0],
            "extras": {
                "luminumbra.object_id": "object." + vignette_id + "." + slot_id,
                "vignette_kit": "camp",
                "vignette_id": vignette_id,
                "vignette_storyline": storyline_meta,
                "slot_options": json.dumps({"id": slot_id, **(slot_options or {})}),
            },
        }
        doc = {"asset": {"version": "2.0"}, "nodes": [node], "scenes": [{"nodes": [0]}]}
        return PrefabPlan(encode_glb(doc, b""), "asset." + vignette_id).vignette

    def _storyline_fixture(self):
        camp = self._compile_storyline_member(
            "burnt_camp",
            json.dumps({
                "story_seed": "convoy_raid",
                "order": 0,
                "next": "drag_site",
                "trace_stamps": ["drag", "scorch"],
                "story": {"burn": 0.85, "damage": 0.7},
                "story_jitter": {"burn": 0.1},
            }),
            slot_options={"class": "authority", "loot_hook": "rations"},
        )
        drag = self._compile_storyline_member(
            "drag_site",
            {
                "story_seed": "convoy_raid",
                "order": 1,
                "previous": "burnt_camp",
                "next": "burnt_wreck",
                "trace_stamps": ["drag", "scorch"],
            },
            slot_pool="litter",
            slot_id="debris",
        )
        wreck = self._compile_storyline_member(
            "burnt_wreck",
            json.dumps({
                "story_seed": "convoy_raid",
                "order": 2,
                "previous": "drag_site",
            }),
            slot_id="strongbox",
            slot_options={"class": "authority", "loot_hook": "rations"},
        )
        return [camp, drag, wreck]

    def test_compiles_and_links_storyline_with_schema_parity(self):
        schema = json.loads(SCHEMA_PATH.read_text(encoding="utf-8"))
        self.assertIn("storyline", schema["properties"])
        self.assertFalse(schema["additionalProperties"])
        storyline_schema = schema["$defs"]["storyline"]
        self.assertFalse(storyline_schema["additionalProperties"])
        self.assertEqual(set(storyline_schema["required"]), {"story_seed", "order"})
        self.assertEqual(
            set(storyline_schema["properties"]),
            {"story_seed", "order", "previous", "next", "trace_stamps", "story", "story_jitter"},
        )
        validate_vignette(json.loads(CAMP.read_text(encoding="utf-8")))

        camp, drag, wreck = self._storyline_fixture()
        ordered = link_storyline([wreck, camp, drag])
        self.assertEqual([item["id"] for item in ordered], ["burnt_camp", "drag_site", "burnt_wreck"])
        self.assertEqual(ordered[0]["storyline"]["story_seed"], "convoy_raid")
        self.assertEqual(ordered[0]["storyline"]["trace_stamps"], ["drag", "scorch"])
        self.assertEqual(ordered[0]["storyline"]["story"], {"burn": 0.85, "damage": 0.7})

    def test_refuses_invalid_storyline_schema_and_broken_links(self):
        base = self._storyline_fixture()
        # Single-vignette closed schema negative controls (parity with C++ Vignette::Load).
        single_mutations = [
            ("unknown_root", lambda d: d.__setitem__("extra", 1)),
            ("unknown_storyline_field", lambda d: d["storyline"].__setitem__("unknown", True)),
            ("missing_story_seed", lambda d: d["storyline"].pop("story_seed")),
            ("missing_order", lambda d: d["storyline"].pop("order")),
            ("bool_order", lambda d: d["storyline"].__setitem__("order", True)),
            ("negative_order", lambda d: d["storyline"].__setitem__("order", -1)),
            ("order_over_max", lambda d: d["storyline"].__setitem__("order", 64)),
            ("first_with_previous", lambda d: d["storyline"].__setitem__("previous", "other")),
            ("self_next_link", lambda d: d["storyline"].__setitem__("next", "burnt_camp")),
            ("duplicate_trace_stamp", lambda d: d["storyline"].__setitem__("trace_stamps", ["drag", "drag"])),
            ("story_out_of_range", lambda d: d["storyline"]["story"].__setitem__("burn", 1.5)),
            ("story_bool", lambda d: d["storyline"]["story"].__setitem__("burn", True)),
            ("story_unknown_channel", lambda d: d["storyline"]["story"].__setitem__("wet", 0.5)),
        ]
        for label, mutate in single_mutations:
            with self.subTest(single=label), self.assertRaises(Refusal):
                candidate = copy.deepcopy(base[0])
                mutate(candidate)
                validate_vignette(candidate)

        with self.subTest(single="previous_equals_next"), self.assertRaises(Refusal):
            candidate = copy.deepcopy(base[1])
            candidate["storyline"]["next"] = "burnt_camp"
            validate_vignette(candidate)

        with self.subTest(single="invalid_json_storyline_extra"), self.assertRaises(Refusal):
            self._compile_storyline_member("bad_json", "{not-json")

        # Multi-vignette storyline linking negative controls (parity with C++ Storyline::Link).
        def mutate_chain(index, fn):
            chain = copy.deepcopy(base)
            fn(chain, index)
            return chain

        chain_cases = [
            ("too_few", [copy.deepcopy(base[0])]),
            ("unlinked_member", mutate_chain(1, lambda c, i: c[i].pop("storyline"))),
            ("mismatched_story_seed",
             mutate_chain(2, lambda c, i: c[i]["storyline"].__setitem__("story_seed", "other"))),
            ("mismatched_kit_id",
             mutate_chain(2, lambda c, i: c[i].__setitem__("kit_id", "other_kit"))),
            ("duplicate_id",
             mutate_chain(2, lambda c, i: c[i].__setitem__("id", "burnt_camp"))),
            ("non_contiguous_order",
             mutate_chain(2, lambda c, i: c[i]["storyline"].__setitem__("order", 3))),
            ("unknown_next_link",
             mutate_chain(0, lambda c, i: c[i]["storyline"].__setitem__("next", "ghost_node"))),
            ("unknown_previous_link",
             mutate_chain(2, lambda c, i: c[i]["storyline"].__setitem__("previous", "ghost_node"))),
            ("broken_order_next_link",
             mutate_chain(0, lambda c, i: c[i]["storyline"].__setitem__("next", "burnt_wreck"))),
            ("dangling_last_next",
             mutate_chain(2, lambda c, i: c[i]["storyline"].__setitem__("next", "burnt_camp"))),
            ("trailing_last_trace_stamps",
             mutate_chain(2, lambda c, i: c[i]["storyline"].__setitem__("trace_stamps", ["drag"]))),
            ("conflicting_story",
             mutate_chain(2, lambda c, i: c[i]["storyline"].__setitem__("story", {"burn": 0.1}))),
            ("conflicting_story_jitter",
             mutate_chain(2, lambda c, i: c[i]["storyline"].__setitem__("story_jitter", {"burn": 0.5}))),
        ]
        for label, chain in chain_cases:
            with self.subTest(chain=label), self.assertRaises(Refusal):
                link_storyline(chain)
