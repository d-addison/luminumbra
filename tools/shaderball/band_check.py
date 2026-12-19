#!/usr/bin/env python3
"""Shader-ball capture reader, finish-class band check and heatmap overlays (standard library only).

The native capture writes, per sample, a planes file (the production G-buffer material values of
the covered pixels) and one lit frame per lighting rig, plus a manifest. This tool measures the
planes with the same statistics the kit finish validator uses, compares them with the finish-class
bands in tools/blender/kit_finish.json, checks that the capture agrees with the Blender preset
recipe that produced it, and writes albedo, roughness, luminance and exposure heatmaps.

Exit status 0 means every captured finish is inside its class bands and the capture is complete.
"""

from __future__ import annotations

import argparse
from array import array
import hashlib
import json
import math
from pathlib import Path
import struct
import sys
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TABLE_PATH = ROOT / "tools/blender/kit_finish.json"
PRESETS_PATH = ROOT / "tools/blender/kit_finish_presets.json"
RIGS_PATH = HERE / "rigs.json"

MANIFEST_SCHEMA = "luminumbra.shaderball.manifest.v1"
MAGIC = b"LUMSBP1\n"
LUMA = (0.2126, 0.7152, 0.0722)
SHAPES = ("ball", "cloth")
# G-buffer albedo and roughness are 8-bit; metallic is half float.
TOL_BYTE = 1.0 / 255.0
TOL_METAL = 2e-3
# Limit keys this tool evaluates. Anything else is reported as unchecked, never ignored silently.
CHECKED_KEYS = frozenset({
    "metallic_max", "metallic_texture_p99_max", "roughness_median_min", "roughness_p5_min",
    "luminance_min", "luminance_max", "luminance_when_metallic_above", "forbid", "specular_max"})
FIXTURE_REQUIRED_CATEGORIES = frozenset({"metallic", "roughness", "luminance"})
MAX_PIXELS = 4096 * 4096


class CaptureError(ValueError):
    pass


def require(ok, message):
    if not ok:
        raise CaptureError(message)


# ---------------------------------------------------------------- planes file

def write_planes(path, width, height, coverage, albedo, roughness, metallic, emissive):
    """Write one planes file. Rows run bottom first, as the renderer reads them."""
    count = width * height
    require(len(coverage) == count and len(albedo) == 3 * count and len(roughness) == count
            and len(metallic) == count and len(emissive) == 3 * count, "plane sizes disagree")
    out = bytearray(MAGIC + struct.pack("<II", width, height))
    out += bytes(coverage)
    for plane in (albedo, roughness, metallic, emissive):
        out += array("f", plane).tobytes() if sys.byteorder == "little" else b"".join(
            struct.pack("<f", v) for v in plane)
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_bytes(bytes(out))


def read_planes(path):
    data = Path(path).read_bytes()
    require(data[:8] == MAGIC, "not a shader-ball planes file")
    width, height = struct.unpack_from("<II", data, 8)
    require(0 < width * height <= MAX_PIXELS, "implausible plane size")
    count = width * height
    expected = 16 + count + 4 * (3 * count + count + count + 3 * count)
    require(len(data) == expected, "planes file has the wrong length")
    offset = 16
    coverage = data[offset:offset + count]
    offset += count

    def floats(n):
        nonlocal offset
        values = array("f")
        values.frombytes(data[offset:offset + 4 * n])
        if sys.byteorder != "little":
            values.byteswap()
        offset += 4 * n
        return values

    albedo, roughness, metallic, emissive = floats(3 * count), floats(count), floats(count), floats(3 * count)
    require(all(math.isfinite(v) for v in albedo + roughness + metallic + emissive), "non-finite plane value")
    return {"width": width, "height": height, "coverage": coverage, "albedo": albedo,
            "roughness": roughness, "metallic": metallic, "emissive": emissive}


def read_ppm(path):
    data = Path(path).read_bytes()
    parts = data.split(b"\n", 3)
    require(len(parts) == 4 and parts[0] == b"P6" and parts[3] is not None, "expected a binary P6 frame")
    width, height = (int(v) for v in parts[1].split())
    require(parts[2] == b"255" and 0 < width * height <= MAX_PIXELS, "unsupported frame header")
    require(len(parts[3]) == width * height * 3, "frame has the wrong length")
    return width, height, parts[3]


