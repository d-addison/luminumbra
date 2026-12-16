#!/usr/bin/env python3
"""Render a sweep report and prepare native review commands without running them."""

import argparse
from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import shlex
import struct
import sys
import zlib


REGION_MM = 512_000  # World::kFarLodRegionSizeMeters
TILE = 24
CLASSES = ("steep_slope", "cave_mouth", "water_edge", "biome_border", "lod_seam")
BACKGROUND, VISITED, COVERAGE, TEXT = map(bytes.fromhex, ("111923", "244b65", "76def5", "101621"))
COLOURS = tuple(map(bytes.fromhex, ("f6d55c", "f28e2b", "d64045")))
# Three-by-five numerals, most significant row first.
DIGITS = ("75557", "26227", "71747", "71717", "55711", "74717", "74757", "71111", "75757", "75717")


def region(point):
    return point["x_mm"] // REGION_MM, point["z_mm"] // REGION_MM


def severity(finding):
    measured, threshold = finding["measured_mm"], finding["threshold_mm"]
    excess = threshold - measured if finding["check_id"] == "thin_roof" else abs(measured) - threshold
    if finding.get("no_ground_found") or excess >= 1000:
        return 2
    return int(excess >= 250)


def png_chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def heatmap(report):
    samples = Counter(region(sample) for category in report["classes"] for sample in category["samples"])
    findings = defaultdict(list)
    for finding in report["findings"]:
        findings[region(finding)].append(finding)
    xs, zs = zip((0, 0), *samples, *findings)
    left, top = min(xs), min(zs)
    columns, rows = max(xs) - left + 1, max(zs) - top + 1
    # +/-65,536 m plus far-tier probes. Refuse oversized input before allocation.
    if max(columns, rows) > 322:
        raise ValueError("map exceeds sweep extent and far horizon")
    width, height = columns * TILE, rows * TILE
    grid = bytes.fromhex("213142")
    row = (grid + BACKGROUND * (TILE - 1)) * columns
    image = [bytearray(row if y % TILE else grid * width) for y in range(height)]

    def fill(x, y, w, h, colour):
        for row in image[y:y + h]:
            row[x * 3:(x + w) * 3] = colour * w

    for rx, rz in samples.keys() | findings.keys() | {(0, 0)}:
        x, y = (rx - left) * TILE, (rz - top) * TILE
        group = findings.get((rx, rz))
        if (rx, rz) == (0, 0):
            fill(x, y, TILE, TILE, b"\xff\xff\xff")
        colour = VISITED if (rx, rz) in samples else BACKGROUND
        if group:
            colour = COLOURS[max(map(severity, group))]
        fill(x + 1, y + 1, TILE - 2, TILE - 2, colour)
        if (rx, rz) in samples:
            fill(x + 2, y + 2, min(20, samples[rx, rz]), 2, COVERAGE)
        if group:
            digits = str(len(group))
            scale = 2 if len(digits) <= 2 else 1
            start = x + (TILE - scale * (4 * len(digits) - 1)) // 2
            for index, digit in enumerate(digits):
                for line, bits in enumerate(DIGITS[int(digit)]):
                    for column in range(3):
                        if int(bits) & (4 >> column):
                            fill(start + scale * (index * 4 + column),
                                 y + (TILE - 5 * scale) // 2 + scale * line, scale, scale, TEXT)
            for category in {item["class"] for item in group}:
                fill(x + 2 + 4 * CLASSES.index(category), y + 19, 3, 3, TEXT)

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    compressor = zlib.compressobj()
    data = b"".join(compressor.compress(b"\0" + row) for row in image) + compressor.flush()
    return (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", header) +
            png_chunk(b"IDAT", data) + png_chunk(b"IEND", b""))


def write_captures(report, directory, preset, client):
    seed = report["options"]["seed"]
    if type(seed) is not int or not 0 <= seed <= 2147483615:
        raise ValueError("invalid sweep seed")
    directory.mkdir(parents=True, exist_ok=True)
    # The native save root must be absolute. Keep review worlds with the captures.
    save_root = directory.resolve() / "runtime"
    commands = []
    for index, finding in enumerate(report["findings"]):
        camera = finding["review_camera"]
        eye = camera["position_mm"]
        target = camera["target_mm"]
        if target != [finding["x_mm"], finding["y_mm"], finding["z_mm"]]:
            raise ValueError("camera target differs from finding")
        dx, dy, dz = (t - origin for t, origin in zip(target, eye, strict=True))
        if dx == dz == 0:
            raise ValueError("camera has no horizontal direction")
        path = directory / f"seed-{seed}-{index:05d}.json"
        scene = {
            "world_seed": seed,
            "preset_content_hash": report["preset_content_hash"],
            "camera": {
                "pos": [v / 1000 for v in eye],
                "yaw": math.degrees(math.atan2(dz, dx)),
                "pitch": math.degrees(math.atan2(dy, math.hypot(dx, dz))),
                "fov": camera["fov_deg"],
            },
            "time_of_day": 0.25,
            "weather": {"type": "none", "intensity": 0},
            "screenshot": path.with_suffix(".ppm").as_posix(),
        }
        path.write_bytes((json.dumps(scene, indent=2, allow_nan=False) + "\n").encode())
        commands.append(shlex.join([
            client.as_posix(), "--hidden-window", "--no-audio", "--no-ui", "--no-menu-backdrop",
            "--auto-create-world", "--auto-enter-world", "--save-root", save_root.as_posix(),
            "--preset-json", preset.as_posix(),
            "--scene-config", path.as_posix(),
        ]) + "\n")
    (directory / "commands.txt").write_bytes("".join(commands).encode())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("--heatmap", type=Path, help="write a regional severity PNG")
    parser.add_argument("--captures", type=Path, help="write scene configs and Bash commands here")
    parser.add_argument("--preset", type=Path, help="original sweep preset for native replay")
    parser.add_argument("--client", type=Path, default=Path("build/release/bin/luminumbra_client_app"))
    parser.add_argument("--fail-on-findings", action="store_true")
    args = parser.parse_args()
    if not (args.heatmap or args.captures or args.fail_on_findings):
        parser.error("select --heatmap, --captures or --fail-on-findings")
    if args.captures and not args.preset:
        parser.error("--captures requires --preset")
    try:
        report = json.loads(args.report.read_bytes())
        if report["schema"] != "luminumbra.world_anomaly_sweep.v1" or not isinstance(report["findings"], list):
            raise ValueError("expected a v1 sweep with a findings array")
        if args.heatmap:
            args.heatmap.write_bytes(heatmap(report))
        if args.captures:
            write_captures(report, args.captures, args.preset, args.client)
        if args.fail_on_findings and report["findings"]:
            print(f"Expected zero findings, got {len(report['findings'])}", file=sys.stderr)
            return 1
    except (KeyError, OSError, TypeError, ValueError, OverflowError) as error:
        parser.error(str(error))
    return 0


if __name__ == "__main__":
    sys.exit(main())
