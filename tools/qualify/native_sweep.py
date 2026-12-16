#!/usr/bin/env python3
"""Sweep family: anomaly sweep shards, per-finding hidden captures and the region map.

Part of the native evidence batch. The sweep contract comes from the anomaly sweep
report (`luminumbra.world_anomaly_sweep.v1`) and the pure `capture_request` of
`tools/world_anomaly_report.py`. This module never generates a world and never starts
a client by itself.

* Shard jobs (`python` role) run `shard` below: the headless sweep twice for one seed,
  keep both raw outputs, their hashes and exit status, and render the region map.
* Capture jobs (`client` role) are the children of a shard. One hidden capture per
  finding, with its own scene file, save root and output paths. A clean report has an
  explicit empty child list. Findings always expand, including on a failing clean gate.
* `observe` re-derives every number from the raw bytes: regions (floor division by
  512 m, negative coordinates included), severity, the heatmap pixels, the child set and
  each capture's camera, seed and field of view against the scene that was requested.
* `reduce` joins findings to captures by report hash, seed, index, class and target.

Only the diagnostic control (the thin-roof variant) may expect findings.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import math
import struct
import subprocess
import sys
import zlib
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any, Mapping

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
import native_images  # noqa: E402
import native_plan  # noqa: E402
from native_plan import (  # noqa: E402
    Job, NativeBatchError, OutputSpec, Plan, PlanError, Recipe, atomic_write_bytes,
    canonical_bytes, canonical_digest, expect_mapping, loads_strict, missing_observation,
    observation, observations_document, resolve_timeout)

FAMILY = "sweep"
ISSUE = 2432
REPORT_SCHEMA = "luminumbra.world_anomaly_sweep.v1"
SUMMARY_SCHEMA = "luminumbra.native_sweep_shard.v1"
EXPANSION_ALGORITHM = "sweep.findings.v1"

REGION_MM = 512_000                    # World::kFarLodRegionSizeMeters
MAX_REGION_AXIS = 322                  # +/-65,536 m plus the far horizon
TILE = 24
CLASSES = ("steep_slope", "cave_mouth", "water_edge", "biome_border", "lod_seam")
# The documented palette of the region map: yellow, orange and red severities.
GRID, BACKGROUND, VISITED, COVERAGE, MARK = map(
    bytes.fromhex, ("213142", "111923", "244b65", "76def5", "101621"))
SEVERITY_COLOURS = tuple(map(bytes.fromhex, ("f6d55c", "f28e2b", "d64045")))
WHITE = b"\xff\xff\xff"
MAX_PNG_BYTES = 1 << 26

SWEEP_TIMEOUT = 300                    # ci.yml anomaly-sweep: timeout-minutes 5 for both runs
SWEEP_TIMEOUT_SOURCE = "ci.yml anomaly-sweep timeout-minutes 5"
CAPTURE_TIMEOUT = 900                  # tools/perf/run_qualification.DEFAULT_TIMEOUT_SECONDS
CAPTURE_TIMEOUT_SOURCE = "tools/perf/run_qualification.DEFAULT_TIMEOUT_SECONDS"
DEFAULT_MAX_FINDINGS = 32
HARD_MAX_FINDINGS = 64

SCREENSHOT = "capture/shot.ppm"
MANIFEST = "capture/shot.manifest.json"
SHARD_FILES = ("run-a.json", "run-b.json", "heatmap.png", "summary.json")


class SweepError(NativeBatchError):
    """The sweep evidence or a capture request violates the contract."""


class Cell:
    """One planned sweep: preset, seeds, extra tool flags and what it must find."""

    def __init__(self, name: str, preset: str, seed: int, sampling_seed: int, pass_sampling: bool,
                 samples: int | None, thin_roof: int | None, expect: str, kind: str,
                 extra: Mapping[str, int] | None = None) -> None:
        self.name, self.preset, self.seed, self.sampling_seed = name, preset, seed, sampling_seed
        self.pass_sampling, self.samples, self.thin_roof = pass_sampling, samples, thin_roof
        self.expect, self.kind, self.extra = expect, kind, dict(extra or {})


_ATLAS = {"classes": 5, "prop_anchors": 20, "min_props_checked": 900, "selected_per_class": 4}
# Flat Lands omits caves and inland water. The Atlas control keeps its original pool
# (resolved sampling seed 1057593446); its thin-roof variant is the positive control.
CELLS = (
    Cell("flat_lands.seed-66", "flat_lands", 66, 66, True, 1, None, "zero", "native"),
    Cell("flat_lands.seed-145", "flat_lands", 145, 145, True, 1, None, "zero", "native"),
    Cell("flat_lands.seed-153", "flat_lands", 153, 153, True, 1, None, "zero", "native"),
    Cell("atlas-424242.clean", "default", 424242, 1057593446, False, None, None, "zero",
         "native", _ATLAS),
    Cell("atlas-424242.thin-roof-8", "default", 424242, 1057593446, False, None, 8, "nonempty",
         "diagnostic", _ATLAS),
)

_reporter_module: Any = None


def reporter(path: Path | str | None = None) -> Any:
    """Load `tools/world_anomaly_report.py` by path (works under `python -I`)."""
    global _reporter_module
    if path is None and _reporter_module is not None:
        return _reporter_module
    source = Path(path) if path else native_plan.ROOT / "tools" / "world_anomaly_report.py"
    spec = importlib.util.spec_from_file_location("world_anomaly_report", source)
    if spec is None or spec.loader is None:
        raise SweepError("reporter-not-loadable", source.name)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    if path is None:
        _reporter_module = module
    return module


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


# --------------------------------------------------------------------------
# The raw report and the independent region model
# --------------------------------------------------------------------------

def region_of(x_mm: int, z_mm: int) -> tuple[int, int]:
    """512 m regions. Floor division: x = -1 mm is the region west of zero."""
    return x_mm // REGION_MM, z_mm // REGION_MM


def severity_of(finding: Mapping[str, Any]) -> int:
    measured, threshold = finding["measured_mm"], finding["threshold_mm"]
    excess = threshold - measured if finding["check_id"] == "thin_roof" else abs(measured) - threshold
    if finding.get("no_ground_found") is True or excess >= 1000:
        return 2
    return int(excess >= 250)


def _integer(value: Any, name: str) -> int:
    if type(value) is not int:
        raise SweepError("report-invalid", f"{name} is not an integer")
    return value


def parse_report(raw: bytes) -> dict:
    """Strictly parse and structurally validate one raw sweep report."""
    try:
        report = loads_strict(raw)
    except NativeBatchError as error:
        raise SweepError("report-invalid", error.reason) from error
    if not isinstance(report, dict) or report.get("schema") != REPORT_SCHEMA:
        raise SweepError("report-invalid", "not a v1 sweep report")
    options = report.get("options")
    if not isinstance(options, dict):
        raise SweepError("report-invalid", "options")
    seed = _integer(options.get("seed"), "seed")
    if not 0 <= seed <= 2147483615:
        raise SweepError("report-invalid", "seed out of range")
    if "sampling_seed" in options:
        _integer(options["sampling_seed"], "sampling_seed")
    hash_text = report.get("preset_content_hash")
    if not isinstance(hash_text, str) or not hash_text:
        raise SweepError("report-invalid", "preset_content_hash")
    classes, findings = report.get("classes"), report.get("findings")
    if not isinstance(classes, list) or not isinstance(findings, list):
        raise SweepError("report-invalid", "classes and findings are arrays")
    for category in classes:
        if (not isinstance(category, dict) or category.get("class") not in CLASSES
                or not isinstance(category.get("samples"), list)):
            raise SweepError("report-invalid", "class entry")
        for sample in category["samples"]:
            if not isinstance(sample, dict):
                raise SweepError("report-invalid", "sample entry")
            _integer(sample.get("x_mm"), "sample x_mm")
            _integer(sample.get("z_mm"), "sample z_mm")
    per_class: Counter = Counter()
    for finding in findings:
        if (not isinstance(finding, dict) or finding.get("class") not in CLASSES
                or not isinstance(finding.get("check_id"), str)
                or not isinstance(finding.get("review_camera"), dict)):
            raise SweepError("report-invalid", "finding entry")
        for name in ("sample_index", "x_mm", "y_mm", "z_mm", "measured_mm", "threshold_mm"):
            _integer(finding.get(name), f"finding {name}")
        if "no_ground_found" in finding and type(finding["no_ground_found"]) is not bool:
            raise SweepError("report-invalid", "no_ground_found")
        per_class[finding["class"]] += 1
    for category in classes:
        if "finding_count" in category and category["finding_count"] != per_class[category["class"]]:
            raise SweepError("report-invalid", f"finding_count differs for {category['class']}")
    return report


def region_model(report: Mapping[str, Any]) -> dict:
    """Per-region sample counts, findings, severities and the map extent."""
    samples = Counter(region_of(sample["x_mm"], sample["z_mm"])
                      for category in report["classes"] for sample in category["samples"])
    findings: dict[tuple[int, int], list] = defaultdict(list)
    for finding in report["findings"]:
        findings[region_of(finding["x_mm"], finding["z_mm"])].append(finding)
    cells = set(samples) | set(findings) | {(0, 0)}
    left = min(x for x, _ in cells)
    top = min(z for _, z in cells)
    columns = max(x for x, _ in cells) - left + 1
    rows = max(z for _, z in cells) - top + 1
    if max(columns, rows) > MAX_REGION_AXIS:
        raise SweepError("map-exceeds-extent")
    return {"samples": samples, "findings": dict(findings), "left": left, "top": top,
            "columns": columns, "rows": rows}


def decode_png(data: bytes) -> tuple[int, int, bytes]:
    """Decode the region map's own PNG: 8-bit RGB, filter zero, strict chunk order."""
    if len(data) > MAX_PNG_BYTES or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SweepError("heatmap-not-a-png")
    offset, kinds, compressed = 8, [], b""
    width = height = 0
    while offset < len(data):
        if offset + 12 > len(data):
            raise SweepError("heatmap-truncated")
        size, kind = struct.unpack_from(">I4s", data, offset)
        chunk = data[offset + 8:offset + 8 + size]
        if len(chunk) != size or offset + 12 + size > len(data):
            raise SweepError("heatmap-truncated")
        if zlib.crc32(kind + chunk) != struct.unpack_from(">I", data, offset + 8 + size)[0]:
            raise SweepError("heatmap-crc")
        offset += 12 + size
        kinds.append(kind)
        if kind == b"IHDR":
            if kinds != [b"IHDR"] or size != 13:
                raise SweepError("heatmap-chunk-order")
            width, height, depth, colour, *rest = struct.unpack(">IIBBBBB", chunk)
            if (depth, colour, *rest) != (8, 2, 0, 0, 0):
                raise SweepError("heatmap-encoding")
        elif kind == b"IDAT":
            compressed += chunk
        elif kind == b"IEND":
            if offset != len(data) or size:
                raise SweepError("heatmap-trailing-bytes")
        else:
            raise SweepError("heatmap-chunk-order", kind.decode("ascii", "replace"))
    if not kinds or kinds[0] != b"IHDR" or kinds[-1] != b"IEND" or b"IDAT" not in kinds:
        raise SweepError("heatmap-chunk-order")
    if not (0 < width <= MAX_REGION_AXIS * TILE and 0 < height <= MAX_REGION_AXIS * TILE):
        raise SweepError("heatmap-dimensions")
    expected = (3 * width + 1) * height
    inflater = zlib.decompressobj()
    try:
        raw = inflater.decompress(compressed, expected + 1)
    except zlib.error as error:
        raise SweepError("heatmap-corrupt") from error
    if len(raw) != expected or not inflater.eof or inflater.unconsumed_tail or inflater.unused_data:
        raise SweepError("heatmap-size-mismatch")
    stride = 3 * width + 1
    if any(raw[::stride]):
        raise SweepError("heatmap-encoding", "non-zero filter")
    return width, height, raw


