import contextlib
import io
import json
from pathlib import Path
import shutil
import tempfile
import unittest

import render_item_pictures as pictures

MODEL = pictures.ROOT / "tools/blender/fixtures/generated/clean_static.glb"


def run(*args):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = pictures.main([str(a) for a in args])
    return code, out.getvalue(), err.getvalue()


class ItemPictures(unittest.TestCase):
    def test_every_shipped_item_with_a_model_has_its_picture(self):
        code, _, missing = run("--check")
        self.assertEqual(code, 0, missing)

    def test_a_model_becomes_a_picture_and_the_rest_are_listed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data/common/items").mkdir(parents=True)
            (root / "data/ui").mkdir()
            (root / "data/common/items/items.json").write_text(json.dumps({"items": [
                {"id": "cup", "render": {"model_id": "cups-v1:cup", "material_id": 0}},
                {"id": "log"}]}), encoding="utf-8")
            kit = root / "kits/cups-v1"
            kit.mkdir(parents=True)
            shutil.copy(MODEL, kit / "cup.glb")
            (kit / "manifest.json").write_text(json.dumps(
                {"parts": [{"id": "cup", "lods": [{"level": 0, "glb": "cup.glb"}]}]}), encoding="utf-8")

            code, _, err = run("--root", root, "--check")
            self.assertEqual(code, 1)
            self.assertIn("missing: data/ui/items/cup.tga", err)

            code, out, _ = run("--root", root, "--kits", root / "kits")
            self.assertEqual(code, 0)
            self.assertIn("placeholder: log", out)
            drawn = (root / "data/ui/items/cup.tga").read_bytes()
            self.assertEqual(len(drawn), 18 + 4 * pictures.SIZE ** 2)
            alpha = drawn[21::4]
            self.assertGreater(sum(a == 255 for a in alpha), pictures.SIZE ** 2 // 10)
            self.assertEqual(alpha[0], 0, "the corner is empty")

            run("--root", root, "--kits", root / "kits")
            self.assertEqual((root / "data/ui/items/cup.tga").read_bytes(), drawn)


if __name__ == "__main__":
    unittest.main()
