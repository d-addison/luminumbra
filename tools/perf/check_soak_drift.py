#!/usr/bin/env python3
"""Report native traversal drift or gate a traversal against its soak policy.

Headless smoke evidence is always enforced. A native full-run capture is
enforced with `--full --enforce` once its policy status in
`qualification/traversal-soak.json` is `approved` (owner approval recorded);
a `proposed` policy is refused for enforcement and stays report-only. Enforced
full runs use the configured limits and embedded observations only. Timing
percentiles are descriptive and never gate.
Exit 1 indicates resource growth in an enforced run, 2 indicates invalid input,
an unapproved enforcement request or an incomplete traversal.
"""

from __future__ import annotations

import argparse
import itertools
import json
import math
import os
from pathlib import Path
import stat
import statistics
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import render_contract
from gl_renderer import require_hardware_gl_renderer

ROOT = Path(__file__).resolve().parent
SMOKE_SCHEMA = "luminumbra.traversal_soak_smoke.v1"
RESOURCE_FIELDS = ("heap_allocated_bytes", "gpu_memory_bytes", "chunk_geometry_quarantine")
LIMIT_KEYS = {"memory_pct", "memory_abs", "heap_pct", "heap_abs", "quarantine_abs",
              "residency_pct", "residency_abs", "monotonic_fraction", "settle_fraction", "buckets"}