def check_heatmap(report: Mapping[str, Any], png: bytes) -> dict:
    """Compare every region cell of the retained map with the recomputed model."""
    model = region_model(report)
    width, height, raw = decode_png(png)
    columns, rows = model["columns"], model["rows"]
    if (width, height) != (columns * TILE, rows * TILE):
        raise SweepError("heatmap-extent", f"{width}x{height} for {columns}x{rows} regions")
    stride = 3 * width + 1

    def pixel(x: int, y: int) -> bytes:
        start = y * stride + 1 + 3 * x
        return raw[start:start + 3]

    checked = 0
    for column in range(columns):
        for row in range(rows):
            region = (model["left"] + column, model["top"] + row)
            x, y = column * TILE, row * TILE
            group = model["findings"].get(region)
            count = model["samples"].get(region, 0)
            colour = BACKGROUND
            if count:
                colour = VISITED
            if group:
                colour = SEVERITY_COLOURS[max(map(severity_of, group))]
            expected = {(x + 22, y + 12): colour,
                        (x, y + 12): WHITE if region == (0, 0) else GRID}
            if count:
                expected[x + 2, y + 2] = COVERAGE
            present = {item["class"] for item in group or ()}
            for index, name in enumerate(CLASSES):
                expected[x + 3 + 4 * index, y + 20] = MARK if name in present else colour
            for (px, py), want in expected.items():
                if pixel(px, py) != want:
                    raise SweepError("heatmap-cell-colour",
                                     f"region {region[0]},{region[1]} pixel {px - x},{py - y}")
            checked += 1
    return {"cells": checked, "columns": columns, "rows": rows, "sha256": sha256_hex(png)}


