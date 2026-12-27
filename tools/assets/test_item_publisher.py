#!/usr/bin/env python3
"""Exercise the native body publisher and the item reader on the same generation."""

import argparse
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from item_fixtures import digest, load, refresh_publication, skinned_hand
from test_check_item import Evidence


class Publisher(Evidence):
    processor = shutil.which("asset_processor")

    def test_real_publisher_generation(self):
        source = self.root/"source"
        output = self.root/"published"
        source.mkdir()
        output.mkdir()
        skinned_hand(self.root, publisher_source=source)
        self.assertIsNotNone(self.processor, "supply the native asset_processor with --processor")
        subprocess.run([self.processor, source/"hand.glb", output/"hand.lmesh", "--skinned-morph"],
                       check=True, timeout=30)
        manifest = load(output/"hand.body_rig.manifest.json")
        self.assertEqual(manifest["source_sha256"], digest(source/"hand.glb"))
        self.assertEqual(manifest["rig_source_sha256"], digest(source/"hand.body_rig_source.json"))
        path, = manifest["root_paths"]
        baked = load(output/path["file"])
        self.assertEqual(baked["ticks"], 10)
        self.assertEqual(baked["steps"], [[0, 0, 12, 0]]*10)
        self.assertEqual(baked["clip_sha256"], digest(output/"hand.tap.lanim"))
        # Start in an empty output directory so no synthetic clip can satisfy the reader.
        for entry in (manifest["mesh"], manifest["companion"], path, *manifest["clips"]):
            shutil.copyfile(output/entry["file"], self.root/entry["file"])
        shutil.copyfile(output/"hand.body_rig.manifest.json", self.root/"hand.body_rig.manifest.json")
        refresh_publication(self.root)
        result = self.result()
        self.assertIn({"path": path["file"], "sha256": path["sha256"]}, result["inputs"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--processor", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    Publisher.processor = args.processor.resolve(strict=True)
    unittest.main(argv=[sys.argv[0], *remaining])
