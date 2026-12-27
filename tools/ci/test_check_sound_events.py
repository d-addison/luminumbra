#!/usr/bin/env python3
"""The build-free sound event check refuses what the client's loader refuses."""

import copy
import json
import unittest

from check_sound_events import (
    BINDINGS, COMMON, EVENTS, MATERIALS, ROOT, coverage_problems, problems, read,
)

GOOD = {
    "schema": "luminumbra.sound_events.v1",
    "events": {
        "thunder": {
            "role": "thunder",
            "layers": [
                {"clips": ["game-assets/a.flac"], "delay_s": [0.4, 0.8]},
                {"synth": {"kind": "impact", "noise": 0.5}, "intensity": {"gain_db": [[0, -9]]}},
            ],
        },
        "glass": {"role": "impact", "no_recording": True},
    },
}


class SoundEventsTest(unittest.TestCase):
    def refused(self, change):
        document = copy.deepcopy(GOOD)
        change(document["events"]["thunder"], document)
        return problems(json.dumps(document))

    def test_shipped_file(self):
        self.assertEqual(problems((ROOT / EVENTS).read_text(encoding="utf-8")), [])

    def test_shipped_coverage(self):
        self.assertEqual(coverage_problems(read(EVENTS)), [])

    def test_new_or_unbound_sources(self):
        cases = [
            (BINDINGS, '{AnimalMovement::Wings, "creature_wingbeat"},', "", "Wings"),
            (BINDINGS, '"No vocal action"', '""', "Quiet"),
            (BINDINGS, '"item_equip"', '"absent_voice"', "absent_voice"),
            (COMMON + "world/SessionAction.h", "Equip = 9,", "Equip = 9, Draw,", "Draw"),
            (COMMON + "ai/CreatureBrain.h", "Wander = 0,", "Wander = 0, Perch,", "Perch"),
            (COMMON + "body/BodyPosture.h", "Prone", "Prone, Sitting", "Stance"),
            (COMMON + "body/Buoyancy.h", "Wade,", "Wade, Float,", "SurfaceMode"),
            (COMMON + "body/BodySoundEvents.cpp", '"step.limp"', '""', "Gaits"),
            (COMMON + "body/TraversalAdmission.h", "Vault,", "Vault, Hop,", "Hop"),
            # A controller kind that still has its case label but no cue is silent.
            (COMMON + "body/BodySoundEvents.cpp", 'return "body.impact";', "return {};",
             "BodySoundKind::Impact"),
            # A structure box whose solid has no surface sound, or no material at all.
            ("data/common/structures/ruin/a_base.json", '"material": 5', '"material": 255',
             "a_base.json: box 0 material 255"),
            ("data/common/structures/cairn/cairn.json", ', "material": 1 },\n    { "min": [-1, 1',
             ' },\n    { "min": [-1, 1', "cairn.json: box 0 material 0"),
            ("data/common/structures/ruin/c_wall.json", '"material": 1', '"material": 7',
             "c_wall.json: box 0 material 7"),
        ]
        for path, old, new, missing in cases:
            with self.subTest(missing):
                changed = read(path).replace(old, new, 1)
                self.assertNotEqual(changed, read(path))
                found = coverage_problems(read(EVENTS), lambda p: changed if p == path else read(p))
                self.assertIn(missing, " ".join(found))

    def test_a_missing_surface_or_species_event_fails_even_with_a_fallback(self):
        materials = json.loads(read(MATERIALS))
        first = materials["materials"][0]
        del first["audio"]["footstep"]
        found = coverage_problems(
            read(EVENTS), lambda p: json.dumps(materials) if p == MATERIALS else read(p)
        )
        self.assertIn(first["id"] + ".footstep", " ".join(found))
        bank = json.loads(read(EVENTS))
        call = next(k for k in bank["events"] if k.endswith("_call") and "unknown" not in k)
        del bank["events"][call]
        self.assertIn(call, " ".join(coverage_problems(json.dumps(bank))))

    def test_good_file(self):
        self.assertEqual(problems(json.dumps(GOOD)), [])

    def test_single_delay_as_shipped_by_mistake(self):
        found = self.refused(lambda event, _: event["layers"][0].update(delay_s=0.4))
        self.assertEqual(found, ["thunder.layers[0].delay_s: must be [shortest, longest]"])

    def test_refusals(self):
        def layer(**fields):
            return lambda event, _: event["layers"][0].update(fields)

        def whole(**fields):
            return lambda event, _: event.update(fields)

        cases = {
            "unknown layer field": layer(delay=1),
            "unknown event field": whole(volume=1),
            "unknown document field": lambda _, document: document.update(extra=1),
            "no layers": lambda event, _: event.pop("layers"),
            "empty layers": whole(layers=[]),
            "layers and no_recording": whole(no_recording=True),
            "unknown role": whole(role="noise"),
            "unknown bus": whole(bus="master"),
            "level out of range": whole(level_lufs=0),
            "number as text": whole(priority="3"),
            "true as number": layer(gain_db=True),
            "falling curve": layer(intensity={"gain_db": [[0.5, 0], [0.2, 0]]}),
            "clip outside the data folder": layer(clips=["../a.flac"]),
            "clip twice": layer(clips=["a.flac", "a.flac"]),
            "falling delay": layer(delay_s=[2, 1]),
            "clips and synth": layer(synth={"kind": "noise"}),
        }
        for name, change in cases.items():
            with self.subTest(name):
                self.assertEqual(len(self.refused(change)), 1)

    def test_repeated_field(self):
        text = json.dumps(GOOD).replace('"glass"', '"thunder"')
        self.assertEqual(problems(text), ["document: a field appears twice"])


if __name__ == "__main__":
    unittest.main()
