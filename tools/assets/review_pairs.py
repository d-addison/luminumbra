#!/usr/bin/env python3
"""Pair two ordered PNG manifests and measure mean absolute RGB error in [0, 1].

    python3 -B tools/assets/review_pairs.py before.json after.json --output review

Each UTF-8 manifest describes one capture set. Files are relative to its directory.

    {"schema": "luminumbra.review_frames.v1", "name": "Original",
     "frames": [{"key": "opening", "file": "first.png", "camera_id": "wide",
                 "light_id": "morning", "crop_id": "full"}]}

Use the same key for the same instant and view. IDs describe the actual captures.
The tool checks them for equality and never crops, registers or resizes for scoring.
Inputs use the turntable decoder's non-interlaced 8-bit RGB(A) PNG format and
its 16-megapixel limit. Both the metric and the sheet ignore alpha.

JSON goes to stdout. A new or empty output directory also gets review.json, a
self-contained contact.html and a full-resolution PNG heatmap per complete pair.
Exit codes are 0 for complete, 1 for missing keys and 2 for invalid inputs or I/O.
"""

from __future__ import annotations

import argparse
from base64 import b64encode
from contextlib import contextmanager
from html import escape
import json
from pathlib import Path
import struct
import sys
import tempfile
import zlib

TOOLS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(TOOLS), str(TOOLS / "blender")]
import flip_diff
import kit_finish
from ppm_to_png import png_bytes

SCHEMA = "luminumbra.review_frames.v1"
VIEW = ("camera_id", "light_id", "crop_id")
SIDES = ("baseline", "candidate")
MAX_RGB_ERROR = 3 * 255
# The stdlib metric has only 766 possible per-pixel errors.
HEAT_COLORS = tuple(bytes(flip_diff._colormap(i / MAX_RGB_ERROR))
                    for i in range(MAX_RGB_ERROR + 1))


def _unique(fields):
    result = {}
    for key, value in fields:
        if key in result:
            raise ValueError(f"duplicate JSON field {key!r}")
        result[key] = value
    return result


def _text(record, field, where):
    value = record.get(field)
    if not isinstance(value, str) or not value.strip() or not value.isprintable():
        raise ValueError(f"{where}.{field}: expected a nonblank printable string")
    return value


def _manifest(source, side):
    root = Path()
    if isinstance(source, dict):
        data = source
    else:
        path = Path(source)
        root = path.parent
        side = f"{side} {path}"
        try:
            data = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=_unique)
        except (OSError, ValueError, RecursionError) as error:
            raise ValueError(f"{side}: {error}") from error
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        raise ValueError(f"{side}.schema: expected {SCHEMA}")
    name = _text(data, "name", side)
    if not isinstance(data.get("frames"), list):
        raise ValueError(f"{side}.frames: expected an ordered array")
    frames = {}
    for index, frame in enumerate(data["frames"]):
        where = f"{side}.frames[{index}]"
        if not isinstance(frame, dict):
            raise ValueError(f"{where}: expected a frame object")
        key = _text(frame, "key", where)
        if key in frames:
            raise ValueError(f"{where}: duplicate frame key {key!r}")
        where += f" ({key!r})"
        file = root / _text(frame, "file", where)
        if file.suffix.lower() != ".png":
            raise ValueError(f"{where}.file: expected a PNG path, got {file}")
        view = {field: _text(frame, field, where) for field in VIEW}
        frames[key] = {"file": str(file), **view}
    return name, frames


def _pair(baseline, candidate):
    rows, missing = [], []
    for key, frame in (baseline | candidate).items():
        before, after = baseline.get(key), candidate.get(key)
        if before and after:
            for field in VIEW:
                left, right = before[field], after[field]
                if left != right:
                    raise ValueError(f"frame {key!r}: {field} mismatch, "
                                     f"baseline {left!r}, candidate {right!r}")
        else:
            missing.append({"key": key, "side": "candidate" if before else "baseline"})
        view = {field: frame[field] for field in VIEW}
        rows.append({"key": key, **view,
                     "baseline": before["file"] if before else None,
                     "candidate": after["file"] if after else None,
                     "score": None, "heatmap": None})
    if not rows:
        raise ValueError("baseline.frames and candidate.frames are both empty")
    return rows, missing


def _image(path, where):
    try:
        width, height, channels, pixels = kit_finish.png(Path(path).read_bytes())
    except OSError as error:
        raise ValueError(f"{where} {path}: cannot read PNG: {error}") from error
    except (ValueError, struct.error, zlib.error) as error:
        raise ValueError(f"{where} {path}: invalid PNG: {error}") from error
    # Use only measured RGB for both the comparison and the sheet.
    if channels == 4:
        rgb = bytearray(width * height * 3)
        for channel in range(3):
            rgb[channel::3] = pixels[channel::4]
        pixels = rgb
    return (width, height), pixels


def _compare(before, after, *, heatmap):
    """Compute flip_diff's stdlib metric directly from the two decoded rasters."""
    total = 0
    colors = bytearray() if heatmap else None
    for i in range(0, len(before), 3):
        error = (abs(before[i] - after[i]) + abs(before[i + 1] - after[i + 1])
                 + abs(before[i + 2] - after[i + 2]))
        total += error
        if colors is not None:
            colors.extend(HEAT_COLORS[error])
    return total / (len(before) * 255), colors


