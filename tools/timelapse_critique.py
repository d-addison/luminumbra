#!/usr/bin/env python3
"""Deterministic pixel/manifest gates for native time-lapses (numpy and Pillow).

Usage: timelapse_critique.py analyze FRAMES_DIR [--strict] [--json OUT]
Light directions describe travel: true sun elevation is asin(-direction.y).
"""
import argparse
from contextlib import contextmanager
import json
import math
import os
from pathlib import Path
import stat
import sys

import numpy as np
from PIL import Image

T = {
    # Issue #1517: native setting/rising passages give -5/+2 ratios 0.16--0.39.
    "twilight_ratio_min": 0.40,
    "night_luma_min": 35.0,  # clear full-moon target 35--60; exclude overcast/rain
    "night_sun_max": -18.0,
    "moon_min": 0.9,
    "clear_cloud_max": 0.6,
    "ticks_per_minute": 1800.0,
    # Issue #1514: subsecond captures jump by tenths in wind/intensity.
    # These deliberately generous bounds allow unit changes over minutes,
    # and a quarter turn/minute, but reject frame-to-frame random weather.
    "wind_strength_rate": 1.0,
    "wind_direction_degrees_rate": 90.0,
    "cloud_coverage_rate": 0.5,
    "weather_intensity_rate": 1.0,
    "weather_percentile": 90,
    "weather_min_exceedances": 3,  # a single legitimate front cannot block
}
HARD_FLAGS = {"TWILIGHT_CLIFF", "CLEAR_MOON_NIGHT_UNDEREXPOSED", "WEATHER_CHURN"}
# Offline capture bounds: at most 10k frames, 16M pixels/frame, 1MiB/manifest.
MAX_FRAMES = 10000
MAX_PIXELS = 16777216
MAX_MANIFEST_BYTES = 1048576
MAX_DIRECTORY_ENTRIES = 4*MAX_FRAMES


def number(mapping, key, low=None, high=None):
    value = mapping[key]
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"{key}: expected a finite number")
    if not math.isfinite(value) or (low is not None and value < low) or (high is not None and value > high):
        raise ValueError(f"{key}: out of range")
    return value


def analyze_frame(a, manifest):
    """Pure numpy core; reject incomplete/invalid metadata rather than pass it."""
    a = np.asarray(a)
    if a.ndim != 3 or a.shape[2] != 3 or min(a.shape[:2]) < 1 or a.shape[0]*a.shape[1] > MAX_PIXELS:
        raise ValueError("expected nonempty HxWx3 RGB within the pixel bound")
    if a.dtype.kind not in "uif" or not np.isfinite(a).all() or a.min() < 0 or a.max() > 255:
        raise ValueError("RGB values must be finite and within 0..255")
    settings = manifest["render_settings"]
    tick = number(manifest, "simulation_tick", 0)
    if tick != int(tick):
        raise ValueError("simulation_tick must be integral")
    direction = [number(settings, f"sun_direction_{axis}", -1, 1) for axis in "xyz"]
    if not math.isclose(sum(v*v for v in direction), 1.0, abs_tol=0.01):
        raise ValueError("sun direction must be a unit vector")
    out = {"simulation_tick": tick,
           "sun_elevation": math.degrees(math.asin(-direction[1]))}
    for key in ("cloud_coverage", "wind_strength", "weather_intensity", "moon_illumination",
                "storm_intensity", "rain_intensity"):
        out[key] = number(settings, key, 0, 1)
    out["weather_type"] = number(settings, "weather_type", 0)
    wx = number(settings, "wind_direction_x", -1, 1)
    wz = number(settings, "wind_direction_z", -1, 1)
    if math.hypot(wx, wz) < 1e-6:
        raise ValueError("wind direction must be nonzero")
    out["wind_direction_degrees"] = math.degrees(math.atan2(wz, wx))
    # float64 arithmetic avoids uint8 overflow and frame-size-dependent sums.
    plane = 0.2126*a[..., 0] + 0.7152*a[..., 1] + 0.0722*a[..., 2]
    out["mean_luma"] = float(plane.mean())
    out["top_luma"] = float(plane[:max(1, int(len(a)*0.30))].mean())
    clear_moon = (out["sun_elevation"] < T["night_sun_max"]
                  and out["moon_illumination"] >= T["moon_min"]
                  and out["cloud_coverage"] < T["clear_cloud_max"]
                  and out["storm_intensity"] == 0 and out["rain_intensity"] == 0)
    out["flags"] = (["CLEAR_MOON_NIGHT_UNDEREXPOSED"]
                    if clear_moon and out["mean_luma"] < T["night_luma_min"] else [])
    return out


