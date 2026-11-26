#!/usr/bin/env python3
"""Check injected backdrop colour and same-frame lower-third geometry coverage.

Usage: check-isolation-backdrop.py <backdrop> <out_json> <expect_geometry> <ppm>...
Each PPM requires its producer's <ppm>.coverage.json sidecar. Unknown additive
fields are accepted; missing or incompatible geometry evidence refuses the gate.
"""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import stat
import sys

# Flat backdrop colours SkyboxPass writes (see enhanced_skybox.frag).
BACKDROPS = {
    "void": (5, 5, 5),
    "greenscreen": (0, 255, 0),
}

MIN_FILL = 0.95          # >= 95% of the sky region must match the backdrop
TOLERANCE = 18           # per-channel LSB tolerance (gamma/AA/quantization)
MIN_GEOMETRY = 0.05      # >= 5% of the lower region must have geometry coverage
MAX_EXTENT = 4096       # Same admission bound as the capture depth reader
MAX_COVERAGE_BYTES = 4096  # Summary only; no per-pixel JSON allocation


@contextmanager
def open_regular(path):
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0)
    descriptor = os.open(path, flags)
    try:
        if not stat.S_ISREG(os.fstat(descriptor).st_mode):
            raise ValueError("capture evidence must be a regular file")
        stream = os.fdopen(descriptor, "rb")
    except BaseException:
        os.close(descriptor)
        raise
    with stream:
        yield stream


def read_ppm(path):
    with open_regular(path) as stream:
        if stream.readline(128).strip() != b"P6":
            raise ValueError("not a binary P6 PPM")
        dimensions = stream.readline(128).split()
        if len(dimensions) != 2:
            raise ValueError("invalid PPM dimensions")
        width, height = map(int, dimensions)
        if not (0 < width <= MAX_EXTENT and 3 <= height <= MAX_EXTENT):
            raise ValueError("unsupported PPM extent")
        if stream.readline(128).strip() != b"255":
            raise ValueError("unsupported PPM maxval")
        size = width * height * 3
        pixels = stream.read(size + 1)
        if len(pixels) != size:
            raise ValueError("PPM payload size mismatch")
        return width, height, pixels


def geometry_fraction(path, width, height):
    with open_regular(str(path) + ".coverage.json") as stream:
        raw = stream.read(MAX_COVERAGE_BYTES + 1)
    if len(raw) > MAX_COVERAGE_BYTES:
        raise ValueError("coverage summary too large")
    evidence = json.loads(raw)
    if not isinstance(evidence, dict):
        raise ValueError("invalid coverage summary")
    if (evidence.get("schema") != "luminumbra.capture_coverage.v1" or
            evidence.get("classifier") != "reversed_z_depth_water" or
            evidence.get("file") != Path(path).name):
        raise ValueError("unsupported or mismatched coverage metadata")
    for field, expected in (("width", width), ("height", height)):
        if type(evidence.get(field)) is not int or evidence[field] != expected:
            raise ValueError("coverage extent mismatch")
    roi = evidence.get("geometry_roi")
    if not isinstance(roi, dict):
        raise ValueError("missing geometry ROI")
    expected_roi = {"x0": 0, "y0_from_top": 2 * height // 3,
                    "x1": width, "y1_from_top": height,
                    "pixels": width * (height - 2 * height // 3)}
    for field, expected in expected_roi.items():
        if type(roi.get(field)) is not int or roi[field] != expected:
            raise ValueError("coverage geometry ROI mismatch")
    covered = roi.get("covered_pixels")
    if type(covered) is not int or not 0 <= covered <= expected_roi["pixels"]:
        raise ValueError("invalid covered pixel count")
    return covered / expected_roi["pixels"]


def backdrop_fill(pixels, width, height, target):
    matched = 0
    red, green, blue = target
    count = width * (height // 3)
    # At most 4096 x 1365 colour samples; thresholds match the original gate.
    for offset in range(0, count * 3, 3):
        if (abs(pixels[offset] - red) <= TOLERANCE and
                abs(pixels[offset + 1] - green) <= TOLERANCE and
                abs(pixels[offset + 2] - blue) <= TOLERANCE):
            matched += 1
    return matched / count


def main():
    if len(sys.argv) < 5:
        print(__doc__, file=sys.stderr)
        return 2
    backdrop, out_json = sys.argv[1:3]
    expect_geometry = sys.argv[3].lower() in ("1", "true", "yes")
    ppms = sys.argv[4:]
    if backdrop not in BACKDROPS:
        print(f"isolation gate: unsupported backdrop '{backdrop}'", file=sys.stderr)
        return 2

    result = {
        "schema": "luminumbra.isolation_gate.v1",
        "backdrop": backdrop,
        "min_fill": MIN_FILL,
        "tolerance": TOLERANCE,
        "expect_geometry": expect_geometry,
        "frames": [],
        "passed": True,
        "failures": [],
    }
    for path in ppms:
        try:
            width, height, pixels = read_ppm(path)
            geom_frac = geometry_fraction(path, width, height)
            fill = backdrop_fill(pixels, width, height, BACKDROPS[backdrop])
        except (OSError, ValueError, RecursionError) as error:
            result["failures"].append(f"{path}: geometry evidence refused: {error}")
            continue
        result["frames"].append({
            "file": path,
            "sky_backdrop_fill": round(fill, 4),
            "geometry_frac": round(geom_frac, 4),
        })
        if fill < MIN_FILL:
            result["failures"].append(
                f"{path}: sky backdrop fill {fill:.3f} < {MIN_FILL} (backdrop override not applied)")
        if expect_geometry and geom_frac < MIN_GEOMETRY:
            result["failures"].append(
                f"{path}: isolated geometry layer absent (geometry_frac {geom_frac:.3f} < {MIN_GEOMETRY})")

    result["passed"] = not result["failures"]
    with open(out_json, "w", encoding="utf-8") as stream:
        json.dump(result, stream, indent=2)
    if not result["passed"]:
        print("ISOLATION GATE FAILED: " + "; ".join(result["failures"]), file=sys.stderr)
        return 1
    print(f"isolation gate passed: backdrop={backdrop} frames={len(ppms)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
