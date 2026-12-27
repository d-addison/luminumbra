"""Cross-check the independent loader vocabulary and terrain response registry."""
from pathlib import Path
import re
import unittest

WORLD = Path(__file__).resolve().parents[1] / "src/luminumbra_common/world"


# The start block says where the player begins; it is not a terrain response, so it is not in
# the registry. Its vocabulary is pinned on its own below, and by the engine guide.
START_KEYS = {"landmark_in_sight", "min_relief_m", "min_walk_s", "max_walk_s",
              "search_radius_m", "max_candidates"}


def recognized(source):
    """Use both the loader's unknown-key audit and direct typed reads."""
    keys = set()
    for scope, names in re.findall(
            r'WarnUnknownKeys\(\s*\w+,\s*"generation_params(?:\.([^"]+))?",\s*\{([^}]+)\}',
            source):
        for name in re.findall(r'"(\w+)"', names):
            keys.add((scope + "." if scope else "") + name)
    for var, scope in (("terrain", "terrain"), ("features", "features")):
        for name in re.findall(r'\b' + var + r'\s*(?:\.\s*(?:value|at|find|get)\(|\[)\s*"(\w+)"', source):
            keys.add(scope + "." + name)
    for block, scope in (("Shaping", "terrain.shaping"), ("Hydro", "terrain.hydro"),
                         ("Biomes", "biomes")):
        body = source.split("void Parse" + block + "Block(", 1)[1].split("\n}", 1)[0]
        for name in re.findall(r'(?:block\s*(?:\.\s*(?:value|at|find|get)\(|\[)|ParseSplinePoints\(block,)\s*"(\w+)"', body):
            keys.add(scope + "." + name)
    keys -= {"terrain", "biomes", "features", "knob_layer", "terrain.shaping", "terrain.hydro"}
    return {key for key in keys if key != "start" and not key.startswith("start.")}


def start_vocabulary(source):
    """The keys the loader audits inside generation_params.start."""
    names = re.findall(r'WarnUnknownKeys\(\s*\w+,\s*"generation_params\.start",\s*\{([^}]+)\}', source)
    return set(re.findall(r'"(\w+)"', names[0])) if names else set()


def contract_rows():
    text = (WORLD / "TerrainSettings.h").read_text(encoding="utf-8")
    entries = re.findall(
        r'\{"([\w.]+)",\s*SettingKind::(\w+),\s*([.0-9-]+),\s*([.0-9-]+),'
        r'\s*TerrainMetric::(\w+),\s*Response::(\w+)\}', text)
    for path, kind, low, high, metric, direction in entries:
        limits = {"Flag": "false / true", "Table": "empty / data path"}.get(
            kind, f"{float(low):g}…{float(high):g}")
        yield f"| `{path}` | {kind} | {limits} | {metric} | {direction} |"


class TerrainSettings(unittest.TestCase):
    def test_complete_registry(self):
        loader = (WORLD / "TerrainPresetLoader.cpp").read_text(encoding="utf-8")
        contract = (WORLD / "TerrainSettings.h").read_text(encoding="utf-8")
        contract = contract.split("terrainSettings[]", 1)[1]
        paths = re.findall(r'"([\w.]+)",\s*SettingKind::', contract)
        self.assertEqual(len(paths), len(set(paths)))
        self.assertEqual(recognized(loader), set(paths))
        # A plain indexed read and an unknown-key audit change must both be detected.
        self.assertIn("terrain.drift", recognized(loader + '\nterrain["drift"].get<float>();'))
        extra = loader.replace('{"terrain", "biomes",', '{"future_knob", "terrain", "biomes",')
        self.assertEqual(recognized(extra) - set(paths), {"future_knob"})
        # An unregistered read must be caught even if the author forgot the audit.
        self.assertEqual(recognized(loader + '\nfeatures.value("ghost", 0);') - set(paths),
                         {"features.ghost"})
        extra = loader.replace('block.value("iterations",', 'block.at("unlisted"); block.value("iterations",')
        self.assertEqual(recognized(extra) - set(paths), {"terrain.hydro.unlisted"})

    def test_start_block_vocabulary_is_audited_and_documented(self):
        loader = (WORLD / "TerrainPresetLoader.cpp").read_text(encoding="utf-8")
        guide = (WORLD.parents[2] / "docs/engine-guide.md").read_text(encoding="utf-8")
        self.assertEqual(start_vocabulary(loader), START_KEYS)
        section = guide.split("### Landmark start", 1)[1].split("### Settings contract", 1)[0]
        for key in START_KEYS:
            self.assertIn(f"`{key}`", section)
        # A new key that nobody audited or documented must be caught.
        self.assertEqual(start_vocabulary(loader.replace('"landmark_in_sight",', '"landmark_in_sight", "ghost",')) - START_KEYS,
                         {"ghost"})

    def test_documented_responses(self):
        guide = (WORLD.parents[2] / "docs/engine-guide.md").read_text(encoding="utf-8")
        rows = guide.split("| Control | Kind | Range | Metric | Response |\n", 1)[1]
        self.assertEqual(rows.split("\n\n", 1)[0].splitlines()[1:], list(contract_rows()))

    def test_regeneration_refuses_incomplete_or_duplicate_worlds(self):
        from worldgen_goldens import digests
        import json
        pins = WORLD.parents[2] / "test/fixtures/worldgen/digests.json"
        expected = json.loads(pins.read_text(encoding="utf-8"))
        data = {name: {seed: {"digest": value} for seed, value in seeds.items()}
                for name, seeds in expected.items()}
        self.assertEqual(digests(data), expected)
        data["default"]["424242"] = data["default"]["1337"]
        with self.assertRaises(ValueError):
            digests(data)
        del data["default"]["424242"]
        with self.assertRaises(ValueError):
            digests(data)
        del data["default"]
        with self.assertRaises(ValueError):
            digests(data)


if __name__ == "__main__":
    unittest.main()
