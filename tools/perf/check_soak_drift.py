#!/usr/bin/env python3
"""Report traversal drift against the owner-approved default tolerances.

No engine is launched. Report-only exits 0 even with findings; --enforce opts into
exit 1 for findings. Invalid input exits 2. Missing/short series never fail a run.
Percentiles use nearest rank: sorted_values[ceil(p * count) - 1].
"""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import stat
import statistics
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gl_renderer import require_hardware_gl_renderer

# Owner-approved defaults (#1422). Changing these requires explicit owner approval.
APPROVED_DEFAULTS = {
    "frame_p50_pct": 5, "frame_p99_pct": 10, "memory_pct": 5, "heap_pct": 5,
    "quarantine_abs": 8, "residency_pct": 10, "monotonic_fraction": 0.8,
    "settle_fraction": 0.10, "buckets": 10,
}
# Each input is bounded to 256 MiB before parsing; all scans are input-sized.
MAX_INPUT_BYTES = 256 * 1024 * 1024
ABS_FLOORS = {"frame": 0.25, "memory": 16 * 1024**2, "heap": 64 * 1024**2,
              "residency": 8}
SIDECAR_KINDS = {"heap_private_bytes": "level", "heap_working_set_bytes": "level",
                 "heap_peak_working_set_bytes": "high_water", "gpu_memory_bytes": "level",
                 "chunk_geometry_quarantine": "level"}
COUNTS = ("wanted", "covering", "settled", "pending", "building", "ready")
MEMORY = ("cpu_bytes", "gpu_bytes", "total_bytes", "peak_bytes")
FAR_COUNT_NAMES = tuple(f"far.tier{tier}.{field}" for tier in range(1, 6) for field in COUNTS)
FAR_MEMORY_NAMES = tuple(f"far.tier{tier}.memory.{field}"
                         for tier in range(1, 6) for field in MEMORY)


class InvalidInput(ValueError):
    pass


def reject_duplicates(pairs: list) -> dict:
    result = {}
    for key, value in pairs:
        if key in result:
            raise InvalidInput(f"duplicate JSON key {key!r}")
        result[key] = value
    return result


def reject_constant(name: str) -> None:
    raise InvalidInput(f"non-finite constant {name}")


def read_bounded(path: Path) -> str:
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0)
    descriptor = os.open(path, flags)
    with os.fdopen(descriptor, "rb") as handle:
        status = os.fstat(handle.fileno())
        if not stat.S_ISREG(status.st_mode) or status.st_size > MAX_INPUT_BYTES:
            raise InvalidInput(f"{path}: expected regular file at most 256 MiB")
        raw = handle.read(MAX_INPUT_BYTES + 1)
    if len(raw) > MAX_INPUT_BYTES:
        raise InvalidInput(f"{path}: exceeds 256 MiB")
    return raw.decode("utf-8-sig")


def load_json(path: Path) -> dict:
    value = json.loads(read_bounded(path), object_pairs_hook=reject_duplicates,
                       parse_constant=reject_constant)
    if not isinstance(value, dict):
        raise InvalidInput(f"{path}: expected JSON object")
    return value


def number(value: object) -> float:
    if type(value) not in (int, float) or not math.isfinite(value) or value < 0:
        raise InvalidInput(f"expected finite nonnegative number, got {value!r}")
    return float(value)


def object_value(value: object) -> dict:
    if not isinstance(value, dict):
        raise InvalidInput("expected object")
    return value


def array_value(value: object) -> list:
    if not isinstance(value, list):
        raise InvalidInput("expected array")
    return value


def tolerances(overrides: list[str]) -> dict:
    result = dict(APPROVED_DEFAULTS)
    for override in overrides:
        name, separator, text = override.partition("=")
        if not separator or name not in result:
            raise InvalidInput(f"unknown tolerance {override!r}; use NAME=VALUE")
        value = number(float(text))
        if name == "buckets":
            if not 2 <= value <= MAX_INPUT_BYTES // 5 or not value.is_integer():
                raise InvalidInput("buckets must be an integer >= 2 within the input bound")
            value = int(value)
        if name in ("settle_fraction", "monotonic_fraction") and value > 1:
            raise InvalidInput(f"{name} must be in 0..1")
        if name == "settle_fraction" and value == 1:
            raise InvalidInput("settle_fraction must be less than 1")
        result[name] = value
    return result


