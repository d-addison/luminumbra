#!/usr/bin/env python3
"""Clear-weather timelapse checks for the default vista, grove and ecology views.

Run with the view name and one or more native P6 frames. All regions are
fractions of the original frame, measured from top left. The presets select
unobstructed sky or pond samples by framing, independently of their colour.
"""

import argparse
import colorsys
import json
from pathlib import Path
from statistics import fmean, median, pstdev


def _luma(pixel):
    r, g, b = pixel
    return .2126 * r + .7152 * g + .0722 * b


def sunset_seam(sky):
    """Find a persistent B-R step flanked by plateaus, including a soft ramp."""
    # At 128 samples across 60% of the vista, cover about 430 native pixels.
    # Subtract the steeper of the two flanks to reject a broad, smooth falloff.
    width = len(sky[0])
    span = max(2, round(width * .19))
    flank = span // 2
    rows = [[b - r for r, _, b in row] for row in sky]
    scores = []
    for start in range(flank, width - span - flank):
        end = start + span
        scores.append(median(abs(row[end] - row[start]) - span / flank * max(
            abs(row[start] - row[start - flank]), abs(row[end + flank] - row[end])) for row in rows))
    step = max(scores)
    return {"step_excess": step, "failed": step > 35}


def daylight_hue(upper, horizon):
    """Judge clear daytime views with solar elevation above 20 degrees."""
    r, g, b = (fmean(channel) for channel in zip(*(p for row in upper for p in row)))
    hue = colorsys.rgb_to_hsv(r, g, b)[0] * 360
    warmth = fmean(r - b for row in horizon for r, _, b in row)
    return {"upper_b_r": b - r, "hue_deg": hue, "horizon_r_b": warmth,
            "failed": b - r < 8 or not 185 <= hue <= 245 or warmth > 10}


def dark_cloud(sky):
    """Compare compact dark spans with both neighbours on the same sky rows."""
    # Box means reject isolated stars/dither. Taking the dimmer flank rejects
    # monotonic azimuth gradients. Require support on consecutive rows.
    width = len(sky[0])
    previous = {}
    deficit = 0
    for row in sky:
        prefix = [0.]
        for pixel in row:
            prefix.append(prefix[-1] + _luma(pixel))
        for span in (width // 8, width // 4):
            means = [(right - left) / span for left, right in zip(prefix, prefix[span:])]
            for x in range(span, len(means) - span):
                dip = min(means[x - span], means[x + span]) - means[x]
                # Require support at the same scale and position.
                older, last = previous.get((span, x), (0, 0))
                deficit = max(deficit, min(older, last, dip))
                previous[span, x] = last, dip
    return {"luma_deficit": deficit, "failed": deficit > 7}


def pond_surface(body):
    """A low-chroma surface must still show depth, reflection or bed variation."""
    samples = [p for row in body for p in row]
    chroma = fmean(max(p) - min(p) for p in samples)
    spread = pstdev(map(_luma, samples))
    return {"chroma": chroma, "luma_sd": spread, "failed": chroma < 24 and spread < 4}


def pink_bank(bank):
    # Both red and blue above green, excluding warm earth and cool reflections.
    fraction = fmean(min(r, b) - g >= 5 for row in bank for r, g, b in row)
    return {"pink_fraction": fraction, "failed": fraction > .08}


def measure(view, path):
    with path.open("rb") as stream:
        if stream.readline().strip() != b"P6":
            raise ValueError("expected a native P6 capture")
        width, height = map(int, stream.readline().split())
        if not (128 <= width <= 8192 and 64 <= height <= 8192 and stream.readline().strip() == b"255"):
            raise ValueError("unsupported frame size or encoding")
        size = width * height * 3
        data = stream.read(size + 1)
        if len(data) != size:
            raise ValueError("unexpected frame length")

    def sample(left, top, right, bottom, drift=0):
        # Fixed 128 x 24 centres. Drift follows the diagonal right bank.
        rows = []
        for y in range(24):
            v = (y + .5) / 24
            base = width * int(height * (top + v * (bottom - top)))
            row = []
            for x in range(128):
                i = 3 * (base + int(width * (left + (x + .5) / 128 * (right - left) + v * drift)))
                row.append(data[i:i + 3])
            rows.append(row)
        return rows

    if view == "pond":
        return {"surface": pond_surface(sample(.70, .39, .73, .48, .043)),
                "bank": pink_bank(sample(.781, .48, .811, .55, .050))}
    if view == "grove":
        return {"day": daylight_hue(sample(.90, .01, .99, .08), sample(.90, .13, .99, .175))}
    if view == "night":
        return {"cloud": dark_cloud(sample(.71, .008, .86, .069))}
    results = {"cloud": dark_cloud(sample(.06, .02, .44, .19))}
    if view == "seam":
        results["seam"] = sunset_seam(sample(.40, .04, 1, .23))
    else:
        results["day"] = daylight_hue(sample(.45, .01, .98, .16), sample(.45, .32, .98, .39))
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("view", choices=("seam", "horizon", "grove", "night", "pond"),
                        help="grove at noon or night for the same grove at dusk/night")
    parser.add_argument("frames", type=Path, nargs="+")
    args = parser.parse_args()
    failed = False
    for frame in args.frames:
        checks = measure(args.view, frame)
        print(json.dumps({"frame": frame.name, **checks}))
        failed |= any(result["failed"] for result in checks.values())
    raise SystemExit(int(failed))
