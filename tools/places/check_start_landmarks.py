#!/usr/bin/env python3
"""Checks that every sampled start has one great landmark in sight, a walk of about 5 to 10 minutes away.

Usage: check_start_landmarks.py SAMPLES.json [--again SECOND.json] [--min-seeds N] [--min-starts N]
                                [--limits FILE]

SAMPLES.json is written by the region generator over many seeds and starts (one sample per
seed and start):
  {"schema": "luminumbra.start-landmark-samples.v1",
   "samples": [{"seed": 7, "start": {"x_mm": 0, "z_mm": 0},
                "landmark": {"id": "...", "x_mm": 1, "z_mm": 2, "relief_m": 180} or null,
                "in_sight": true, "path_length_m": 640.5}]}
`path_length_m` is the walkable path from the start to the foot of the landmark, null when no
path exists. The limits (path_min_m, path_max_m, relief_min_m) come from the `start_landmark`
block of data/common/places/limits.json, the file the other place tools use. This tool only
judges samples; it does not shape terrain or find landmarks. With --again the same samples
made a second time must be byte-for-byte the same data (determinism). Exit status 0 when every
sample passes, 1 when any fails (all failures are listed), 2 when an input cannot be read.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import places_common as pc  # noqa: E402

SCHEMA = "luminumbra.start-landmark-samples.v1"
DEFAULT_MIN_SEEDS = 100
DEFAULT_MIN_STARTS = 100


def _number(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _point(value) -> bool:
    return (isinstance(value, dict) and set(value) == {"x_mm", "z_mm"}
            and all(isinstance(value[k], int) and not isinstance(value[k], bool) for k in value))


def check_sample(sample, limits: dict) -> list[str]:
    """Returns what is wrong with one sample, empty when it passes."""
    if not isinstance(sample, dict):
        return ["sample is not an object"]
    if not (isinstance(sample.get("seed"), int) and not isinstance(sample.get("seed"), bool)):
        return ["sample has no integer seed"]
    if not _point(sample.get("start")):
        return ["start must be {x_mm, z_mm} in whole millimetres"]
    rule = limits["start_landmark"]
    found: list[str] = []
    landmark = sample.get("landmark")
    if landmark is None:
        return ["no great landmark for this start"]
    if not (isinstance(landmark, dict) and isinstance(landmark.get("id"), str) and landmark["id"]
            and _point({k: landmark.get(k) for k in ("x_mm", "z_mm")}) and _number(landmark.get("relief_m"))):
        return ["landmark needs id, x_mm, z_mm and relief_m"]
    if landmark["relief_m"] < rule["relief_min_m"]:
        found.append(f"landmark {landmark['id']} rises {landmark['relief_m']} m, "
                     f"less than the {rule['relief_min_m']} m a great landmark needs")
    if sample.get("in_sight") is not True:
        found.append(f"landmark {landmark['id']} is not in sight from the start")
    length = sample.get("path_length_m")
    if length is None:
        found.append(f"no walkable path to landmark {landmark['id']}")
    elif not _number(length) or length <= 0:
        found.append(f"path length {length!r} is not a positive number")
    else:
        straight = math.hypot(landmark["x_mm"] - sample["start"]["x_mm"],
                              landmark["z_mm"] - sample["start"]["z_mm"]) / 1000.0
        if length + 0.001 < straight:
            found.append(f"path of {length} m is shorter than the straight line of {straight:.1f} m")
        if length < rule["path_min_m"]:
            found.append(f"path of {length} m is shorter than {rule['path_min_m']} m")
        if length > rule["path_max_m"]:
            found.append(f"path of {length} m is longer than {rule['path_max_m']} m")
    return found


def check(samples_doc, limits: dict, min_seeds: int = DEFAULT_MIN_SEEDS,
          min_starts: int = DEFAULT_MIN_STARTS) -> tuple[list[str], dict]:
    """Returns (failures, summary) for a whole samples document."""
    if not isinstance(samples_doc, dict) or samples_doc.get("schema") != SCHEMA:
        return [f"schema must be {SCHEMA}"], {}
    samples = samples_doc.get("samples")
    if not isinstance(samples, list) or not samples:
        return ["samples must be a non-empty list"], {}
    failures: list[str] = []
    seen: set[tuple] = set()
    seeds: set[int] = set()
    starts: set[tuple] = set()
    lengths: list[float] = []
    for index, sample in enumerate(samples):
        found = check_sample(sample, limits)
        label = f"sample {index}"
        if isinstance(sample, dict) and isinstance(sample.get("seed"), int):
            label += f" (seed {sample['seed']}"
            if _point(sample.get("start")):
                label += f", start {sample['start']['x_mm']},{sample['start']['z_mm']}"
            label += ")"
        failures.extend(f"{label}: {f}" for f in found)
        if found and not (isinstance(sample, dict) and _point(sample.get("start"))):
            continue
        key = (sample["seed"], sample["start"]["x_mm"], sample["start"]["z_mm"])
        if key in seen:
            failures.append(f"{label}: the same seed and start appear twice")
        seen.add(key)
        seeds.add(sample["seed"])
        starts.add(key[1:])
        if _number(sample.get("path_length_m")):
            lengths.append(sample["path_length_m"])
    if len(seeds) < min_seeds:
        failures.append(f"only {len(seeds)} distinct seeds sampled, at least {min_seeds} needed")
    if len(starts) < min_starts:
        failures.append(f"only {len(starts)} distinct starts sampled, at least {min_starts} needed")
    lengths.sort()
    summary = {"samples": len(samples), "seeds": len(seeds), "starts": len(starts)}
    if lengths:
        summary.update(path_min_m=lengths[0], path_median_m=lengths[len(lengths) // 2], path_max_m=lengths[-1])
    return failures, summary


def _load(path: Path):
    with open(path, "rb") as handle:
        return json.loads(handle.read().decode("utf-8"))


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("samples", type=Path)
    parser.add_argument("--again", type=Path, help="the same samples made a second time")
    parser.add_argument("--min-seeds", type=int, default=DEFAULT_MIN_SEEDS)
    parser.add_argument("--min-starts", type=int, default=DEFAULT_MIN_STARTS)
    parser.add_argument("--limits", type=Path, default=pc.LIMITS_PATH)
    args = parser.parse_args(argv)
    try:
        limits = pc.load_limits(args.limits)
        doc = _load(args.samples)
        second = _load(args.again) if args.again else None
    except (OSError, ValueError) as error:
        print(f"check_start_landmarks: {error}", file=sys.stderr)
        return 2
    failures, summary = check(doc, limits, args.min_seeds, args.min_starts)
    if second is not None and second != doc:
        failures.append("the second sampling differs from the first: the result is not deterministic")
    for line in failures:
        print(line)
    print(f"check_start_landmarks: {len(failures)} failures; {summary}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
