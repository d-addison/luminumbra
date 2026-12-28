"""Small local capture sets for the paired view reviewer."""

from base64 import b64encode
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent), str(HERE.parent / "ci")]
from fault_paths import same_path
import flip_diff
from ppm_to_png import png_bytes, write_png
import review_pairs as review


WHITE = b"\xff\xff\xff"
BLACK = bytes(3)
BLUE = b"\x00\x00\x80"
RED = b"\xff\x00\x00"


def frame(key, file, **changes):
    return {"key": key, "file": file, "camera_id": "oblique", "light_id": "overcast",
            "crop_id": "whole", **changes}


def manifest(name, *frames):
    return {"schema": "luminumbra.review_frames.v1", "name": name, "frames": list(frames)}


class ReviewPairs(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.output = self.root / "review"
        self.before = self.root / "before" / "frames.json"
        self.after = self.root / "after" / "frames.json"
        for path in (self.before, self.after):
            path.parent.mkdir()

    def save(self, path, *frames):
        data = manifest(path.parent.name, *frames)
        path.write_text(json.dumps(data), encoding="utf-8")

    def test_reordered_keys_and_swapped_filenames_have_zero_error(self):
        write_png(self.before.parent / "a.png", 2, 1, BLACK * 2)
        write_png(self.before.parent / "b.png", 2, 1, WHITE * 2)
        write_png(self.after.parent / "a.png", 2, 1, WHITE * 2)
        write_png(self.after.parent / "b.png", 2, 1, BLACK * 2)
        self.save(self.before, frame("west", "a.png"), frame("east", "b.png"))
        self.save(self.after, frame("east", "a.png"), frame("west", "b.png"))
        with patch.object(review.kit_finish, "png", wraps=review.kit_finish.png) as decode:
            report = review.review_pairs(self.before, self.after, self.output)
        self.assertEqual(decode.call_count, 4)
        self.assertEqual(report["backend"], "stdlib")
        self.assertEqual(report["missing"], [])
        self.assertEqual([(r["key"], r["score"]) for r in report["frames"]],
                         [("west", 0.0), ("east", 0.0)])
        self.assertEqual(json.loads((self.output / "review.json").read_bytes()), report)
        sheet = (self.output / report["sheet"]).read_text(encoding="utf-8")
        self.assertLess(sheet.index("west"), sheet.index("east"))
        self.assertIn("camera oblique", sheet)
        self.assertEqual(sheet.count("data:image/png;base64,"), 6)
        self.assertEqual(len(list(self.output.glob("*.png"))), 2)
        for row in report["frames"]:
            heatmap = self.output / row["heatmap"]
            self.assertEqual(flip_diff.load_rgb(heatmap), (2, 1, BLUE * 2))

    def test_blackened_white_patch_changes_score_and_only_its_heatmap_pixels(self):
        write_png(self.before.parent / "a.png", 4, 2, WHITE * 2 + BLACK * 6)
        write_png(self.after.parent / "b.png", 4, 2, BLACK * 8)
        self.save(self.before, frame("../detail <L>", "a.png"))
        self.save(self.after, frame("../detail <L>", "b.png"))
        report = review.review_pairs(self.before, self.after, self.output)
        row, = report["frames"]
        self.assertEqual(row["score"], 0.25)
        heatmap = self.output / row["heatmap"]
        self.assertEqual(heatmap.parent, self.output)
        self.assertEqual(flip_diff.load_rgb(heatmap), (4, 2, RED * 2 + BLUE * 6))
        sheet = (self.output / report["sheet"]).read_text(encoding="utf-8")
        self.assertIn("../detail &lt;L&gt;", sheet)
        self.assertIn(b64encode(heatmap.read_bytes()).decode("ascii"), sheet)

    def test_capture_replacement_after_read_cannot_change_score_or_heatmap(self):
        baseline = self.before.parent / "a.png"
        candidate = self.after.parent / "b.png"
        write_png(baseline, 1, 1, WHITE)
        original = png_bytes(1, 1, BLACK)
        self.save(self.before, frame("opening", baseline.name))
        self.save(self.after, frame("opening", candidate.name))
        read = Path.read_bytes

        def replace_after_read(path):
            data = read(path)
            if same_path(path, candidate):
                write_png(candidate, 1, 1, WHITE)
            return data

        for output in (None, self.output):
            candidate.write_bytes(original)
            with self.subTest(output=output), patch.object(Path, "read_bytes", replace_after_read):
                report = review.review_pairs(self.before, self.after, output)
                row, = report["frames"]
                self.assertEqual(row["score"], 1)
                self.assertEqual(read(candidate), read(baseline))
                if output:
                    self.assertEqual(flip_diff.load_rgb(output / row["heatmap"]), (1, 1, RED))
                    sheet = (output / report["sheet"]).read_text(encoding="utf-8")
                    self.assertIn(b64encode(original).decode("ascii"), sheet)

    def test_rgb_snapshot_metric_matches_stdlib_for_partial_errors(self):
        baseline = self.before.parent / "a.png"
        candidate = self.after.parent / "b.png"
        write_png(baseline, 3, 1, BLACK + RED + WHITE)
        write_png(candidate, 3, 1, BLUE + WHITE + bytes([44, 113, 206]))
        self.save(self.before, frame("opening", baseline.name))
        self.save(self.after, frame("opening", candidate.name))
        reference = self.root / "reference.png"
        expected = flip_diff.compare(candidate, baseline, out_heatmap=reference, backend="stdlib")
        row, = review.review_pairs(self.before, self.after, self.output)["frames"]
        self.assertEqual(row["score"], expected["score"])
        self.assertEqual(flip_diff.load_rgb(self.output / row["heatmap"]),
                         flip_diff.load_rgb(reference))

    def test_cli_keeps_missing_slots_on_both_sides_without_scoring_them(self):
        for path in (self.before, self.after):
            write_png(path.parent / "a.png", 1, 1, BLACK)
        self.save(self.before, frame("lost", "a.png"), frame("shared", "a.png"))
        self.save(self.after, frame("added", "a.png"), frame("shared", "a.png"))
        stdout = StringIO()
        with redirect_stdout(stdout):
            status = review.main([str(self.before), str(self.after), "--output", str(self.output)])
        self.assertEqual(status, 1)
        report = json.loads(stdout.getvalue())
        self.assertEqual(report["missing"], [{"key": "lost", "side": "candidate"},
                                            {"key": "added", "side": "baseline"}])
        self.assertEqual([(r["key"], r["score"]) for r in report["frames"]],
                         [("lost", None), ("shared", 0), ("added", None)])
        lost, shared, added = report["frames"]
        self.assertIsNone(lost["heatmap"])
        self.assertIsNone(added["heatmap"])
        self.assertTrue((self.output / shared["heatmap"]).is_file())
        sheet = (self.output / report["sheet"]).read_text(encoding="utf-8")
        self.assertIn("Missing candidate", sheet)
        self.assertIn("Missing baseline", sheet)

    def test_read_only_cli_scores_complete_pairs_without_writing_files(self):
        for path in (self.before, self.after):
            write_png(path.parent / "a.png", 1, 1, WHITE if path == self.before else BLACK)
            self.save(path, frame("opening", "a.png"))
        original = set(self.root.rglob("*"))
        stdout = StringIO()
        with redirect_stdout(stdout):
            status = review.main([str(self.before), str(self.after)])
        report = json.loads(stdout.getvalue())
        self.assertEqual(status, 0)
        self.assertIsNone(report["sheet"])
        self.assertEqual(report["frames"][0]["score"], 1.0)
        self.assertIsNone(report["frames"][0]["heatmap"])
        self.assertEqual(set(self.root.rglob("*")), original)

    def test_view_changes_refused_before_any_measurements(self):
        image = self.root / "same.png"
        write_png(image, 1, 1, BLACK)
        first, last = frame("first", str(image)), frame("last", str(image))
        for field in ("camera_id", "light_id", "crop_id"):
            with self.subTest(field=field), patch.object(review.kit_finish, "png") as decode:
                changed = {**last, field: "other"}
                with self.assertRaisesRegex(ValueError, f"last.*{field}.*other"):
                    review.review_pairs(manifest("A", first, last), manifest("B", first, changed))
                decode.assert_not_called()

    def test_invalid_records_and_ambiguous_keys(self):
        item = frame("sample", "capture.png")
        cases = [
            ({"schema": "unknown"}, "schema"),
            ({**manifest("B"), "frames": {}}, "frames"),
            (manifest("B", item, item), r"frames\[1\].*duplicate.*sample"),
            (manifest("B", {**item, "key": " "}), r"frames\[0\].key"),
            (manifest("B", {**item, "camera_id": None}), "sample.*camera_id"),
            (manifest("B", {**item, "file": "photo.jpg"}), "sample.*PNG"),
            (manifest("B"), "both empty"),
        ]
        for data, reason in cases:
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                review.review_pairs(manifest("A"), data)

    def test_duplicate_json_field_names_include_manifest_path(self):
        self.before.write_text('{"frames": [], "frames": []}', encoding="utf-8")
        stderr = StringIO()
        with redirect_stderr(stderr):
            status = review.main([str(self.before), str(self.after)])
        self.assertEqual(status, 2)
        self.assertIn(str(self.before), stderr.getvalue())
        self.assertIn("duplicate JSON field 'frames'", stderr.getvalue())

    def test_declared_missing_or_corrupt_file_is_invalid_even_if_unpaired(self):
        self.save(self.before)
        self.save(self.after, frame("extra", "bad.png"))
        for content in (None, b"wrong type", png_bytes(1, 1, WHITE)[:-5]):
            if content is not None:
                (self.after.parent / "bad.png").write_bytes(content)
            with self.subTest(content=content), self.assertRaisesRegex(
                    ValueError, "extra.*candidate.*bad.png.*PNG"):
                review.review_pairs(self.before, self.after)

    def test_late_size_mismatch_leaves_no_partial_review(self):
        for path in (self.before, self.after):
            write_png(path.parent / "a.png", 1, 1, BLACK)
            self.save(path, frame("ready", "a.png"), frame("end", "b.png"))
        write_png(self.before.parent / "b.png", 2, 1, WHITE * 2)
        write_png(self.after.parent / "b.png", 1, 2, WHITE * 2)
        with self.assertRaisesRegex(ValueError, "end.*size mismatch"):
            review.review_pairs(self.before, self.after, self.output)
        self.assertEqual(list(self.output.iterdir()), [])

    def test_cannot_overwrite_source_with_heatmap(self):
        path = self.root / "heatmap-0001.png"
        original = png_bytes(1, 1, WHITE)
        path.write_bytes(original)
        data = manifest("source", frame("opening", str(path)))
        with self.assertRaisesRegex(ValueError, "output directory must be empty"):
            review.review_pairs(data, data, self.root)
        self.assertEqual(path.read_bytes(), original)

    def test_two_publishers_cannot_both_use_the_same_empty_directory(self):
        self.output.mkdir()
        image = self.root / "frame.png"
        write_png(image, 1, 1, WHITE)
        first = manifest("first", frame("opening", str(image)))
        second = manifest("second", frame("closing", str(image)))
        published, refused = [], []
        iterdir = Path.iterdir
        started = False

        def publish(data):
            try:
                published.append(review.review_pairs(data, data, self.output))
            except ValueError as error:
                refused.append(str(error))

        def interleave(path):
            nonlocal started
            entries = list(iterdir(path))
            if same_path(path, self.output) and not started:
                # The first writer has already taken a snapshot of the directory.
                started = True
                publish(second)
            return iter(entries)

        with patch.object(Path, "iterdir", interleave):
            publish(first)
        self.assertEqual(len(published), 1)
        self.assertEqual(len(refused), 1)
        self.assertEqual(json.loads((self.output / "review.json").read_bytes()), published[0])
        sheet = (self.output / "contact.html").read_text(encoding="utf-8")
        self.assertIn(published[0]["frames"][0]["key"], sheet)
        self.assertEqual({p.name for p in self.output.iterdir()},
                         {"review.json", "contact.html", "heatmap-0001.png"})

    def test_alpha_is_ignored_in_scores_and_sheet(self):
        path = self.root / "transparent.png"
        path.write_bytes(png_bytes(1, 1, WHITE + b"\x00", alpha=True))
        opaque = self.root / "opaque.png"
        write_png(opaque, 1, 1, WHITE)
        before = manifest("bright & clear", frame("day", str(path)))
        after = manifest("revision", frame("day", str(opaque)))
        report = review.review_pairs(before, after, self.output)
        self.assertEqual(report["frames"][0]["score"], 0)
        sheet = (self.output / report["sheet"]).read_text(encoding="utf-8")
        self.assertIn("bright &amp; clear", sheet)
        self.assertEqual(sheet.count(b64encode(opaque.read_bytes()).decode("ascii")), 2)


if __name__ == "__main__":
    unittest.main()
