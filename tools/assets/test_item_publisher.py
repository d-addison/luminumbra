#!/usr/bin/env python3
"""Exercise the native body publisher and the item reader on the same generation."""

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from item_fixtures import digest, load, refresh_publication, skinned_hand, write_glb
from test_check_item import Evidence


class Publisher(Evidence):
    processor = os.environ.get("ASSET_PROCESSOR") or shutil.which("asset_processor")

    def test_real_publisher_generation(self):
        source = self.root/"source"
        output = self.root/"published"
        source.mkdir()
        output.mkdir()
        skinned_hand(self.root, publisher_source=source)
        self.assertIsNotNone(self.processor, "supply the native asset_processor with --processor")
        subprocess.run([self.processor, source/"hand.glb", output/"hand.lmesh", "--skinned-morph"],
                       check=True, timeout=120)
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

    def test_publisher_thumb_loses_skin_influence(self):
        source = self.root/"source"
        output = self.root/"published"
        source.mkdir()
        output.mkdir()
        skinned_hand(self.root, publisher_source=source)
        for glb in (self.root/"hand.glb", source/"hand.glb"):
            raw = bytearray(glb.read_bytes())
            size, = struct.unpack_from("<I", raw, 12)
            doc = json.loads(raw[20:20+size])
            blob = bytearray(raw[28+size:])
            attrs = doc["meshes"][-1]["primitives"][0]["attributes"]
            j_off = doc["bufferViews"][doc["accessors"][attrs["JOINTS_0"]]["bufferView"]]["byteOffset"]
            w_off = doc["bufferViews"][doc["accessors"][attrs["WEIGHTS_0"]]["bufferView"]]["byteOffset"]
            for i in range(3, 6):
                blob[j_off + 4*i:j_off + 4*(i+1)] = bytes((0, 3, 0, 0))
                struct.pack_into("<4f", blob, w_off + 16*i, 0.001, 0.999, 0.0, 0.0)
            write_glb(glb, doc, blob)
        self.assertIsNotNone(self.processor, "supply the native asset_processor with --processor")
        subprocess.run([self.processor, source/"hand.glb", output/"hand.lmesh", "--skinned-morph"],
                       check=True, timeout=120)
        manifest = load(output/"hand.body_rig.manifest.json")
        path, = manifest["root_paths"]
        for entry in (manifest["mesh"], manifest["companion"], path, *manifest["clips"]):
            shutil.copyfile(output/entry["file"], self.root/entry["file"])
        shutil.copyfile(output/"hand.body_rig.manifest.json", self.root/"hand.body_rig.manifest.json")
        refresh_publication(self.root)
        rows = self.result(code=1)["findings"]
        self.assertEqual({r["rule_id"] for r in rows}, {"action.set"})
        self.assertIn("published mesh probe lost all skin influence",
                      [r["found"] for r in rows])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--processor", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    Publisher.processor = args.processor.resolve(strict=True)
    unittest.main(argv=[sys.argv[0], *remaining])