# --------------------------------------------------------------------------
# Capture requests and the child set
# --------------------------------------------------------------------------

def _slug(text: str) -> str:
    return "".join(char if char.isalnum() else "_" for char in text.lower())


def preset_logical(preset: str) -> str:
    return f"sweep_preset_{preset}"


def scene_logical(cell: str, index: int) -> str:
    return f"sweep_scene_{_slug(cell)}_{index:05d}"


def child_id(parent: Job, capture_lane: str, index: int) -> str:
    return f"{capture_lane}/{FAMILY}/{parent.attributes['cell']}.finding-{index:05d}"


def child_identity(attributes: Mapping[str, Any], argv: list[str]) -> str:
    """What binds one capture to one finding of one raw report."""
    finding = attributes["finding"]
    return canonical_digest({
        "argv": argv, "class": finding["class"], "index": attributes["index"],
        "report_sha256": attributes["report_sha256"], "scene_sha256": attributes["scene_sha256"],
        "seed": attributes["scene"]["world_seed"],
        "target_mm": [finding["x_mm"], finding["y_mm"], finding["z_mm"]]})


def child_jobs(parent: Job, raw: bytes) -> tuple[Job, ...]:
    """The captures for every finding of one raw report. Pure and repeatable.

    A bound larger than the frozen maximum refuses the whole expansion so its
    dependents block. A clean report returns an explicit empty tuple.
    """
    attributes = parent.attributes
    report = parse_report(raw)
    findings = report["findings"]
    limit = attributes["max_findings"]
    if len(findings) > limit:
        raise SweepError("expansion-oversized", f"{len(findings)} findings, bound {limit}")
    module = reporter()
    capture_lane = attributes["capture_lane"]
    seed = report["options"]["seed"]
    sampling_seed = report["options"].get("sampling_seed")
    children = []
    for index in range(len(findings)):
        logical = scene_logical(attributes["cell"], index)
        preset_name = preset_logical(attributes["preset"])
        try:
            scene, argv = module.capture_request(
                report, index, client="{executable}", preset="{" + preset_name + "}",
                save_root="{save_root}", scene_config="{" + logical + "}", screenshot=SCREENSHOT,
                extra=(("--runtime-root", "{dir_runtime_root}"),
                       ("--runtime-artifact-dir", "{runtime_artifact_dir}"),
                       ("--crash-dir", "{crash_dir}")))
        except (KeyError, TypeError, ValueError, OverflowError) as error:
            raise SweepError("capture-request-refused", f"finding {index}: {error}") from error
        scene_digest = sha256_hex(module.scene_bytes(scene))
        child_attributes = {
            "kind": "capture", "cell": attributes["cell"], "parent": parent.id, "index": index,
            "finding": findings[index], "report_sha256": sha256_hex(raw),
            "preset_content_hash": report["preset_content_hash"], "scene": scene,
            "scene_sha256": scene_digest, "scene_file": logical, "singleton": True,
            "platform": attributes["capture_platform"],
            "watch_files": [logical, preset_name]}
        children.append(Job(
            id=child_id(parent, capture_lane, index), family=FAMILY, issues=(ISSUE,),
            kind=parent.kind, role="client", argv=tuple(argv),
            outputs=(OutputSpec("image", SCREENSHOT), OutputSpec("capture_manifest", MANIFEST)),
            timeout_seconds=attributes["capture_timeout"],
            timeout_source=attributes["capture_timeout_source"],
            depends=(parent.id,) if capture_lane == parent.lane else (),
            seed=seed, sampling_seed=sampling_seed, attributes=child_attributes))
    return tuple(children)


def child_set_digest(children: Any) -> str:
    return canonical_digest(sorted(
        [job.id, child_identity(job.attributes, list(job.argv))] for job in children))


def materialise_scenes(children: Any, directory: Path | str) -> dict[str, str]:
    """Write each capture's exact scene bytes and return the logical -> path bindings."""
    module = reporter()
    target = Path(directory)
    target.mkdir(parents=True, exist_ok=True)
    bindings = {}
    for job in children:
        data = module.scene_bytes(job.attributes["scene"])
        if sha256_hex(data) != job.attributes["scene_sha256"]:
            raise SweepError("scene-hash-mismatch", job.id)
        path = target / f"{job.attributes['scene_file']}.json"
        atomic_write_bytes(path, data, exclusive=True)
        bindings[job.attributes["scene_file"]] = str(path)
    return bindings


# --------------------------------------------------------------------------
# Recipes
# --------------------------------------------------------------------------