def extract(capture: dict, sidecar: dict | None) -> dict:
    if capture.get("schema") not in ("luminumbra.render_benchmark.v3",
                                     "luminumbra.render_benchmark.v4"):
        raise InvalidInput("capture must be render_benchmark.v3 or v4")
    require_hardware_gl_renderer(capture)
    series = {name: {"kind": kind, "samples": []} for name, kind in SIDECAR_KINDS.items()}
    for metric in ("frame_wall_ms", "gpu_frame_ms"):
        series[metric] = {"kind": "frame", "samples": []}
    for index in range(1, 6):
        for field in COUNTS + tuple("memory." + item for item in MEMORY):
            series[f"far.tier{index}.{field}"] = {
                "kind": "high_water" if field == "memory.peak_bytes" else "level", "samples": []}
    for index, row in enumerate(array_value(capture.get("frame_samples", []))):
        row = object_value(row)
        for metric in ("frame_wall_ms", "gpu_frame_ms"):
            if row.get(metric) is not None:
                series[metric]["samples"].append((index, number(row[metric])))
    block = object_value(capture.get("far_budget", {}))
    for row in array_value(block.get("frames", [])):
        row = object_value(row)
        if row.get("phase") != "measured":
            continue
        timestamp = number(row.get("elapsed_ms")) / 1000
        seen = set()
        for tier in array_value(row.get("tiers", [])):
            tier = object_value(tier)
            index = tier.get("tier")
            if type(index) is not int or index not in range(1, 6) or index in seen:
                raise InvalidInput("expected unique tier indices in 1..5")
            seen.add(index)
            memory = object_value(tier.get("memory", {}))
            for field, source in [(item, tier) for item in COUNTS] + [
                    ("memory." + item, memory) for item in MEMORY]:
                value = source.get(field.removeprefix("memory."))
                if value is not None:
                    series[f"far.tier{index}.{field}"]["samples"].append((timestamp, number(value)))
    if sidecar is not None:
        if sidecar.get("schema") != "luminumbra.soak_samples.v1":
            raise InvalidInput("sidecar must be soak_samples.v1")
        for name, entry in object_value(sidecar.get("series")).items():
            entry = object_value(entry)
            kind = entry.get("kind")
            if kind not in ("level", "high_water"):
                raise InvalidInput(f"invalid kind for {name}")
            if name == "heap_peak_working_set_bytes" and kind != "high_water":
                raise InvalidInput(f"incorrect kind for {name}")
            if name in series and name not in SIDECAR_KINDS:
                raise InvalidInput(f"sidecar cannot replace capture series {name}")
            samples = []
            for pair in array_value(entry.get("samples")):
                if not isinstance(pair, list) or len(pair) != 2:
                    raise InvalidInput(f"invalid sample for {name}")
                samples.append((number(pair[0]), number(pair[1])))
            series[name] = {"kind": kind, "samples": samples}
    for entry in series.values():
        samples = entry["samples"]
        if any(samples[i][0] < samples[i - 1][0] for i in range(1, len(samples))):
            raise InvalidInput("series timestamps must be nondecreasing")
    return series


def group_for(name: str) -> str:
    if name == "chunk_geometry_quarantine":
        return "quarantine"
    if name in SIDECAR_KINDS and name.startswith("heap_"):
        return "heap"
    if name in FAR_COUNT_NAMES:
        return "residency"
    return "memory"  # Extra sidecar series use memory proposals, in their supplied units.


