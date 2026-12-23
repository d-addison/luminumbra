"""Synthetic controls for the populated region ledger visual check."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from region_panel_evidence import check_panel


class RegionPanelEvidence(unittest.TestCase):
    def test_populated_panel_requires_separate_labelled_rows(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "panel.ppm"
            header = b"P6\n640 480\n255\n"
            pixels = bytearray(640 * 480 * 3)
            for count in range(4):
                if count:
                    for y in range(170 + count * 20, 185 + count * 20):
                        start = (y * 640 + 120) * 3
                        pixels[start:start + 15] = bytes((47, 179, 135)) * 5
                path.write_bytes(header + pixels)
                with self.assertRaisesRegex(ValueError, "labelled"):
                    check_panel(path)
            for row in range(3):
                for y in range(192 + row * 20, 202 + row * 20):
                    start = (y * 640 + 140) * 3
                    pixels[start:start + 15] = b"\xff" * 15
                path.write_bytes(header + pixels)
                if row < 2:
                    with self.assertRaisesRegex(ValueError, "labelled"):
                        check_panel(path)
            self.assertEqual(check_panel(path), 3)
            path.write_bytes(header + pixels[:-1])
            with self.assertRaisesRegex(ValueError, "incomplete"):
                check_panel(path)


if __name__ == "__main__":
    unittest.main()