def _shard_argv(cell: Cell, run_timeout: int) -> tuple[str, ...]:
    argv = ["{executable}", "-B", "-I", "{sweep_driver}", "shard", "--tool", "{sweep_tool}",
            "--reporter", "{sweep_reporter}", "--preset", "{" + preset_logical(cell.preset) + "}",
            "--seed", str(cell.seed)]
    if cell.pass_sampling:
        argv += ["--sampling-seed", str(cell.sampling_seed)]
    if cell.samples is not None:
        argv += ["--samples-per-class", str(cell.samples)]
    if cell.thin_roof is not None:
        argv += ["--thin-roof-voxels", str(cell.thin_roof)]
    argv += ["--run-timeout", str(run_timeout), "--out", "{job_dir}"]
    return tuple(argv)


def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    expect_mapping(config, FAMILY, ("lane", "capture_lane", "retained", "max_findings",
                                    "preset_hashes"), ("lane",))
    lane = config["lane"]
    capture_lane = config.get("capture_lane", lane)
    for name in {lane, capture_lane}:
        if name not in inputs["lanes"]:
            raise PlanError("unknown-lane", name)
    limit = native_plan.expect_int(config.get("max_findings", DEFAULT_MAX_FINDINGS),
                                   "max_findings", minimum=1)
    if limit > HARD_MAX_FINDINGS:
        raise PlanError("max-findings-too-large", str(limit))
    retained = config.get("retained", {})
    hashes = config.get("preset_hashes", {})
    for name, value in (("retained", retained), ("preset_hashes", hashes)):
        if not isinstance(value, dict):
            raise PlanError("not-an-object", f"sweep {name}")
    known = {cell.name for cell in CELLS}
    for name in set(retained) - known:
        raise PlanError("retained-for-unknown-cell", name)
    budget = inputs.get("budgets", {}).get(FAMILY)
    sweep_timeout = resolve_timeout(SWEEP_TIMEOUT, budget)
    capture_timeout = resolve_timeout(CAPTURE_TIMEOUT, budget)
    result = []
    for cell in CELLS:
        watch = ["sweep_driver", "sweep_reporter", "sweep_tool", preset_logical(cell.preset)]
        attributes: dict[str, Any] = {
            "kind": "shard", "cell": cell.name, "preset": cell.preset,
            "expect": {"findings": cell.expect, **cell.extra}, "watch_files": watch,
            "capture_lane": capture_lane,
            "capture_platform": inputs["lanes"][capture_lane]["platform"],
            "capture_timeout": capture_timeout, "capture_timeout_source": CAPTURE_TIMEOUT_SOURCE,
            "max_findings": limit}
        if cell.preset in hashes:
            attributes["preset_content_hash"] = hashes[cell.preset]
        entry = retained.get(cell.name)
        raw = b""
        if entry is not None:
            expect_mapping(entry, f"retained {cell.name}", ("sha256", "report"), ("sha256", "report"))
            if not isinstance(entry["report"], str):
                raise PlanError("bad-retained-report", cell.name)
            raw = entry["report"].encode("utf-8")
            if sha256_hex(raw) != entry["sha256"]:
                raise PlanError("retained-digest-mismatch", cell.name)
            attributes["retained_sha256"] = entry["sha256"]
        parent = Job(
            id=f"{lane}/{FAMILY}/{cell.name}", family=FAMILY, issues=(ISSUE,), kind=cell.kind,
            role="python", argv=_shard_argv(cell, max(1, sweep_timeout // 2)),
            outputs=tuple(OutputSpec(name.split(".")[0].replace("-", "_"), name)
                          for name in SHARD_FILES),
            timeout_seconds=sweep_timeout, timeout_source=SWEEP_TIMEOUT_SOURCE,
            seed=cell.seed, sampling_seed=cell.sampling_seed, attributes=attributes)
        children: tuple[Job, ...] = ()
        if entry is not None:
            try:
                report = parse_report(raw)
                if report["options"]["seed"] != cell.seed:
                    raise SweepError("retained-seed-mismatch", cell.name)
                children = child_jobs(parent, raw)
            except SweepError as error:
                raise PlanError("retained-report-refused", f"{cell.name}: {error.reason}") from error
        rule = {"algorithm": EXPANSION_ALGORITHM, "bounds": {"max_findings": limit},
                "parent": parent.id,
                "queries": [{"preset": cell.preset, "samples_per_class": cell.samples,
                             "sampling_seed": cell.sampling_seed, "seed": cell.seed,
                             "thin_roof_voxels": cell.thin_roof}]}
        result.append(Recipe(
            id=f"sweep.{cell.name}", family=FAMILY, issues=(ISSUE,), jobs=(parent, *children),
            expansions=(rule,), description=f"sweep shard {cell.name}"))
    return result


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

SHARD_NAMES = (
    ("tool_exit_a", "code"), ("tool_exit_b", "code"), ("report_valid", "flag"),
    ("summary_binds_files", "flag"), ("runs_identical", "flag"), ("seed_binds", "flag"),
    ("preset_hash_binds", "flag"), ("finding_count", "findings"), ("expectation_met", "flag"),
    ("heatmap_matches_model", "flag"), ("expansion_ok", "flag"))


def _all_missing(names: Any, reason: str) -> list[dict]:
    return [missing_observation(name, unit, reason) for name, unit in names]


def _flag(name: str, ok: bool, limit_source: str = "recomputed from raw bytes") -> dict:
    return observation(name, int(bool(ok)), "flag", kind="flag", rule="equals", limit=1,
                       limit_source=limit_source)


def _expectation(expect: Mapping[str, Any], report: Mapping[str, Any]) -> tuple[bool, list[str]]:
    reasons = []
    count = len(report["findings"])
    if expect["findings"] == "zero" and count != 0:
        reasons.append("findings-on-a-clean-shard")
    if expect["findings"] == "nonempty" and count == 0:
        reasons.append("positive-control-found-nothing")
    if "classes" in expect and len(report["classes"]) != expect["classes"]:
        reasons.append("class-count")
    if "selected_per_class" in expect and any(
            category.get("selected") != expect["selected_per_class"] for category in report["classes"]):
        reasons.append("selected-per-class")
    if "prop_anchors" in expect and report.get("prop_anchors") != expect["prop_anchors"]:
        reasons.append("prop-anchors")
    if "min_props_checked" in expect:
        props = report.get("props_checked")
        if type(props) is not int or props < expect["min_props_checked"]:
            reasons.append("props-checked")
    return not reasons, reasons


def _observe_shard(job: Job, files: Mapping[str, bytes]) -> dict:
    attributes = job.attributes
    raw_a, raw_b = files.get("run-a.json"), files.get("run-b.json")
    heat, summary_raw = files.get("heatmap.png"), files.get("summary.json")
    if raw_a is None:
        return observations_document(job.id, _all_missing(SHARD_NAMES, "run-a.json absent"))
    evidence: dict[str, Any] = {"cell": attributes["cell"], "report_sha256": sha256_hex(raw_a)}
    try:
        report = parse_report(raw_a)
    except SweepError as error:
        entries = _all_missing(SHARD_NAMES, f"report invalid: {error.reason}")
        entries = [entry for entry in entries if entry["name"] != "report_valid"]
        entries.append(_flag("report_valid", False))
        evidence["invalid"] = error.reason
        return observations_document(job.id, entries, evidence)
    entries = [_flag("report_valid", True)]
    entries.append(_flag("runs_identical", raw_b is not None and raw_a == raw_b)
                   if raw_b is not None
                   else missing_observation("runs_identical", "flag", "run-b.json absent"))
    # The summary only records what the shard driver claims; bind it to the real bytes.
    if summary_raw is None:
        for name, unit in SHARD_NAMES[:2] + (SHARD_NAMES[3],):
            entries.append(missing_observation(name, unit, "summary.json absent"))
    else:
        try:
            summary = loads_strict(summary_raw)
            runs = summary["runs"]
            exits = [item["exit_code"] for item in runs]
            binds = (summary["schema"] == SUMMARY_SCHEMA and len(runs) == 2
                     and runs[0]["sha256"] == sha256_hex(raw_a)
                     and raw_b is not None and runs[1]["sha256"] == sha256_hex(raw_b)
                     and runs[0]["length"] == len(raw_a) and runs[1]["length"] == len(raw_b))
            for name, code in (("tool_exit_a", exits[0]), ("tool_exit_b", exits[1])):
                entries.append(observation(name, code if type(code) is int else -1, "code",
                                           kind="code", rule="equals", limit=0,
                                           limit_source="sweep tool contract"))
            entries.append(_flag("summary_binds_files", binds))
        except (NativeBatchError, KeyError, IndexError, TypeError) as error:
            reason = getattr(error, "reason", type(error).__name__)
            entries += [observation("tool_exit_a", -1, "code", kind="code", rule="equals",
                                    limit=0, limit_source="sweep tool contract"),
                        observation("tool_exit_b", -1, "code", kind="code", rule="equals",
                                    limit=0, limit_source="sweep tool contract"),
                        _flag("summary_binds_files", False)]
            evidence["summary_invalid"] = reason
    options = report["options"]
    seed_ok = options["seed"] == job.seed and (
        job.sampling_seed is None or options.get("sampling_seed") == job.sampling_seed)
    entries.append(_flag("seed_binds", seed_ok, "planned seed and sampling seed"))
    pin = attributes.get("preset_content_hash")
    entries.append(_flag("preset_hash_binds", pin is None or report["preset_content_hash"] == pin,
                         "pinned preset content hash"))
    evidence.update(seed=options["seed"], sampling_seed=options.get("sampling_seed"),
                    preset_content_hash=report["preset_content_hash"],
                    build=report.get("build") if isinstance(report.get("build"), str) else None)
    count = len(report["findings"])
    expect = attributes["expect"]
    entries.append(observation("finding_count", count, "findings", rule="equals" if
                               expect["findings"] == "zero" else "at_least",
                               limit=0 if expect["findings"] == "zero" else 1,
                               limit_source="planned expectation"))
    met, reasons = _expectation(expect, report)
    entries.append(_flag("expectation_met", met, "planned expectation"))
    if reasons:
        evidence["expectation_failed"] = reasons
    for name in ("prop_anchors", "props_checked"):
        value = report.get(name)
        entries.append(observation(name, value, "count") if type(value) is int
                       else missing_observation(name, "count", f"report has no {name}"))
    model = region_model(report)
    severities = Counter(severity_of(f) for f in report["findings"])
    entries += [
        observation("sampled_regions", len(model["samples"]), "regions"),
        observation("finding_regions", len(model["findings"]), "regions"),
        observation("findings_severity_0", severities[0], "findings"),
        observation("findings_severity_1", severities[1], "findings"),
        observation("findings_severity_2", severities[2], "findings")]
    if heat is None:
        entries.append(missing_observation("heatmap_matches_model", "flag", "heatmap.png absent"))
    else:
        try:
            checked = check_heatmap(report, heat)
            entries += [_flag("heatmap_matches_model", True),
                        observation("heatmap_cells_checked", checked["cells"], "cells"),
                        observation("heatmap_sha256", checked["sha256"], "sha256", kind="digest")]
        except SweepError as error:
            entries.append(_flag("heatmap_matches_model", False))
            evidence["heatmap_refused"] = str(error)
    if "retained_sha256" in attributes:
        entries.append(_flag("matches_retained", sha256_hex(raw_a) == attributes["retained_sha256"],
                             "retained report bound at plan time"))
    try:
        children = child_jobs(job, raw_a)
    except SweepError as error:
        entries.append(_flag("expansion_ok", False))
        evidence["expansion_refused"] = error.reason
    else:
        entries += [_flag("expansion_ok", True),
                    observation("child_count", len(children), "captures"),
                    observation("child_set_digest", child_set_digest(children), "sha256",
                                kind="digest")]
        evidence["children"] = {child.id: child_identity(child.attributes, list(child.argv))
                                for child in children}
    return observations_document(job.id, entries, evidence)


CAPTURE_NAMES = (
    ("scene_binds_finding", "flag"), ("image_valid", "flag"), ("manifest_complete", "flag"),
    ("manifest_seed_matches", "flag"), ("manifest_position_matches", "flag"),
    ("manifest_forward_matches", "flag"), ("manifest_fov_matches", "flag"),
    ("manifest_resolution_matches", "flag"))
POSITION_TOLERANCE_M = 1e-4            # plus four float32 ulps of the coordinate
FORWARD_TOLERANCE_DEG = 0.02


def _float32(value: float) -> float:
    return struct.unpack("<f", struct.pack("<f", value))[0]


def _vector(value: Any, size: int = 3) -> list[float] | None:
    if (not isinstance(value, list) or len(value) != size
            or any(isinstance(item, bool) or not isinstance(item, (int, float))
                   or not math.isfinite(item) for item in value)):
        return None
    return [float(item) for item in value]


def _scene_matches(job: Job) -> bool:
    attributes = job.attributes
    scene = attributes["scene"]
    miniature = {"options": {"seed": scene["world_seed"]},
                 "preset_content_hash": attributes["preset_content_hash"],
                 "findings": [attributes["finding"]]}
    module = reporter()
    try:
        rebuilt, argv = module.capture_request(
            miniature, 0, client="{executable}", preset="{" + preset_logical(
                _preset_of(job)) + "}", save_root="{save_root}",
            scene_config="{" + attributes["scene_file"] + "}", screenshot=SCREENSHOT,
            extra=(("--runtime-root", "{dir_runtime_root}"),
                   ("--runtime-artifact-dir", "{runtime_artifact_dir}"),
                   ("--crash-dir", "{crash_dir}")))
    except (KeyError, TypeError, ValueError, OverflowError):
        return False
    return (rebuilt == scene and list(job.argv) == argv
            and sha256_hex(module.scene_bytes(rebuilt)) == attributes["scene_sha256"])


def _preset_of(job: Job) -> str:
    for name in job.attributes["watch_files"]:
        if name.startswith("sweep_preset_"):
            return name[len("sweep_preset_"):]
    raise SweepError("capture-without-preset", job.id)


def _observe_capture(job: Job, files: Mapping[str, bytes]) -> dict:
    attributes = job.attributes
    scene = attributes["scene"]
    entries = [_flag("scene_binds_finding", _scene_matches(job), "capture_request on the finding")]
    evidence: dict[str, Any] = {"cell": attributes["cell"], "index": attributes["index"],
                                "parent": attributes["parent"], "singleton": True,
                                "report_sha256": attributes["report_sha256"]}
    image = files.get(SCREENSHOT)
    size = None
    if image is None:
        entries.append(missing_observation("image_valid", "flag", "image absent"))
    else:
        try:
            width, height, start = native_images.parse_p6_header(image)
            if width * height > native_images.MAX_PIXELS:
                raise SweepError("image-too-large")
            if len(image) != start + 3 * width * height:
                raise SweepError("image-truncated-or-padded")
            size = (width, height)
            entries += [_flag("image_valid", True),
                        observation("image_width", width, "pixels"),
                        observation("image_height", height, "pixels"),
                        observation("image_sha256", sha256_hex(image), "sha256", kind="digest")]
        except NativeBatchError as error:
            entries.append(_flag("image_valid", False))
            evidence["image_refused"] = error.reason
    manifest_raw = files.get(MANIFEST)
    if manifest_raw is None:
        entries += [missing_observation(name, unit, "capture manifest absent")
                    for name, unit in CAPTURE_NAMES[2:]]
    else:
        try:
            manifest = loads_strict(manifest_raw)
            camera = manifest["camera"]
            complete = (manifest["status"] == "complete" and manifest["reason"] == "capture_finished"
                        and isinstance(manifest.get("finished_utc"), str))
            seed_ok = manifest["world_seed"] == scene["world_seed"]
            want = [_float32(item) for item in scene["camera"]["pos"]]
            position = _vector(camera["position"])
            position_ok = position is not None and all(
                abs(have - expect) <= POSITION_TOLERANCE_M + 4 * abs(expect) * 2 ** -23
                for have, expect in zip(position, want))
            finding = attributes["finding"]
            eye = [item / 1000 for item in finding["review_camera"]["position_mm"]]
            aim = [item / 1000 for item in finding["review_camera"]["target_mm"]]
            wanted = [t - o for t, o in zip(aim, eye)]
            forward = _vector(camera["forward"])
            forward_ok = False
            if forward is not None:
                lengths = math.sqrt(sum(v * v for v in forward)) * math.sqrt(sum(v * v for v in wanted))
                cosine = sum(a * b for a, b in zip(forward, wanted)) / lengths if lengths else -1
                forward_ok = math.degrees(math.acos(max(-1.0, min(1.0, cosine)))) <= FORWARD_TOLERANCE_DEG
            fov = camera["vertical_fov_degrees"]
            fov_ok = (not isinstance(fov, bool) and isinstance(fov, (int, float))
                      and abs(fov - _float32(float(scene["camera"]["fov"]))) <= 1e-4)
            resolution = manifest["resolution"]
            resolution_ok = size is not None and (resolution["width"], resolution["height"]) == size
            entries += [_flag("manifest_complete", complete),
                        _flag("manifest_seed_matches", seed_ok, "scene world_seed"),
                        _flag("manifest_position_matches", position_ok, "scene camera position"),
                        _flag("manifest_forward_matches", forward_ok, "finding target direction"),
                        _flag("manifest_fov_matches", fov_ok, "scene field of view")]
            entries.append(_flag("manifest_resolution_matches", resolution_ok, "image header")
                           if size is not None else missing_observation(
                               "manifest_resolution_matches", "flag", "no valid image"))
        except (NativeBatchError, KeyError, TypeError) as error:
            reason = getattr(error, "reason", type(error).__name__)
            entries += [_flag(name, False) for name, _ in CAPTURE_NAMES[2:]]
            evidence["manifest_refused"] = reason
    if size is not None:
        platform = attributes["platform"]
        key = {"issue": ISSUE, "seed": scene["world_seed"], "scene": attributes["scene_sha256"],
               "station": f"finding-{attributes['index']:05d}",
               "pose": [*scene["camera"]["pos"], scene["camera"]["yaw"], scene["camera"]["pitch"]],
               "fov": scene["camera"]["fov"], "time": "0.25", "weather": "none",
               "width": size[0], "height": size[1], "quality": "default", "platform": platform}
        evidence["image_key"] = native_images.validate_key(key)
    return observations_document(job.id, entries, evidence)


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    kind = job.attributes.get("kind")
    if kind == "shard":
        return _observe_shard(job, files)
    if kind == "capture":
        return _observe_capture(job, files)
    raise SweepError("unknown-sweep-job", job.id)


# --------------------------------------------------------------------------
# Reduction
# --------------------------------------------------------------------------

def _values(document: Mapping[str, Any] | None) -> dict[str, dict]:
    return {} if document is None else {item["name"]: item for item in document["observations"]}


def _judge(values: Mapping[str, dict], flags: tuple[str, ...], codes: tuple[str, ...] = ()) -> str:
    """fail on any false flag or non-zero code, else blocked on missing, else pass."""
    if not values:
        return "blocked"
    missing = False
    for name in flags + codes:
        entry = values.get(name)
        if entry is None or entry["status"] == "missing":
            missing = True
            continue
        if entry["value"] != (1 if name in flags else 0):
            return "fail"
    return "blocked" if missing else "pass"


SHARD_FLAGS = ("report_valid", "runs_identical", "summary_binds_files", "seed_binds",
               "preset_hash_binds", "expectation_met", "heatmap_matches_model")
CAPTURE_FLAGS = tuple(name for name, _ in CAPTURE_NAMES)


def reduce(plan: Plan, observations: Mapping[str, dict]) -> dict:
    jobs = [job for job in plan.jobs if job.family == FAMILY]
    children: dict[str, list[Job]] = defaultdict(list)
    for job in jobs:
        if job.attributes.get("kind") == "capture":
            children[job.attributes["parent"]].append(job)
    states: dict[str, str] = {}
    sealed: dict[str, Mapping[str, str]] = {}
    for job in jobs:
        if job.attributes.get("kind") != "shard":
            continue
        document = observations.get(job.id)
        values = _values(document)
        state = _judge(values, SHARD_FLAGS, ("tool_exit_a", "tool_exit_b"))
        if "matches_retained" in values and values["matches_retained"]["value"] == 0:
            state = "fail"
        planned = children.get(job.id, [])
        if document is not None and "report_valid" in values and values["report_valid"]["value"] == 1:
            expansion = values.get("expansion_ok")
            count = values.get("finding_count")
            if expansion is not None and expansion["value"] == 0:
                state = "fail" if state == "fail" else "blocked"
            elif count is not None and count["status"] == "observed":
                if count["value"] == 0 and planned:
                    state = "fail"                       # captures for a clean report
                elif count["value"] > 0 and not planned:
                    state = "fail" if state == "fail" else "blocked"  # child list not sealed
                elif planned:
                    digest = values.get("child_set_digest")
                    if digest is None or digest["value"] != child_set_digest(planned):
                        state = "fail"
            sealed[job.id] = (document.get("evidence") or {}).get("children", {})
        states[job.id] = state
    for job in jobs:
        if job.attributes.get("kind") != "capture":
            continue
        values = _values(observations.get(job.id))
        state = _judge(values, CAPTURE_FLAGS)
        parent = job.attributes["parent"]
        if parent in sealed and sealed[parent].get(job.id) != child_identity(
                job.attributes, list(job.argv)):
            state = "fail"                               # not the finding the report names
        states[job.id] = state
    return {"jobs": states}


# --------------------------------------------------------------------------
# Shard driver: the one process of a sweep job
# --------------------------------------------------------------------------

def run_shard(args: argparse.Namespace) -> int:
    out = Path(args.out)
    module = reporter(args.reporter)
    runs, ok = [], True
    for name in ("run-a", "run-b"):
        target = out / f"{name}.json"
        command = [args.tool, "--preset", args.preset, "--seed", str(args.seed)]
        if args.sampling_seed is not None:
            command += ["--sampling-seed", str(args.sampling_seed)]
        if args.samples_per_class is not None:
            command += ["--samples-per-class", str(args.samples_per_class)]
        if args.thin_roof_voxels is not None:
            command += ["--thin-roof-voxels", str(args.thin_roof_voxels)]
        command += ["--out", str(target)]
        record: dict[str, Any] = {"name": name, "timed_out": False}
        try:
            done = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, timeout=args.run_timeout, check=False)
            record.update(exit_code=done.returncode, stderr_bytes=len(done.stderr),
                          stderr_sha256=sha256_hex(done.stderr))
        except subprocess.TimeoutExpired:
            record.update(exit_code=-1, timed_out=True)
        except OSError as error:
            record.update(exit_code=-1, error=type(error).__name__)
        try:
            data = target.read_bytes()
            record.update(sha256=sha256_hex(data), length=len(data))
        except OSError:
            record.update(sha256="", length=0)
            ok = False
        ok = ok and record["exit_code"] == 0
        runs.append(record)
    if runs[0]["length"]:
        try:
            report = parse_report((out / "run-a.json").read_bytes())
            atomic_write_bytes(out / "heatmap.png", module.heatmap(report), exclusive=True)
        except (SweepError, ValueError, KeyError, OSError):
            ok = False
    else:
        ok = False
    summary = {"schema": SUMMARY_SCHEMA, "seed": args.seed, "sampling_seed": args.sampling_seed,
               "runs": runs, "status": "complete" if ok else "failed"}
    atomic_write_bytes(out / "summary.json", canonical_bytes(summary), exclusive=True)
    return 0 if ok else 1


# --------------------------------------------------------------------------
# Dry fixtures built from the real producers
# --------------------------------------------------------------------------

FIXTURE_HASH = "fixture0123456789a"


def _fixture_report(cell: Cell, findings: list[dict] | None = None) -> dict:
    classes = [{"class": name, "examined": 8, "selected": cell.extra.get("selected_per_class", 1),
                "skipped_reason": "", "samples": [{"x_mm": 1000 * (index + 1), "z_mm": 2000}],
                "finding_count": 0} for index, name in enumerate(CLASSES)]
    options = {"seed": cell.seed, "sampling_seed": cell.sampling_seed}
    report: dict[str, Any] = {
        "schema": REPORT_SCHEMA, "build": "fixture", "preset_content_hash": FIXTURE_HASH,
        "options": options, "prop_anchors": cell.extra.get("prop_anchors", 5),
        "props_checked": max(cell.extra.get("min_props_checked", 0), 40) + 10,
        "classes": classes, "findings": findings or []}
    for finding in report["findings"]:
        for category in classes:
            if category["class"] == finding["class"]:
                category["finding_count"] += 1
    return report


def _fixture_finding(index: int, x: int, z: int) -> dict:
    return {"class": "cave_mouth", "check_id": "thin_roof", "sample_index": index,
            "x_mm": x, "y_mm": 2000, "z_mm": z, "measured_mm": 500, "threshold_mm": 2000,
            "detail": "fixture", "no_ground_found": False,
            "review_camera": {"position_mm": [x + 3000, 7000, z + 4000],
                              "target_mm": [x, 2000, z], "fov_deg": 60}}


def _fixture_ppm(width: int = 4, height: int = 3) -> bytes:
    return b"P6\n%d %d\n255\n" % (width, height) + bytes(range(width * height * 3))


def fixture_manifest(job: Job, width: int = 4, height: int = 3) -> bytes:
    scene = job.attributes["scene"]
    finding = job.attributes["finding"]
    eye = [v / 1000 for v in finding["review_camera"]["position_mm"]]
    aim = [v / 1000 for v in finding["review_camera"]["target_mm"]]
    delta = [t - o for t, o in zip(aim, eye)]
    length = math.sqrt(sum(v * v for v in delta))
    manifest = {"schema": 1, "status": "complete", "reason": "capture_finished",
                "world_seed": scene["world_seed"], "started_utc": "2026-01-01T00:00:00Z",
                "finished_utc": "2026-01-01T00:00:01Z",
                "camera": {"position": [_float32(v) for v in scene["camera"]["pos"]],
                           "forward": [_float32(v / length) for v in delta],
                           "vertical_fov_degrees": _float32(float(scene["camera"]["fov"]))},
                "resolution": {"width": width, "height": height}}
    return canonical_bytes(manifest)


def shard_files(cell: Cell, report: dict) -> dict[str, bytes]:
    """The four outputs of a shard as the driver writes them, for fixtures and tests."""
    raw = canonical_bytes(report)
    run = {"exit_code": 0, "length": len(raw), "sha256": sha256_hex(raw), "timed_out": False}
    summary = {"schema": SUMMARY_SCHEMA, "seed": cell.seed, "sampling_seed": cell.sampling_seed,
               "runs": [{**run, "name": "run-a"}, {**run, "name": "run-b"}], "status": "complete"}
    return {"run-a.json": raw, "run-b.json": raw, "heatmap.png": reporter().heatmap(report),
            "summary.json": canonical_bytes(summary)}


def dry_fixtures() -> dict:
    lane = "dry-linux"
    clean = CELLS[0]
    control = CELLS[4]
    findings = [_fixture_finding(0, -1, 0), _fixture_finding(1, 515_000, -512_001)]
    control_report = _fixture_report(control, findings)
    control_raw = canonical_bytes(control_report)
    inputs = {
        "lanes": {lane: {"platform": "linux", "roles": {"python": {"requirement": "required"},
                                                          "client": {"requirement": "required"}}}},
        "families": {FAMILY: {"lane": lane,
                              "preset_hashes": {"flat_lands": FIXTURE_HASH, "default": FIXTURE_HASH},
                              "retained": {
            control.name: {"report": control_raw.decode("utf-8"), "sha256": sha256_hex(control_raw)}}}}}
    files: dict[str, dict[str, bytes]] = {}
    for cell in CELLS:
        report = control_report if cell is control else _fixture_report(cell)
        files[f"{lane}/{FAMILY}/{cell.name}"] = shard_files(cell, report)
    parent = Job(id=f"{lane}/{FAMILY}/{control.name}", family=FAMILY, issues=(ISSUE,),
                 kind="diagnostic", role="python", argv=("x",),
                 outputs=(), timeout_seconds=1, timeout_source="fixture", seed=control.seed,
                 attributes={"cell": control.name, "preset": control.preset, "capture_lane": lane,
                             "capture_platform": "linux", "capture_timeout": 1,
                             "capture_timeout_source": "fixture", "max_findings": DEFAULT_MAX_FINDINGS})
    for child in child_jobs(parent, control_raw):
        files[child.id] = {SCREENSHOT: _fixture_ppm(), MANIFEST: fixture_manifest(child)}
    first = f"{lane}/{FAMILY}/{clean.name}"
    flipped = dict(files[first])
    flipped["run-b.json"] = flipped["run-b.json"][:-2] + b"\x20\n"
    wrong_cell = dict(files[f"{lane}/{FAMILY}/{control.name}"])
    wrong_cell["heatmap.png"] = files[first]["heatmap.png"]
    first_child = f"{lane}/{FAMILY}/{control.name}.finding-00000"
    truncated = dict(files[first_child])
    truncated[SCREENSHOT] = truncated[SCREENSHOT][:-1]
    return {"inputs": inputs, "files": files,
            "broken": [{"name": "duplicate-run-byte", "job": first, "files": flipped},
                       {"name": "heatmap-of-another-world", "job": f"{lane}/{FAMILY}/{control.name}",
                        "files": wrong_cell},
                       {"name": "truncated-image", "job": first_child, "files": truncated},
                       {"name": "absent-report", "job": first, "files": {}}]}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    shard = commands.add_parser("shard", help="run one sweep shard twice and map its regions")
    shard.add_argument("--tool", required=True)
    shard.add_argument("--reporter", required=True)
    shard.add_argument("--preset", required=True)
    shard.add_argument("--seed", type=int, required=True)
    shard.add_argument("--sampling-seed", type=int)
    shard.add_argument("--samples-per-class", type=int)
    shard.add_argument("--thin-roof-voxels", type=int)
    shard.add_argument("--run-timeout", type=int, required=True)
    shard.add_argument("--out", required=True)
    args = parser.parse_args(argv)
    return run_shard(args)


FAMILY_CONTRACT = (recipes, observe, reduce, dry_fixtures)

if __name__ == "__main__":
    sys.exit(main())
