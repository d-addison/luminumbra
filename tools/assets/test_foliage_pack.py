"""Keep game profiles out of engine data and the standalone palette usable."""

import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import acquire
import foliage_validator

ROOT = Path(__file__).resolve().parents[2]
COMMON = ROOT / "data/common"
if len(sys.argv) == 3 and sys.argv[1] == "--staged-common":
    COMMON = Path(sys.argv[2])
    del sys.argv[1:]
AUTHORED = {"frostberry", "maize", "moonpetal", "oak", "sungourd", "wheat"}
IDENTIFIER = re.compile(r"(?<![a-z0-9])(" + "|".join(sorted(AUTHORED)) + r")(?![a-z0-9])", re.I)


def authored_ids(path):
    text = path.read_text(encoding="utf-8-sig")
    if path.suffix.lower() == ".json":
        text = json.dumps(json.loads(text), ensure_ascii=False)
    return set(IDENTIFIER.findall(path.name + "\n" + text))


class FoliagePack(unittest.TestCase):
    def test_common_has_no_authored_species(self):
        found = {}
        for path in COMMON.rglob("*"):
            if path.is_file() and (ids := authored_ids(path)):
                found[path.relative_to(COMMON).as_posix()] = sorted(ids)
        self.assertEqual(found, {})

    def test_escaped_identifiers_and_variant_names_are_detected(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "oak_winter.json"
            path.write_bytes(br'{"id":"fr\u006fstberry_blue"}')
            self.assertEqual(authored_ids(path), {"oak", "frostberry"})

    def test_game_registry_validates_captured_bytes_and_member_set(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            content = root / "content/foliage"
            (content / "species").mkdir(parents=True)
            manifest = root / "assets/foliage/runtime-manifest.json"
            manifest.parent.mkdir(parents=True)
            files = []
            for name in ("scatter_set.json", "species/annual.json"):
                raw = (COMMON / "foliage" / name).read_bytes()
                (content / name).write_bytes(raw)
                files.append(dict(path=f"data/common/foliage/{name}", size=len(raw),
                                  sha256=hashlib.sha256(raw).hexdigest()))
            manifest.write_text(json.dumps({"files": files}), encoding="utf-8")
            ctx = SimpleNamespace(root=root, raw=(content / "scatter_set.json").read_bytes())
            doc = json.loads(ctx.raw)
            scatter = foliage_validator.SCHEMAS[doc["schema"]]
            species = foliage_validator.GLOBS["content/foliage/species/*.json"]
            palette = "content/foliage/scatter_set.json"
            profile = "content/foliage/species/annual.json"
            text = (root / profile).read_bytes().decode("utf-8")
            self.assertEqual(scatter(palette, doc, ctx), [])
            self.assertEqual(species(profile, text, ctx), [])
            self.assertTrue(species(profile, text + " ", ctx))
            (root / profile).unlink()
            self.assertTrue(scatter(palette, doc, ctx))

    def test_engine_palette_is_self_contained(self):
        base = COMMON / "foliage"
        profiles = {}
        for path in (base / "species").glob("*.json"):
            item = json.loads(path.read_bytes())
            self.assertEqual(item["id"], path.stem)
            profiles[path.stem] = item
        self.assertEqual(set(profiles), {"annual", "perennial"})
        palette = json.loads((base / "scatter_set.json").read_bytes())
        rows = palette["plant_visual"]["species"]
        self.assertEqual(sorted(profiles), sorted(row["id"] for row in rows))
        for row in rows:
            self.assertIn(row["cover"], palette["cover"]["profiles"])

    def test_incremental_copy_retires_only_unchanged_old_profiles(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            script = root / "cmake/retire_foliage.cmake"
            script.parent.mkdir()
            script.write_bytes((ROOT / "cmake" / script.name).read_bytes())
            manifest = root / "config/game-asset-packs.json"
            manifest.parent.mkdir()
            profiles = root / "out/data/common/foliage/species"
            profiles.mkdir(parents=True)
            files = []
            for name in ("removed", "edited", "retained"):
                path = profiles / f"{name}.json"
                path.write_bytes(b"local" if name == "edited" else b"old")
                relative = path.relative_to(root / "out")
                if name == "retained":
                    (root / relative).parent.mkdir(parents=True)
                    (root / relative).write_bytes(b"old")
                files.append(dict(path=relative.as_posix(), sha256=hashlib.sha256(b"old").hexdigest()))
            manifest.write_text(json.dumps({"packs": {"foliage-profiles": {"files": files}}}),
                                encoding="utf-8")
            subprocess.run(["cmake", f"-DBUILD_ROOT={root / 'out'}", "-P", str(script)], check=True)
            self.assertEqual(sorted(p.stem for p in profiles.iterdir()), ["edited", "retained"])

    def test_required_pack_pins_all_seven_files(self):
        manifest = json.loads((ROOT / "config/game-asset-packs.json").read_bytes())
        self.assertIn("foliage-profiles", list(manifest["packs"]))
        pack = manifest["packs"]["foliage-profiles"]
        self.assertEqual(pack["install_dir"], "game-assets/foliage/1.0.0")
        # Releases without it lose six plants that v0.3.2 shipped.
        self.assertIn("foliage-profiles", acquire.required_packs(manifest))
        expected = {f"data/common/foliage/species/{name}.json" for name in AUTHORED}
        self.assertEqual(set(acquire.validate_pack(pack)),
                         expected | {"data/common/foliage/scatter_set.json"})


if __name__ == "__main__":
    unittest.main()