def _measure(row, number, output):
    where = f"frame {row['key']!r}"
    images = {}
    size = None
    for side in SIDES:
        if row[side] is None:
            continue
        extent, images[side] = _image(row[side], f"{where} {side}")
        if size and size != extent:
            raise ValueError(f"{where}: size mismatch, baseline {size}, candidate {extent}")
        size = extent
    row["width"], row["height"] = size
    if len(images) == 2:
        row["score"], colors = _compare(images["baseline"], images["candidate"],
                                        heatmap=output is not None)
        if colors is not None:
            images["heatmap"] = colors
            # Number by sheet position. A frame key is a label, never an output path.
            row["heatmap"] = f"heatmap-{number:04d}.png"
    if output is not None:
        for side, pixels in images.items():
            images[side] = png_bytes(*size, pixels)
        if row["heatmap"]:
            (output / row["heatmap"]).write_bytes(images["heatmap"])
    return images


_HEADER = """<!doctype html>
<html lang="en"><meta charset="utf-8"><title>Frame comparison</title>
<style>
body { margin: 2vw; background: #15191e; color: #eef2f6; font: 16px system-ui;
       overflow-wrap: anywhere }
header, section { display: grid; grid-template-columns: repeat(3, minmax(0, 1fr)); gap: 1vw }
header { position: sticky; top: 0; padding: 1em 0; background: #15191e; font-weight: bold }
section { break-inside: avoid; border-top: 1px solid #48525d; padding: 1em 0 }
h2 { grid-column: 1 / -1; margin: 0; font-size: 1em }
span { color: #adc4d7; font-weight: normal }
img { width: 100%; height: auto }
strong { align-self: center; text-align: center; color: #ffbe79 }
header, h2 { white-space: pre-wrap }
</style><body>
<p>Mean absolute RGB error &middot; Deep blue is zero and red is maximum error.</p>
"""


def _section(row, images):
    view = " · ".join(f"{field.removesuffix('_id')} {escape(row[field])}" for field in VIEW)
    score = "unpaired" if row["score"] is None else f"error {row['score']:.6g}"
    size = f"{row['width']}×{row['height']}"
    yield f"<section><h2>{escape(row['key'])} <span>· {view} · {size} · {score}</span></h2>\n"
    for role in (*SIDES, "heatmap"):
        if role in images:
            encoded = b64encode(images[role]).decode("ascii")
            yield f'<img alt="{role}" src="data:image/png;base64,{encoded}">\n'
        elif role == "heatmap":
            yield "<strong>No comparison</strong>\n"
        else:
            yield f"<strong>Missing {role}</strong>\n"
    yield "</section>\n"


@contextmanager
def _stage_review(target):
    target.mkdir(parents=True, exist_ok=True)
    # Reserve before inspecting contents. A competing writer either sees the
    # reservation or observes the completed review after its release.
    reservation = target / ".review.lock"
    try:
        reservation.touch(exist_ok=False)
    except FileExistsError as error:
        raise ValueError(f"{target}: review output directory is in use") from error
    try:
        if any(path != reservation for path in target.iterdir()):
            raise ValueError(f"{target}: review output directory must be empty")
        with tempfile.TemporaryDirectory(dir=target) as work:
            stage = Path(work)
            yield stage
            for file in sorted(stage.iterdir()):
                file.rename(target / file.name)
    finally:
        reservation.unlink()


def review_pairs(baseline, candidate, output=None):
    """Accept paths or manifest dicts (paths in dicts use the working directory).

    Keep baseline order, then append candidate-only keys in their manifest order.
    Missing keys have null scores. A declared but unreadable file is an input error.
    Omit output for a read-only review.
    """
    left, before = _manifest(baseline, "baseline")
    right, after = _manifest(candidate, "candidate")
    rows, missing = _pair(before, after)
    report = {"schema": "luminumbra.review_pairs.v1", "backend": "stdlib",
              "baseline": left, "candidate": right, "frames": rows, "missing": missing,
              "sheet": "contact.html" if output is not None else None}
    if output is None:
        for number, row in enumerate(rows, 1):
            _measure(row, number, None)
        return report

    # Stage the files so a bad late frame cannot publish an incomplete review.
    with _stage_review(Path(output)) as stage:
        with (stage / report["sheet"]).open("w", encoding="utf-8") as sheet:
            sheet.write(_HEADER)
            sheet.write(f"<header><div>Baseline · {escape(left)}</div>"
                        f"<div>Candidate · {escape(right)}</div><div>Heatmap</div></header>\n")
            for number, row in enumerate(rows, 1):
                sheet.writelines(_section(row, _measure(row, number, stage)))
            sheet.write("</body></html>\n")
        (stage / "review.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--output", type=Path, help="new or empty review directory")
    args = parser.parse_args(argv)
    try:
        report = review_pairs(args.baseline, args.candidate, args.output)
    except (OSError, ValueError) as error:
        print(f"Review refused: {error}", file=sys.stderr)
        return 2
    print(json.dumps(report, indent=2))
    return 1 if report["missing"] else 0


if __name__ == "__main__":
    sys.exit(main())