def twilight_crossings(frames):
    """Interpolate each monotonic passage through BOTH +2 and -5 degrees.

    Reversals share their turning frame; incomplete passages never join across
    a day/night reversal. Equal-elevation adjacent frames add no slope.
    """
    elevations = np.array([f["sun_elevation"] for f in frames])
    brightness = np.array([f["mean_luma"] for f in frames])
    start, previous = 0, 0
    passages = []

    def passage(first, last, direction):
        xs, ys = elevations[first:last+1], brightness[first:last+1]
        if direction < 0:
            xs, ys = xs[::-1], ys[::-1]
        if direction and xs[0] <= -5 and xs[-1] >= 2:
            low, high = float(np.interp(-5, xs, ys)), float(np.interp(2, xs, ys))
            passages.append({"direction": "setting" if direction < 0 else "rising",
                             "first_frame": first, "last_frame": last,
                             "luma_minus5": low, "luma_plus2": high,
                             "ratio": low/high if high > 0 else 0.0})

    for i in range(1, len(frames)):
        direction = int(np.sign(elevations[i] - elevations[i-1]))
        if direction and previous and direction != previous:
            passage(start, i-1, previous)
            start = i-1
        if direction:
            previous = direction
    passage(start, len(frames)-1, previous)
    return passages


def summarize(frames):
    """Summarize validated frame metrics in capture order; O(frame count)."""
    if not frames or len(frames) > MAX_FRAMES:
        raise ValueError("expected 1..10000 frames")
    crossings = twilight_crossings(frames)
    rates = {key: [] for key in ("wind_strength", "wind_direction_degrees", "cloud_coverage", "weather_intensity")}
    largest_drop = 0.0
    for before, after in zip(frames, frames[1:]):
        ticks = after["simulation_tick"] - before["simulation_tick"]
        if ticks <= 0:
            raise ValueError("simulation_tick must strictly increase in capture order")
        minutes = ticks/T["ticks_per_minute"]
        for key, values in rates.items():
            delta = abs(after[key] - before[key])
            if key == "wind_direction_degrees":
                delta = abs((after[key] - before[key] + 180) % 360 - 180)
            values.append(delta/minutes)
        e0, e1 = before["sun_elevation"], after["sun_elevation"]
        # A segment's linear interpolation has the same slope on any clipped
        # sub-span. Any overlap with (-18, 6) therefore uses the full-segment
        # slope; its sign makes a drop toward lower sun positive in both rising
        # and setting sequences.
        if e0 != e1 and max(e0, e1) > -18 and min(e0, e1) < 6:
            slope = (after["mean_luma"] - before["mean_luma"])/(e1-e0)
            largest_drop = max(largest_drop, slope)
    weather = {}
    for key, values in rates.items():
        bound = T[key + "_rate"]
        count = sum(value > bound for value in values)
        p90 = float(np.percentile(values, T["weather_percentile"])) if values else 0.0
        weather[key] = {"p90_per_minute": p90, "bound": bound, "exceedances": count,
                        "churn": p90 > bound and count >= T["weather_min_exceedances"]}
    flags = sorted({flag for frame in frames for flag in frame["flags"]})
    if any(c["ratio"] < T["twilight_ratio_min"] for c in crossings):
        flags.append("TWILIGHT_CLIFF")
    if any(value["churn"] for value in weather.values()):
        flags.append("WEATHER_CHURN")
    return {"n_frames": len(frames), "frames": frames, "twilight_crossings": crossings,
            "largest_twilight_drop_per_degree": largest_drop,
            "weather_rates": weather, "flags": sorted(flags)}


