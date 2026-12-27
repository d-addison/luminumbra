#!/usr/bin/env python3
"""Arranges every place with the C++ dump tool over many seeds and grounds and checks each result.

Usage: run_arrange_check.py DUMP_TOOL [--seeds N] [--places DIR]
The dump tool is `luminumbra_places_arrange_dump`. Exit status 0 when every arrangement passes
tools/places/check_places.py, 1 when any fails (every failure is listed with its place, seed and
ground), 2 when the tool or its input cannot be used. It also arranges the first seed twice and
fails when the two outputs differ, so a result that depends on anything but the seed is caught.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_places  # noqa: E402
import places_common as pc  # noqa: E402

GROUNDS = ("flat", "slope", "bowl")


def arrange(tool: Path, places_dir: Path, place_id: str, seed: int, ground: str) -> str:
    run = subprocess.run([str(tool), "--places", str(places_dir), "--place", place_id,
                          "--seed", str(seed), "--ground", ground],
                         capture_output=True, text=True, timeout=60, check=False)
    if run.returncode != 0:
        raise RuntimeError(f"dump tool failed for {place_id} seed {seed} {ground}: {run.stderr.strip()}")
    return run.stdout


def sweep(tool: Path, places_dir: Path, seeds: int, run=arrange) -> list[str]:
    limits = pc.load_limits(places_dir / "limits.json")
    failures: list[str] = []
    for place_id, place in sorted(pc.load_places(places_dir).items()):
        for ground in GROUNDS:
            for seed in range(1, seeds + 1):
                text = run(tool, places_dir, place_id, seed, ground)
                if seed == 1 and run(tool, places_dir, place_id, seed, ground) != text:
                    failures.append(f"{place_id} seed 1 {ground}: two runs differ")
                try:
                    found, _ = check_places.check(place, json.loads(text), limits)
                except (ValueError, KeyError) as error:
                    found = [f"unreadable arrangement: {error}"]
                failures.extend(f"{place_id} seed {seed} {ground}: {f}" for f in found)
    return failures


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("tool", type=Path)
    parser.add_argument("--seeds", type=int, default=40)
    parser.add_argument("--places", type=Path, default=pc.PLACES_DIR)
    args = parser.parse_args(argv)
    if not args.tool.is_file():
        print(f"run_arrange_check: no such tool: {args.tool}", file=sys.stderr)
        return 2
    try:
        failures = sweep(args.tool, args.places, args.seeds)
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        print(f"run_arrange_check: {error}", file=sys.stderr)
        return 2
    for failure in failures:
        print(f"FAIL {failure}", file=sys.stderr)
    print(f"run_arrange_check: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
