#!/usr/bin/env python3
"""Top-down map of one mountain_probe survey with the start and its landmark marked.

Reads the shaded map (`*-map.ppm`) and report (`*.json`) that mountain_probe writes and
produces a PNG. The map is north-up in the probe's own axes: x to the right, z downwards.
The start is a ring with a dot, the landmark a triangle, and a line joins them. A scale bar
shows 1 km. Water is blue and land is shaded by height, exactly as the probe drew it.
"""
import argparse
import json
from pathlib import Path
import sys

from PIL import Image, ImageDraw, ImageFont

SCALE = 2
START = (255, 255, 255)
LANDMARK = (255, 214, 10)
LINE = (255, 255, 255)
PASS_OK = (60, 255, 90)
PASS_BAD = (255, 40, 40)
SHADOW = (0, 0, 0)


def read_ppm(path):
    """The binary P6 files the probe writes."""
    data = Path(path).read_bytes()
    fields, at = [], 0
    while len(fields) < 4:
        while data[at:at + 1].isspace():
            at += 1
        if data[at:at + 1] == b"#":
            at = data.index(b"\n", at)
            continue
        end = at
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[at:end])
        at = end
    at += 1
    if fields[0] != b"P6" or fields[3] != b"255":
        raise ValueError(f"{path}: not an 8-bit binary ppm")
    width, height = int(fields[1]), int(fields[2])
    if len(data) - at != width * height * 3:
        raise ValueError(f"{path}: pixel data does not match {width} x {height}")
    return Image.frombytes("RGB", (width, height), data[at:])


def pixel(report, width, point):
    """Map pixel of a point in metres; the survey spans [-size/2, size/2] edge to edge."""
    per_metre = (width - 1) / report["size_m"]
    return ((point["x"] + report["size_m"] / 2) * per_metre * SCALE,
            (point["z"] + report["size_m"] / 2) * per_metre * SCALE)


def outlined(draw, shape, *points, **style):
    getattr(draw, shape)(*points, **style)


def draw_passes(draw, report, width):
    """Ridge lines over 1500 m as boxes (red: fewer than two walkable passes, green: enough) and
    their saddles (green dot: walkable, red dot: too steep to walk). Boxes are the bounds of each
    range, so a diagonal range shows a larger box than the ground it covers."""
    passes = report.get("passes", {})
    for number, line in enumerate(passes.get("ranges", [])):
        if line["span_m"] < 1500 or "bounds_m" not in line:
            continue
        x0, z0, x1, z1 = line["bounds_m"]
        a = pixel(report, width, {"x": x0, "z": z0})
        b = pixel(report, width, {"x": x1, "z": z1})
        colour = PASS_OK if line["walkable_passes"] >= 2 else PASS_BAD
        draw.rectangle([a, b], outline=colour, width=2)
        draw.text((a[0] + 4, a[1] + 2), str(number), fill=colour)
    for saddle in passes.get("saddles_listed", []):
        x, y = pixel(report, width, saddle["position_m"])
        colour = PASS_OK if saddle["walkable"] else PASS_BAD
        draw.ellipse([x - 5, y - 5, x + 5, y + 5], fill=colour, outline=SHADOW)


def draw_map(image, report, with_passes=False):
    image = image.resize((image.width * SCALE, image.height * SCALE), Image.NEAREST)
    draw = ImageDraw.Draw(image)
    if with_passes:
        draw_passes(draw, report, image.width // SCALE)
    spawn = report["spawn"]
    marks = {}
    if spawn.get("in_map"):
        marks["start"] = pixel(report, image.width // SCALE, spawn["position_m"])
        landmark = spawn.get("landmark", {})
        if landmark.get("found"):
            marks["landmark"] = pixel(report, image.width // SCALE, landmark["summit_m"])
    if "start" in marks and "landmark" in marks:
        draw.line([marks["start"], marks["landmark"]], fill=SHADOW, width=5)
        draw.line([marks["start"], marks["landmark"]], fill=LINE, width=2)
    if "landmark" in marks:
        x, y = marks["landmark"]
        triangle = [(x, y - 13), (x - 12, y + 9), (x + 12, y + 9)]
        draw.polygon(triangle, fill=LANDMARK, outline=SHADOW)
    if "start" in marks:
        x, y = marks["start"]
        draw.ellipse([x - 12, y - 12, x + 12, y + 12], outline=SHADOW, width=7)
        draw.ellipse([x - 12, y - 12, x + 12, y + 12], outline=START, width=3)
        draw.ellipse([x - 4, y - 4, x + 4, y + 4], fill=START, outline=SHADOW)
    # 1 km scale bar and a caption with the measured walk, so the picture states its numbers.
    per_km = 1000.0 * (image.width / SCALE - 1) / report["size_m"] * SCALE
    left, top = 24, image.height - 28
    draw.rectangle([left - 3, top - 3, left + per_km + 3, top + 9], fill=SHADOW)
    draw.rectangle([left, top, left + per_km, top + 6], fill=START)
    lines = [f"{report['preset']}  seed {report['seed']}  {report['size_m']} m square, 1 km bar"]
    landmark = spawn.get("landmark", {})
    if landmark.get("found"):
        lines.append(f"start sees a landmark {landmark['relief_m']:.0f} m high, "
                     f"{landmark['path_m']:.0f} m on foot")
    elif spawn.get("in_map"):
        lines.append("start sees no landmark")
    else:
        lines.append("start is off the map")
    try:
        font = ImageFont.load_default(size=18)  # Pillow 10.1 and later
    except TypeError:
        font = ImageFont.load_default()
    for row, text in enumerate(lines):
        draw.text((25, 13 + 24 * row + 1), text, fill=SHADOW, font=font)
        draw.text((24, 12 + 24 * row), text, fill=START, font=font)
    return image


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path, help="mountain_probe JSON report")
    parser.add_argument("png", type=Path, help="output PNG")
    parser.add_argument("--passes", action="store_true",
                        help="also mark ridge lines over 1500 m and their saddles")
    args = parser.parse_args(argv)
    report = json.loads(args.report.read_text(encoding="utf-8"))
    image = draw_map(read_ppm(args.report.parent / report["map"]), report, args.passes)
    args.png.parent.mkdir(parents=True, exist_ok=True)
    image.save(args.png)
    print(args.png)
    return 0


if __name__ == "__main__":
    sys.exit(main())