def analyze_frames(pairs):
    """Array/manifest iterable; keep scalar metrics, release each image promptly."""
    frames = []
    for a, manifest in pairs:
        if len(frames) >= MAX_FRAMES:
            raise ValueError("too many frames")
        frames.append(analyze_frame(a, manifest))
    return summarize(frames)


@contextmanager
def regular_file(path):
    """Open once, verify that same descriptor; refuse pipes without blocking."""
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    with os.fdopen(descriptor, "rb") as stream:
        if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
            raise ValueError(f"not a regular capture file: {path.name}")
        yield stream


def load_pairs(directory):
    # Bound ALL directory entries visited (including unrelated files). Pair
    # manifests and images before analysis so an orphan cannot silently pass.
    images, manifests = {}, set()
    with os.scandir(directory) as entries:
        for index, entry in enumerate(entries):
            if index >= MAX_DIRECTORY_ENTRIES:
                raise ValueError("too many directory entries")
            name = entry.name
            if not name.startswith("frame_"):
                continue
            if name.endswith(".ppm"):
                stem = name[:-4]
                images[stem] = directory/name
            elif name.endswith(".manifest.json"):
                stem = name[:-14]
                manifests.add(stem)
            else:
                continue
            if not stem[6:].isdigit():
                raise ValueError("frame names must have numeric indices")
            if len(images) > MAX_FRAMES or len(manifests) > MAX_FRAMES:
                raise ValueError("too many frames")
    if images.keys() != manifests:
        raise ValueError("each frame must have both an image and a manifest")
    # Numeric ordering supports both padded and unpadded capture indices.
    ordered = sorted(images, key=lambda stem: int(stem[6:]))
    if len({int(stem[6:]) for stem in ordered}) != len(ordered):
        raise ValueError("duplicate frame index")
    for stem in ordered:
        path = images[stem]
        with regular_file(path.with_suffix(".manifest.json")) as stream:
            data = stream.read(MAX_MANIFEST_BYTES + 1)
            if len(data) > MAX_MANIFEST_BYTES:
                raise ValueError("manifest exceeds byte bound")
            manifest = json.loads(data)
        with regular_file(path) as stream, Image.open(stream) as im:
            if im.width < 1 or im.height < 1 or im.width*im.height > MAX_PIXELS:
                raise ValueError("capture exceeds pixel bound")
            a = np.asarray(im.convert("RGB"))
        yield a, manifest


def md(report):
    lines = [f"# Time-lapse critique — {report['n_frames']} frames", "",
             "Flags: " + (", ".join(report["flags"]) or "none"), "",
             "| Passage | Luma +2 | Luma -5 | Ratio |", "|---|---:|---:|---:|"]
    for crossing in report["twilight_crossings"]:
        lines.append(f"| {crossing['direction']} | {crossing['luma_plus2']:.2f} | "
                     f"{crossing['luma_minus5']:.2f} | {crossing['ratio']:.3f} |")
    lines += ["", f"Largest twilight drop/degree: {report['largest_twilight_drop_per_degree']:.3f}", "",
              "| Weather metric | p90/minute | Bound |", "|---|---:|---:|"]
    for key, value in report["weather_rates"].items():
        lines.append(f"| {key} | {value['p90_per_minute']:.3f} | {value['bound']:.3f} |")
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["analyze"])
    parser.add_argument("frames_dir", type=Path)
    parser.add_argument("--strict", action="store_true")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args(argv)
    try:
        report = analyze_frames(load_pairs(args.frames_dir))
        payload = json.dumps(report, indent=2, allow_nan=False) + "\n"
        if args.json:
            args.json.write_text(payload, encoding="utf-8")
    except (OSError, ValueError, KeyError, TypeError, OverflowError) as error:
        print(f"Time-lapse critique error: {error}", file=sys.stderr)
        return 2
    print(md(report))
    return int(args.strict and bool(HARD_FLAGS.intersection(report["flags"])))


if __name__ == "__main__":
    sys.exit(main())