# Each input is bounded to 256 MiB before parsing; all scans are input-sized.
MAX_INPUT_BYTES = 256 * 1024 * 1024
SIDECAR_KINDS = {"heap_allocated_bytes": "level",
                 "heap_private_bytes": "level", "heap_working_set_bytes": "level",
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


def profile(name: str) -> dict:
    config = load_json(ROOT / "qualification/traversal-soak.json")
    spec = object_value(config.get(name))
    allowed = ("enforce",) if name == "smoke" else ("proposed", "approved")
    if config.get("schema") != "luminumbra.traversal_soak.v1" or spec.get("status") not in allowed:
        raise InvalidInput(f"unexpected {name} soak policy")
    if spec["status"] == "approved" and not (
            isinstance(spec.get("approved"), str) and spec["approved"].strip()):
        raise InvalidInput(f"approved {name} soak policy lacks an approval record")
    if not isinstance(spec.get("fixture"), str):
        raise InvalidInput("missing traversal fixture")
    for key in ("duration_seconds", "speed_mps", "drift_m"):
        number(spec.get(key))
    limits = object_value(spec.get("limits"))
    if limits.keys() != LIMIT_KEYS:
        raise InvalidInput("invalid drift limits")
    for value in limits.values():
        number(value)
    return spec


def fixture(spec: dict) -> tuple[Path, str, int]:
    path = ROOT / "fixtures" / spec["fixture"]
    text = read_bounded(path)
    route = render_contract.traversal_manifest(text)
    matrix = load_json(ROOT / "qualification/far-budgets.json")
    world = next((w for w in array_value(matrix.get("worlds"))
                  if object_value(w).get("id") == "default"), {})
    for key in ("seed", "preset", "preset_revision", "preset_identity", "content_identity"):
        if route[key] != world.get(key):
            raise InvalidInput(f"soak fixture differs from far-budget default: {key}")
    ticks = route["expected_ticks"]
    end = render_contract.camera_sample(route, ticks)["position"]
    drift = math.dist(route["path"][-2][:3], end)
    if (not text.startswith("luminumbra.traversal.v1") or
            route["duration_seconds"] != spec["duration_seconds"] or
            route["speed_mps"] != spec["speed_mps"] or
            abs(drift - number(spec["drift_m"])) > 0.05):
        raise InvalidInput("soak traversal differs from configured route")
    return path, text, ticks


def tolerances(overrides: list[str], variant: str = "full") -> dict:
    result = profile(variant)["limits"]
    if variant == "smoke" and overrides:
        raise InvalidInput("smoke tolerances cannot be overridden")
    for override in overrides:
        name, separator, text = override.partition("=")
        if not separator or name not in result:
            raise InvalidInput(f"unknown tolerance {override!r}; use NAME=VALUE")
        value = number(float(text))
        result[name] = value
    buckets = number(result["buckets"])
    if not 2 <= buckets <= MAX_INPUT_BYTES // 5 or not buckets.is_integer():
        raise InvalidInput("buckets must be an integer >= 2 within the input bound")
    result["buckets"] = int(buckets)
    if not 0 < result["monotonic_fraction"] <= 1 or result["settle_fraction"] >= 1:
        raise InvalidInput("invalid monotonic or settling fraction")
    return result


def extract(capture: dict, sidecar: dict | None) -> dict:
    if capture.get("schema") != SMOKE_SCHEMA:
        if capture.get("schema") not in render_contract.SCHEMAS:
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
        for metric in ("frame_wall_ms", "gpu_frame_ms", *RESOURCE_FIELDS):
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
            if name in series and (name not in SIDECAR_KINDS or series[name]["samples"]):
                raise InvalidInput(f"sidecar cannot replace capture series {name}")
            samples = []
            for pair in array_value(entry.get("samples")):
                if not isinstance(pair, list) or len(pair) != 2:
                    raise InvalidInput(f"invalid sample for {name}")
                samples.append((number(pair[0]), number(pair[1])))
            series[name] = {"kind": kind, "samples": samples}
    for name in ("heap_allocated_bytes", "gpu_memory_bytes"):
        samples = series[name]["samples"]
        if samples and series[name]["kind"] == "level":
            peak = name.removesuffix("_bytes") + "_peak_bytes"
            if peak in series:
                raise InvalidInput(f"sidecar cannot replace computed series {peak}")
            maxima = itertools.accumulate((v for _, v in samples), max)
            series[peak] = {"kind": "high_water",
                            "samples": [(t, value) for (t, _), value in zip(samples, maxima)]}
    for entry in series.values():
        samples = entry["samples"]
        if any(samples[i][0] < samples[i - 1][0] for i in range(1, len(samples))):
            raise InvalidInput("series timestamps must be nondecreasing")
    return series


def group_for(name: str) -> str:
    if name == "chunk_geometry_quarantine":
        return "quarantine"
    if name == "heap_allocated_peak_bytes" or (name in SIDECAR_KINDS and name.startswith("heap_")):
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
    result.update(first_bucket_value=first, last_bucket_value=last, monotonic_fraction=rising,
                  buckets=summaries, maximum=max(values))
    if entry["kind"] == "high_water":
        first, last = values[(count * 2) // 3], values[-1]
        result.update(late_baseline_value=first, end_value=last)
    absolute = last - first
    relative = absolute / max(first, 1e-12)
    if not math.isfinite(relative) or not math.isfinite(absolute):
        raise InvalidInput("growth calculation exceeds numeric range")
    result.update(absolute_growth=absolute, relative_growth=relative)
    if percentile:
        result["verdict"] = "report-only"
        return result
    group = group_for(name)
    # Slow steady leaks and large steps are independent failure modes. Flat
    # steps do not rise, and a reversal breaks a monotonic run.
    monotonic = (rising >= limits["monotonic_fraction"] and
                 all(b >= a for a, b in zip(summaries, summaries[1:])))
    drift = (absolute > limits[f"{group}_abs"] and
             (group == "quarantine" or relative > limits[f"{group}_pct"] / 100))
    result.update(monotonic=monotonic, drift=drift, verdict="finding" if monotonic or drift else "ok")
    return result


def check_smoke(capture: dict, entries: dict, spec: dict) -> None:
    _, script, ticks = fixture(spec)
    if capture.get("schema") != SMOKE_SCHEMA or capture.get("script") != script:
        raise InvalidInput("expected pinned headless smoke traversal")
    frames = array_value(capture.get("frame_samples"))
    far = array_value(object_value(capture.get("far_budget")).get("frames"))
    if len(frames) != ticks or len(far) != ticks:
        raise InvalidInput("incomplete smoke traversal")
    for tick, (frame, row) in enumerate(zip(frames, far), 1):
        if (type(frame.get("frame")) is not int or frame["frame"] != tick or
                type(row.get("timing_frame")) is not int or row["timing_frame"] != tick):
            raise InvalidInput(f"missing smoke tick {tick}")
    for name in (*RESOURCE_FIELDS, *(f"far.tier{i}.{field}" for i in range(1, 6)
                                     for field in ("wanted", "covering"))):
        values = entries[name]["samples"]
        if len(values) != ticks or not all(value.is_integer() for _, value in values):
            raise InvalidInput(f"incomplete smoke series {name}")
        if name != "chunk_geometry_quarantine" and not any(value for _, value in values):
            raise InvalidInput(f"smoke never exercised {name}")


def check_full(capture: dict, entries: dict, spec: dict) -> None:
    path, script, ticks = fixture(spec)
    check_provenance(capture, path)
    workload = capture["workload"]
    if (capture.get("schema") != render_contract.SCHEMA or workload.get("script") != script or
            workload.get("actual_ticks") != ticks or len(capture.get("frame_samples", [])) != ticks):
        raise InvalidInput("incomplete or mismatched full traversal")
    modes = array_value(object_value(capture.get("far_world")).get("frames"))
    if (capture.get("far_budget", {}).get("storage_complete") is not True or len(modes) != ticks or
            any(object_value(row).get("effective_mode") != "ladder" for row in modes)):
        raise InvalidInput("incomplete Ladder evidence")
    rate = int(ticks / spec["duration_seconds"])
    heap_ticks = [i + 1 for i, _ in entries["heap_allocated_bytes"]["samples"]]
    if heap_ticks != list(range(rate, ticks + 1, rate)):
        raise InvalidInput("expected a heap sample every simulation second")
    for name in ("heap_allocated_bytes", "gpu_memory_bytes"):
        if not any(value for _, value in entries[name]["samples"]):
            raise InvalidInput(f"missing native allocations for {name}")
    for name in ("gpu_memory_bytes", "chunk_geometry_quarantine", *FAR_COUNT_NAMES, *FAR_MEMORY_NAMES):
        if len(entries[name]["samples"]) != ticks:
            raise InvalidInput(f"incomplete full series {name}")


def make_report(capture: dict, sidecar: dict | None, limits: dict, enforce: bool,
                *, full: bool = False) -> dict:
    entries = extract(capture, sidecar)
    smoke = capture.get("schema") == SMOKE_SCHEMA
    variant = "smoke" if smoke else "full"
    spec = profile(variant)
    if smoke and not enforce:
        raise InvalidInput("smoke evidence is always enforced")
    if enforce and spec["status"] not in ("enforce", "approved"):
        raise InvalidInput(f"the {variant} soak tolerances are {spec['status']}; "
                           "only approved tolerances can be enforced")
    if smoke:
        if sidecar is not None or limits != tolerances([], "smoke"):
            raise InvalidInput("smoke requires recorded observations and configured limits")
        check_smoke(capture, entries, spec)
    else:
        if enforce and not full:
            raise InvalidInput("enforcing the full soak requires --full")
        if enforce and limits != tolerances([], "full"):
            raise InvalidInput("enforced full soak requires the configured limits")
        if full:
            if sidecar is not None:
                raise InvalidInput("full traversal requires embedded observations")
            check_full(capture, entries, spec)
    rows = []
    for name in sorted(entries):
        entry = entries[name]
        if entry["kind"] == "frame":
            for percentile in (50, 95, 99):
                rows.append(evaluate(f"{name}.p{percentile}", entry, limits, percentile))
        else:
            rows.append(evaluate(name, entry, limits))
    if enforce and any(row["verdict"] == "insufficient" and row["kind"] != "frame" for row in rows):
        raise InvalidInput("insufficient soak observations")
    groups = {"heap": [name for name in SIDECAR_KINDS if name.startswith("heap_")],
              "GPU memory": ["gpu_memory_bytes"],
              "ChunkGeometryPool quarantine": ["chunk_geometry_quarantine"],
              "frame wall time": ["frame_wall_ms"], "GPU frame time": ["gpu_frame_ms"],
              "far residency": FAR_COUNT_NAMES, "far memory": FAR_MEMORY_NAMES}
    return {"schema": "luminumbra.soak_drift_report.v1",
            "gl_renderer": capture.get("gl_renderer"),
            "mode": "enforce" if enforce else "report-only",
            "profile": variant, "tolerances_approved": spec["status"] == "approved",
            "traversal": {k: v for k, v in spec.items() if k != "limits"} if enforce or full else None,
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
    parser.add_argument("capture", type=Path, nargs="?")
    parser.add_argument("--smoke-driver", type=Path, help="run the headless CTest probe")
    parser.add_argument("--full", action="store_true", help="require the pinned full traversal")
    parser.add_argument("--samples", type=Path)
    parser.add_argument("--traversal", type=Path, help="check v1 script identity pins only")
    parser.add_argument("--json-out", type=Path)
    parser.add_argument("--enforce", action="store_true")
    parser.add_argument("--tolerance", action="append", default=[], metavar="NAME=VALUE")
    args = parser.parse_args(argv)
    try:
        if bool(args.capture) == bool(args.smoke_driver):
            raise InvalidInput("provide a capture or --smoke-driver")
        if args.smoke_driver:
            script, _, _ = fixture(profile("smoke"))
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "smoke.json"
                with path.open("wb") as output:
                    subprocess.run([args.smoke_driver, script], stdout=output, check=True, timeout=20)
                capture = load_json(path)
            if capture.get("schema") != SMOKE_SCHEMA:
                raise InvalidInput("invalid headless probe output")
        else:
            capture = load_json(args.capture)
        smoke = capture.get("schema") == SMOKE_SCHEMA
        if smoke and (args.samples or args.traversal or args.full):
            raise InvalidInput("smoke requires a self-contained headless capture")
        enforce = smoke or args.enforce
        limits = tolerances(args.tolerance, "smoke" if smoke else "full")
        if args.traversal:
            check_provenance(capture, args.traversal)
        report = make_report(capture, load_json(args.samples) if args.samples else None,
                             limits, enforce, full=args.full)
        if args.json_out:
            write_atomic(args.json_out, report)
    except (OSError, ValueError, OverflowError, RecursionError, subprocess.SubprocessError) as exc:
        print(f"check_soak_drift: {exc}", file=sys.stderr)
        return 2
    print(f"Soak drift: {report['mode']} ({report['profile']})")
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
    return int(enforce and bool(report["findings"]))


if __name__ == "__main__":
    sys.exit(main())
