#!/usr/bin/env python3
"""Measure repetition in a square kilometre of world placements without rendering."""

import argparse
from collections import defaultdict
from itertools import combinations
import json
import math
from pathlib import Path
import statistics


SIDE_M = 1000
CELL_M = 200
YAW_DEG = 30
MIN_SPACING_M = 5
CLUSTER_RADIUS_M = 500
MIN_DENSITY_CV = 0.15


def nearest_distance(points):
    """Minimum identical-neighbour distance for one part and yaw bucket."""
    if len(points) < 2:
        return None
    ordered = sorted(points)
    best = math.inf
    for i, (x, z) in enumerate(ordered):
        for j in range(i + 1, len(ordered)):
            other_x, other_z = ordered[j]
            if other_x - x >= best:
                break
            best = min(best, math.hypot(other_x - x, other_z - z))
    return best


def duplicate_clusters(clusters):
    """Match translated layouts, preserving multiplicity, relative positions and facing."""
    by_layout = defaultdict(list)
    for name, members in sorted(clusters.items()):
        if len(members) < 2:
            raise ValueError(f"cluster {name} needs at least two placements")
        left = min(x for x, _, _ in members)
        top = min(z for _, z, _ in members)
        layout = tuple(sorted((key, round(x - left, 2), round(z - top, 2))
                              for x, z, key in members))
        by_layout[layout].append((name, left, top))
    pairs = []
    for copies in by_layout.values():
        for (a, x, z), (b, other_x, other_z) in combinations(copies, 2):
            distance = math.hypot(x - other_x, z - other_z)
            if distance <= CLUSTER_RADIUS_M:
                pairs.append({"clusters": [a, b], "distance_m": distance})
    return pairs


def analyze(fixture):
    if not isinstance(fixture, dict) or fixture.get("side_m") != SIDE_M:
        raise ValueError(f"expected a {SIDE_M} m square")
    rows = fixture.get("placements")
    if not isinstance(rows, list) or not rows:
        raise ValueError("expected nonempty placements")

    groups = defaultdict(list)
    clusters = defaultdict(list)
    width = SIDE_M // CELL_M
    counts = [0] * (width * width)
    for i, row in enumerate(rows):
        if not isinstance(row, dict):
            raise ValueError(f"invalid placement at index {i}")
        part = row.get("part")
        cluster = row.get("cluster")
        x, z, yaw = (row.get(field) for field in ("x", "z", "yaw_deg"))
        if (not isinstance(part, str) or not part.strip()
                or ("cluster" in row and (not isinstance(cluster, str) or not cluster.strip()))
                or not all(type(v) in (int, float) and math.isfinite(v) for v in (x, z, yaw))
                or not (0 <= x < SIDE_M and 0 <= z < SIDE_M)):
            raise ValueError(f"invalid placement at index {i}")
        key = (part, int(yaw % 360 // YAW_DEG))
        groups[key].append((x, z))
        if cluster:
            clusters[cluster].append((x, z, key))
        counts[int(z // CELL_M) * width + int(x // CELL_M)] += 1

    nearest = [{"part": part, "yaw_bucket_deg": bucket * YAW_DEG, "count": len(points),
                "nearest_m": nearest_distance(points)}
               for (part, bucket), points in sorted(groups.items())]
    duplicates = duplicate_clusters(clusters)
    # Equal areas make the count CV identical to the density CV. Include empty cells.
    density_cv = statistics.pstdev(counts) / statistics.mean(counts)
    flags = []
    if any(r["nearest_m"] is not None and r["nearest_m"] < MIN_SPACING_M for r in nearest):
        flags.append("TIGHT_IDENTICAL_PLACEMENT")
    if duplicates:
        flags.append("DUPLICATE_CLUSTER")
    if density_cv < MIN_DENSITY_CV:
        flags.append("UNIFORM_DENSITY")
    return {
        "side_m": SIDE_M, "cell_m": CELL_M, "yaw_step_deg": YAW_DEG,
        "thresholds": {"min_spacing_m": MIN_SPACING_M, "cluster_radius_m": CLUSTER_RADIUS_M,
                       "min_density_cv": MIN_DENSITY_CV},
        "metrics": {"nearest": nearest, "duplicate_clusters": duplicates,
                    "cell_counts": counts, "density_cv": density_cv},
        "flags": flags, "passed": not flags,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--strict", action="store_true", help="fail on any repetition flag")
    args = parser.parse_args()
    try:
        report = analyze(json.loads(args.fixture.read_text(encoding="utf-8")))
    except (OSError, ValueError, OverflowError) as error:
        parser.error(str(error))
    print(json.dumps(report, sort_keys=True, indent=2, allow_nan=False))
    return 1 if args.strict and report["flags"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