def evaluate(name: str, entry: dict, limits: dict, percentile: int | None = None) -> dict:
    samples = entry["samples"]
    values = [pair[1] for pair in samples[int(len(samples) * limits["settle_fraction"]):]]
    count = len(values)
    result = {"name": name, "kind": entry["kind"], "sample_count": len(samples),
              "usable_samples": count, "first_bucket_value": None, "last_bucket_value": None,
              "relative_growth": None, "absolute_growth": None, "monotonic_fraction": None,
              "verdict": "unavailable" if not samples else "insufficient"}
    buckets = limits["buckets"]
    if count < buckets * 5:
        return result
    summaries = []
    for index in range(buckets):
        bucket = sorted(values[index * count // buckets:(index + 1) * count // buckets])
        summaries.append(bucket[math.ceil(percentile / 100 * len(bucket)) - 1]
                         if percentile else statistics.median(bucket))
    first, last = summaries[0], summaries[-1]
    rising = sum(b > a for a, b in zip(summaries, summaries[1:])) / (buckets - 1)
    result.update(first_bucket_value=first, last_bucket_value=last, monotonic_fraction=rising)
    if entry["kind"] == "high_water":
        first, last = values[(count * 2) // 3], values[-1]
        result.update(late_baseline_value=first, end_value=last)
    absolute = last - first
    relative = absolute / max(first, 1e-12)
    if not math.isfinite(relative) or not math.isfinite(absolute):
        raise InvalidInput("growth calculation exceeds numeric range")
    group = "frame" if percentile else group_for(name)
    floor = limits["quarantine_abs"] if group == "quarantine" else ABS_FLOORS[group]
    key = f"frame_p{percentile}_pct" if percentile else f"{group}_pct"
    exceeded = absolute > floor and (group == "quarantine" or relative > limits[key] / 100)
    finding = exceeded and (entry["kind"] == "high_water" or rising >= limits["monotonic_fraction"])
    result.update(absolute_growth=absolute, relative_growth=relative,
                  verdict="finding" if finding else "ok")
    return result


def make_report(capture: dict, sidecar: dict | None, limits: dict, enforce: bool) -> dict:
    entries = extract(capture, sidecar)
    rows = []
    for name in sorted(entries):
        entry = entries[name]
        if entry["kind"] == "frame":
            for percentile in (50, 99):
                rows.append(evaluate(f"{name}.p{percentile}", entry, limits, percentile))
        else:
            rows.append(evaluate(name, entry, limits))
    groups = {"heap": [name for name in SIDECAR_KINDS if name.startswith("heap_")],
              "GPU memory total": ["gpu_memory_bytes"],
              "ChunkGeometryPool quarantine": ["chunk_geometry_quarantine"],
              "frame wall time": ["frame_wall_ms"], "GPU frame time": ["gpu_frame_ms"],
              "far residency": FAR_COUNT_NAMES, "far memory": FAR_MEMORY_NAMES}
    return {"schema": "luminumbra.soak_drift_report.v1",
            "gl_renderer": capture["gl_renderer"],
            "mode": "enforce" if enforce else "report-only", "tolerances_approved": limits == APPROVED_DEFAULTS,
            "tolerances": limits, "series": rows,
            "findings": [row["name"] for row in rows if row["verdict"] == "finding"],
            "unavailable_groups": [group for group, names in groups.items()
                                   if not any(entries[name]["samples"] for name in names)]}


def check_provenance(capture: dict, path: Path) -> None:
    text = read_bounded(path).splitlines()
    if not text or text[0] != "luminumbra.traversal.v1":
        raise InvalidInput("provenance script must be traversal.v1")
    pins = {}
    for line in text[1:]:
        parts = line.split()
        if parts and parts[0] in ("seed", "preset_identity", "content_identity"):
            if len(parts) != 2 or parts[0] in pins:
                raise InvalidInput("malformed traversal pin")
            pins[parts[0]] = parts[1]
    if set(pins) != {"seed", "preset_identity", "content_identity"}:
        raise InvalidInput("missing traversal pins")
    workload = object_value(capture.get("workload"))
    if workload.get("kind") != "traversal":
        raise InvalidInput("capture workload must be traversal")
    for name, pin in pins.items():
        if name not in workload:
            raise InvalidInput(f"capture workload is missing traversal {name}")
        if str(workload[name]) != pin:
            raise InvalidInput(f"traversal {name} mismatch")


def write_atomic(path: Path, report: dict) -> None:
    payload = json.dumps(report, indent=2, allow_nan=False) + "\n"
    descriptor, temporary = tempfile.mkstemp(dir=path.parent, prefix=path.name + ".", suffix=".tmp")
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(payload)
        os.replace(temporary, path)
    except BaseException:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass
        raise


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--samples", type=Path)
    parser.add_argument("--traversal", type=Path, help="check v1 script identity pins only")
    parser.add_argument("--json-out", type=Path)
    parser.add_argument("--enforce", action="store_true")
    parser.add_argument("--tolerance", action="append", default=[], metavar="NAME=VALUE")
    args = parser.parse_args(argv)
    try:
        limits = tolerances(args.tolerance)
        capture = load_json(args.capture)
        if args.traversal:
            check_provenance(capture, args.traversal)
        report = make_report(capture, load_json(args.samples) if args.samples else None,
                             limits, args.enforce)
        if args.json_out:
            write_atomic(args.json_out, report)
    except (OSError, ValueError, OverflowError, RecursionError) as exc:
        print(f"check_soak_drift: {exc}", file=sys.stderr)
        return 2
    state = "approved defaults" if report["tolerances_approved"] else "overridden, not the approved defaults"
    print(f"Soak drift: {report['mode']}; tolerances are {state}")
    print("Tolerances: " + json.dumps(report["tolerances"], sort_keys=True))
    print("name | kind | samples | usable | first bucket | last bucket | relative growth | "
          "absolute growth | rising fraction | verdict")
    for row in report["series"]:
        print(" | ".join(str(row[key]) for key in (
            "name", "kind", "sample_count", "usable_samples", "first_bucket_value", "last_bucket_value",
            "relative_growth", "absolute_growth", "monotonic_fraction", "verdict")))
        if "late_baseline_value" in row:
            print(f"  Last-third baseline: {row['late_baseline_value']}; end: {row['end_value']}")
    print("Findings: " + (", ".join(report["findings"]) or "none"))
    print("Unavailable metric groups: " + (", ".join(report["unavailable_groups"]) or "none"))
    return int(args.enforce and bool(report["findings"]))


if __name__ == "__main__":
    sys.exit(main())