# ---------------------------------------------------------------- measurement

def luma(r, g, b):
    return LUMA[0] * r + LUMA[1] * g + LUMA[2] * b


def rank(values, rank_1based):
    return values[min(len(values), max(1, rank_1based)) - 1]


def measure(planes):
    """Statistics of the covered pixels, defined exactly as the kit finish validator defines them."""
    covered = [i for i, c in enumerate(planes["coverage"]) if c]
    require(covered, "sample has no covered pixels")
    a, rough, metal = planes["albedo"], planes["roughness"], planes["metallic"]
    lumas = [luma(a[3 * i], a[3 * i + 1], a[3 * i + 2]) for i in covered]
    roughness = sorted(rough[i] for i in covered)
    metallic = sorted(metal[i] for i in covered)
    n = len(covered)
    return {
        "pixels": n,
        "luma_min": min(lumas), "luma_max": max(lumas), "luma_mean": sum(lumas) / n,
        "roughness_min": roughness[0], "roughness_max": roughness[-1],
        "roughness_p5": rank(roughness, (5 * n + 99) // 100),
        "roughness_median": (rank(roughness, (n + 1) // 2) + rank(roughness, n // 2 + 1)) / 2,
        "metallic_max": metallic[-1], "metallic_p99": rank(metallic, (99 * n + 99) // 100),
        "emissive_max": max(planes["emissive"][3 * i + c] for i in covered for c in range(3)),
        "covered": covered, "lumas": lumas,
    }


def evaluate(limits, planes, m=None):
    """Return (violations, unchecked). A violation is (category, message)."""
    m = measure(planes) if m is None else m
    violations = []
    if "metallic_max" in limits and m["metallic_max"] > limits["metallic_max"] + TOL_METAL:
        violations.append(("metallic", f"metallic {m['metallic_max']:.3f} above {limits['metallic_max']}"))
    if "metallic_texture_p99_max" in limits and m["metallic_p99"] > limits["metallic_texture_p99_max"] + TOL_METAL:
        violations.append(("metallic", f"metallic p99 {m['metallic_p99']:.3f} above {limits['metallic_texture_p99_max']}"))
    if "roughness_median_min" in limits and m["roughness_median"] + TOL_BYTE < limits["roughness_median_min"]:
        violations.append(("roughness", f"roughness median {m['roughness_median']:.3f} below {limits['roughness_median_min']}"))
    if "roughness_p5_min" in limits and m["roughness_p5"] + TOL_BYTE < limits["roughness_p5_min"]:
        violations.append(("roughness", f"roughness p5 {m['roughness_p5']:.3f} below {limits['roughness_p5_min']}"))
    if "luminance_min" in limits:
        low, high = limits["luminance_min"], limits.get("luminance_max", 1.0)
        gate = limits.get("luminance_when_metallic_above")
        metal = planes["metallic"]
        checked = [lm for i, lm in zip(m["covered"], m["lumas"]) if gate is None or metal[i] > gate]
        if checked and min(checked) + TOL_BYTE < low:
            violations.append(("luminance", f"albedo luminance {min(checked):.3f} below {low}"))
        if checked and max(checked) > high + TOL_BYTE:
            violations.append(("luminance", f"albedo luminance {max(checked):.3f} above {high}"))
    unchecked = sorted(set(limits) - CHECKED_KEYS)
    return violations, unchecked


def expected_measure(entry, shape):
    """Analytic values of a preset recipe: what a faithful capture must measure."""
    if shape == "ball":
        b = entry["ball"]
        v = luma(*b["base_color"])
        return {"luma": (v, v), "roughness": (b["roughness"], b["roughness"]),
                "metallic": (b["metallic"], b["metallic"])}
    c = entry["cloth"]
    la = luma(*c["base_a"])
    lb = luma(*c["base_b"])
    return {"luma": (min(la, lb), max(la, lb)),
            "roughness": (c["roughness_lo"], c["roughness_hi"]),
            "metallic": (c["metallic_lo"], c["metallic_hi"])}


def compare_with_recipe(entry, shape, planes, m):
    """The capture must reproduce the recipe the Blender preset uses (engine and preview agree)."""
    want = expected_measure(entry, shape)
    metal = [planes["metallic"][i] for i in m["covered"]]
    got = {"luma": (m["luma_min"], m["luma_max"]), "roughness": (m["roughness_min"], m["roughness_max"]),
           "metallic": (min(metal), max(metal))}
    tolerance = {"luma": 3 * TOL_BYTE, "roughness": 2 * TOL_BYTE, "metallic": 2 * TOL_METAL}
    problems = []
    for key in want:
        for end, label in ((0, "low"), (1, "high")):
            if abs(got[key][end] - want[key][end]) > tolerance[key]:
                problems.append(f"{key} {label} end measured {got[key][end]:.4f}, recipe says {want[key][end]:.4f}")
    return problems


# ---------------------------------------------------------------- overlays

def png_bytes(width, height, rgb_rows_top_first):
    raw = b"".join(b"\x00" + bytes(row) for row in rgb_rows_top_first)

    def chunk(name, payload):
        body = name + payload
        return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def srgb_byte(linear):
    v = min(1.0, max(0.0, linear))
    v = 12.92 * v if v <= 0.0031308 else 1.055 * v ** (1 / 2.4) - 0.055
    return int(round(v * 255))


def tint(base, color, amount):
    return [round(b * (1 - amount) + c * amount) for b, c in zip(base, color)]


def overlay_images(limits, planes, m):
    """Per-pixel bytes (bottom row first) for the albedo, roughness and luminance overlays."""
    w, h = planes["width"], planes["height"]
    n = w * h
    albedo, rough, metal = planes["albedo"], planes["roughness"], planes["metallic"]
    low = limits.get("luminance_min")
    high = limits.get("luminance_max", 1.0)
    gate = limits.get("luminance_when_metallic_above")
    r_floor = limits.get("roughness_p5_min")
    out = {"albedo": bytearray(3 * n), "roughness": bytearray(3 * n), "luminance": bytearray(3 * n)}
    for i in range(n):
        if not planes["coverage"][i]:
            continue
        rgb = [srgb_byte(albedo[3 * i + c]) for c in range(3)]
        lm = luma(albedo[3 * i], albedo[3 * i + 1], albedo[3 * i + 2])
        gated = low is not None and (gate is None or metal[i] > gate)
        below = gated and lm + TOL_BYTE < low
        above = gated and lm > high + TOL_BYTE
        gray = round(255 * min(1.0, max(0.0, rough[i])))
        rough_bad = r_floor is not None and rough[i] + TOL_BYTE < r_floor
        ramp = [srgb_byte(lm)] * 3
        out["albedo"][3 * i:3 * i + 3] = bytes(tint(rgb, (255, 0, 0), 0.65) if below or above else rgb)
        out["roughness"][3 * i:3 * i + 3] = bytes(tint([gray] * 3, (255, 0, 0), 0.65) if rough_bad else [gray] * 3)
        out["luminance"][3 * i:3 * i + 3] = bytes((tint(ramp, (0, 64, 255), 0.7) if below
                                                    else tint(ramp, (255, 0, 0), 0.7) if above else ramp))
    return out


def exposure_image(width, height, coverage, pixels):
    """Crushed (blue) and blown (red) lit pixels; everything else keeps the lit colour."""
    out = bytearray(pixels)
    stats = {"crushed": 0, "blown": 0, "covered": 0, "lit_mean": 0.0}
    for i in range(width * height):
        if not coverage[i]:
            continue
        stats["covered"] += 1
        px = pixels[3 * i:3 * i + 3]
        stats["lit_mean"] += luma(*((v / 255.0) ** 2.2 for v in px))
        if max(px) <= 2:
            stats["crushed"] += 1
            out[3 * i:3 * i + 3] = bytes(tint(px, (0, 64, 255), 0.7))
        elif min(px) >= 253:
            stats["blown"] += 1
            out[3 * i:3 * i + 3] = bytes(tint(px, (255, 0, 0), 0.7))
    stats["lit_mean"] /= max(1, stats["covered"])
    return out, stats


def write_png(path, width, height, bottom_first):
    rows = [bottom_first[3 * width * y:3 * width * (y + 1)] for y in range(height - 1, -1, -1)]
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_bytes(png_bytes(width, height, rows))


# ---------------------------------------------------------------- verification

def load_json(path):
    return json.loads(Path(path).read_bytes())


def close(a, b, tol=1e-9):
    if isinstance(a, (list, tuple)) or isinstance(b, (list, tuple)):
        return len(a) == len(b) and all(close(x, y, tol) for x, y in zip(a, b))
    return abs(a - b) <= tol


def expected_material(entry, shape):
    if shape == "ball":
        return {"base_color": entry["ball"]["base_color"], "metallic": entry["ball"]["metallic"],
                "roughness": entry["ball"]["roughness"]}
    return {"cloth": entry["cloth"]}


def verify(capture, table=None, presets=None, rigs=None, overlay_dir=None):
    """Check a capture directory. Returns a report dict; report['ok'] is the verdict."""
    capture = Path(capture)
    table = load_json(TABLE_PATH) if table is None else table
    presets = load_json(PRESETS_PATH) if presets is None else presets
    rigs = load_json(RIGS_PATH) if rigs is None else rigs
    problems, samples_report = [], []
    manifest = load_json(capture / "manifest.json")
    if manifest.get("schema") != MANIFEST_SCHEMA:
        raise CaptureError("unknown manifest schema")

    # Rigs: exactly the pinned set; each captured, or pending for its declared reason.
    pinned = {r["id"]: r for r in rigs["rigs"]}
    listed = {r["id"]: r for r in manifest["rigs"]}
    if set(pinned) != set(listed):
        problems.append(f"rig set {sorted(listed)} differs from the pinned {sorted(pinned)}")
    for rid, rig in pinned.items():
        entry = listed.get(rid)
        if entry is None:
            continue
        want = "pending" if "pending" in rig else "captured"
        if entry.get("status") != want:
            problems.append(f"rig {rid} is {entry.get('status')}, expected {want}")
        elif want == "pending" and entry.get("requires") != rig["pending"]["requires"]:
            problems.append(f"rig {rid} pending reason changed")

    # Classes: every table class has a ball and a cloth sample.
    by_id = {s["id"]: s for s in manifest["samples"]}
    if set(table["classes"]) != set(presets["classes"]):
        problems.append("preset library and finish table list different classes")
    for name in sorted(table["classes"]):
        for shape in SHAPES:
            sid = f"{name}.{shape}"
            sample = by_id.get(sid)
            entry = presets["classes"].get(name)
            if sample is None or entry is None:
                problems.append(f"{sid}: missing from the capture")
                continue
            if entry.get("capture") == "pending":
                if sample.get("status") != "pending":
                    problems.append(f"{sid}: declared pending by the preset but captured")
                samples_report.append({"id": sid, "status": "pending", "reason": entry["pending_reason"]})
                continue
            if sample.get("status") != "captured":
                problems.append(f"{sid}: not captured ({sample.get('status')})")
                continue
            if sample.get("kind") != "class" or not sample.get("repeat_identical", False):
                problems.append(f"{sid}: capture is not a deterministic class sample")
            want = expected_material(entry, shape)
            for key, value in want.items():
                if key == "cloth":
                    ok = set(sample["material"].get("cloth", {})) == set(value) and all(
                        close(sample["material"]["cloth"][k], value[k]) for k in value)
                else:
                    ok = key in sample["material"] and close(sample["material"][key], value)
                if not ok:
                    problems.append(f"{sid}: engine {key} differs from the Blender preset")
            report = check_sample(capture, sample, table["classes"][name], entry, shape, rigs, overlay_dir, problems)
            samples_report.append(report)

    # Other samples: emissive markers and deliberate out-of-band fixtures.
    for sample in manifest["samples"]:
        if sample.get("kind") == "class":
            continue
        limits = table["classes"][sample["finish_class"]]
        planes = read_planes(capture / sample["planes"])
        m = measure(planes)
        violations, _ = evaluate(limits, planes, m)
        if sample["kind"] == "fixture":
            seen = {category for category, _ in violations}
            missing = FIXTURE_REQUIRED_CATEGORIES - seen
            if missing:
                problems.append(f"{sample['id']}: out-of-band fixture not detected for {sorted(missing)}; "
                                "the band check is blind")
            samples_report.append({"id": sample["id"], "status": "fixture", "detected": sorted(seen)})
        elif sample["kind"] == "emissive":
            if violations:
                problems.append(f"{sample['id']}: " + "; ".join(msg for _, msg in violations))
            if m["emissive_max"] <= 0:
                problems.append(f"{sample['id']}: emissive plane is empty")
            for rig in rigs["rigs"]:
                if rig.get("emissive_sample") and "pending" not in rig:
                    width, height, pixels = read_ppm(capture / sample["frames"][rig["id"]])
                    _, stats = exposure_image(width, height, planes["coverage"], pixels)
                    if stats["lit_mean"] < rigs["expectations"]["emissive_min_mean_lit"]:
                        problems.append(f"{sample['id']}: emissive not visible in {rig['id']} "
                                        f"(mean lit {stats['lit_mean']:.4f})")
            samples_report.append({"id": sample["id"], "status": "emissive"})
        else:
            problems.append(f"{sample['id']}: unknown sample kind {sample['kind']}")
    return {"ok": not problems, "problems": problems, "samples": samples_report}


def check_sample(capture, sample, limits, entry, shape, rigs, overlay_dir, problems):
    sid = sample["id"]
    planes = read_planes(capture / sample["planes"])
    m = measure(planes)
    violations, unchecked = evaluate(limits, planes, m)
    for _, message in violations:
        problems.append(f"{sid}: {message}")
    for message in compare_with_recipe(entry, shape, planes, m):
        problems.append(f"{sid}: capture disagrees with the preset recipe: {message}")
    report = {"id": sid, "status": "captured", "violations": [msg for _, msg in violations],
              "unchecked_limits": unchecked,
              "measure": {k: v for k, v in m.items() if k not in ("covered", "lumas")}, "rigs": {}}
    for rig in rigs["rigs"]:
        if "pending" in rig:
            continue
        frame = sample["frames"].get(rig["id"])
        if frame is None or not (capture / frame).is_file():
            problems.append(f"{sid}: missing frame for rig {rig['id']}")
            continue
        width, height, pixels = read_ppm(capture / frame)
        if (width, height) != (planes["width"], planes["height"]):
            problems.append(f"{sid}: frame size differs from the planes")
            continue
        image, stats = exposure_image(width, height, planes["coverage"], pixels)
        report["rigs"][rig["id"]] = {"sha256": hashlib.sha256((capture / frame).read_bytes()).hexdigest(),
                                     "crushed": stats["crushed"], "blown": stats["blown"],
                                     "lit_mean": round(stats["lit_mean"], 6)}
        if overlay_dir:
            write_png(Path(overlay_dir) / f"{sid}.exposure.{rig['id']}.png", width, height, image)
    if overlay_dir:
        for kind, image in overlay_images(limits, planes, m).items():
            write_png(Path(overlay_dir) / f"{sid}.{kind}.png", planes["width"], planes["height"], image)
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", help="capture directory holding manifest.json")
    parser.add_argument("--overlays", help="directory for heatmap PNGs (default: <capture>/overlays)")
    parser.add_argument("--no-overlays", action="store_true")
    args = parser.parse_args(argv)
    capture = Path(args.capture)
    overlay = None if args.no_overlays else (args.overlays or capture / "overlays")
    try:
        report = verify(capture, overlay_dir=overlay)
    except (CaptureError, OSError, KeyError, json.JSONDecodeError) as error:
        print(f"shaderball band check: unreadable capture: {error}", file=sys.stderr)
        return 2
    (capture / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    for problem in report["problems"]:
        print("FAIL " + problem)
    print(f"shaderball band check: {len(report['samples'])} samples, "
          f"{'OK' if report['ok'] else str(len(report['problems'])) + ' problems'}")
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
