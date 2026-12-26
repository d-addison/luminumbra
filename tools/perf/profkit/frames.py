"""Client frames: the per-frame CPU zones and per-pass GPU timers the client already writes, in the profile document format.

Two inputs, both written by the shipping client and both opt-in:

* `--frame-attribution-csv` + `--gpu-pass-timing` (a continuous run, for example `--profile-fly`): `logs/frame-attribution.csv` has one row per
  main-loop frame with its CPU buckets, `logs/pass-attribution.csv` has one row per pass per frame with the CPU submit time and the GPU time, keyed
  by the same frame number. They are joined here on that number; rows without one (boot and nested captures) are not part of a frame and are counted.
* `--render-benchmark FILE --render-benchmark-schema v3|v4`: `frame_samples` rows with wall, CPU submit, present, whole-frame GPU and per-pass GPU time.

Nothing is measured here: this reads those files, so it runs anywhere, and the graphics card is only needed to make them. Frame times are wall
clock, so they mean something only when the machine was quiet; the document says what load was recorded, or that none was.
"""

from __future__ import annotations

import csv
import json
import re
import time
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Sequence

from . import DOCUMENT_SCHEMA, TOOL_VERSION, environment, stats
from .analysis import classify_steps, split_tiers
from .nesting import VARIES, Nesting, Split
from .steps import Step, describe_pattern, period_of_steps

CPU_ZONES = ("sim", "stream", "render", "present", "foliage", "scatter", "rebake", "poll", "menu", "ui", "other")
MIN_FRAMES = 30
MAX_FILE_BYTES = 256 * 1024 * 1024
SOFTWARE = re.compile(r"llvmpipe|softpipe|swrast|software|d3d12 \(|microsoft basic render", re.IGNORECASE)
SLOWEST = 5
TOP_CAUSES = 3
READY_RUN = 20                # steady play starts at the first run of this many frames in which the simulation ran every frame
GPU_BOUND_RATIO = 1.25        # GPU time over CPU work: at least this is GPU-bound, at most its inverse is CPU-bound
RESIDUAL_MS = 1.0             # CPU zones must add up to the frame within this or 5 % ...
RESIDUAL_FRACTION = 0.05
RESIDUAL_FRAMES_PCT = 2.0     # ... in all but this share of frames
OVER_TIME_WINDOWS = 8
OVER_TIME_MIN_FRAMES = 40
OVER_TIME_MIN_MS = 0.5        # passes that never reach this in a window are left out of the over-time table, and smaller moves are 'flat'
OVER_TIME_ROWS = 10
MAX_GPU_ROWS = 18
MIN_ROW_SHARE_PCT = 0.5


class FramesError(ValueError):
    """Input that cannot be read as client frames."""


@dataclass
class Frame:
    index: int
    total_ms: float
    cpu: dict[str, float] = field(default_factory=dict)
    gpu: dict[str, float] = field(default_factory=dict)
    gpu_unavailable: set[str] = field(default_factory=set)
    gpu_frame_ms: float | None = None
    parent: dict[str, str] = field(default_factory=dict)   # pass -> parent pass as the engine recorded it ('' = top level)


@dataclass
class Capture:
    source: str
    frames: list[Frame]
    adapter: dict[str, Any] = field(default_factory=dict)
    notes: list[str] = field(default_factory=list)
    reasons: list[str] = field(default_factory=list)
    nesting_source: str = "source table (gpu_pass_nesting.json)"


def _read_text(path: Path) -> str:
    try:
        if path.stat().st_size > MAX_FILE_BYTES:
            raise FramesError(f"{path} is larger than {MAX_FILE_BYTES >> 20} MiB")
        return path.read_text(encoding="utf-8")
    except OSError as error:
        raise FramesError(f"cannot read {path}: {error}") from error


def _number(text: Any) -> float | None:
    try:
        value = float(text)
    except (TypeError, ValueError):
        return None
    return value if value == value and abs(value) != float("inf") else None


def read_logs(directory: Path) -> Capture:
    """The continuous capture in a client `logs/` directory."""
    attribution = directory / "frame-attribution.csv"
    if not attribution.is_file():
        raise FramesError(f"{attribution} not found (run the client with --frame-attribution-csv)")
    frames: dict[int, Frame] = {}
    for row in csv.DictReader(_read_text(attribution).splitlines()):
        index, total = _number(row.get("frame")), _number(row.get("frame_ms"))
        if index is None or total is None:
            continue
        frame = Frame(int(index), total)
        for zone in CPU_ZONES:
            value = _number(row.get(f"{zone}_ms"))
            if value is not None:
                frame.cpu[zone] = value
        frames[frame.index] = frame
    capture = Capture("frame-attribution", [])
    passes = directory / "pass-attribution.csv"
    if passes.is_file():
        unkeyed = joined = 0
        reader = csv.DictReader(_read_text(passes).splitlines())
        if "parent" in (reader.fieldnames or []):
            capture.nesting_source = "engine (the parent column of pass-attribution.csv)"
        for row in reader:
            key = _number(row.get("attribution_frame"))
            if key is None:
                unkeyed += 1
                continue
            frame = frames.get(int(key))
            if frame is None:
                continue
            name, gpu = row.get("pass", ""), _number(row.get("gpu_ms"))
            if gpu is None or row.get("status") != "ok":
                frame.gpu_unavailable.add(name)
            else:
                frame.gpu[name] = gpu
                if row.get("parent") is not None:
                    frame.parent[name] = row["parent"].strip()
                joined += 1
        if unkeyed:
            capture.notes.append(f"{unkeyed} pass rows belong to boot or nested capture presentations and are not part of a frame")
        if not joined:
            capture.reasons.append("no GPU pass time could be joined to a frame (all unavailable, dropped or unsupported)")
    else:
        capture.reasons.append("no pass-attribution.csv: GPU pass times are not part of this capture (run the client with --gpu-pass-timing)")
    capture.frames = [frames[key] for key in sorted(frames)]
    renderer = directory / "gpu-pass-timing.json"
    if renderer.is_file():
        try:
            capture.adapter = json.loads(_read_text(renderer)).get("gl_renderer") or {}
        except ValueError:
            capture.notes.append("gpu-pass-timing.json is not valid JSON; the adapter is unknown")
    else:
        capture.notes.append("no gpu-pass-timing.json: the adapter is unknown")
    return capture


def read_benchmark(path: Path) -> Capture:
    """A render benchmark artifact of schema v3 or v4."""
    try:
        report = json.loads(_read_text(path))
    except ValueError as error:
        raise FramesError(f"{path} is not valid JSON: {error}") from error
    schema = str(report.get("schema", ""))
    rows = report.get("frame_samples")
    if not isinstance(rows, list):
        raise FramesError(f"{path} has no frame_samples (schema {schema or 'unknown'}); record it with --render-benchmark-schema v3")
    capture = Capture(f"render-benchmark ({schema or 'unknown schema'})", [])
    capture.adapter = report.get("gl_renderer") or report.get("adapter") or {}
    for row in rows:
        wall = _number(row.get("frame_wall_ms"))
        if wall is None:
            capture.notes.append("a frame without a wall time was skipped")
            continue
        frame = Frame(int(row.get("frame", len(capture.frames))), wall)
        submit, present = _number(row.get("cpu_submit_ms")), _number(row.get("present_ms"))
        if submit is not None:
            frame.cpu["render"] = submit
        if present is not None:
            frame.cpu["present"] = present
        frame.cpu["other"] = max(0.0, wall - (submit or 0.0) - (present or 0.0))
        frame.gpu_frame_ms = _number(row.get("gpu_frame_ms"))
        for name, entry in (row.get("passes") or {}).items():
            if not isinstance(entry, dict) or not entry.get("issued"):
                continue
            value = _number(entry.get("ms"))
            if value is None:
                frame.gpu_unavailable.add(name)
            else:
                frame.gpu[name] = value
        capture.frames.append(frame)
    if not any(frame.gpu for frame in capture.frames):
        capture.reasons.append("no GPU pass time in any frame of the benchmark")
    return capture


def _table(frames: Sequence[Frame], names: Sequence[str], pick, whole: float) -> list[dict[str, Any]]:
    """One row per name: its time in the frames that have it, the share of `whole`, and its distribution."""
    rows = []
    for name in names:
        values = [pick(frame)[name] for frame in frames if name in pick(frame)]
        if not values:
            continue
        rows.append({"name": name, "frames": len(values), "total_ms": round(sum(values), 3),
                     "share_pct": round(100.0 * sum(values) / whole, 2) if whole else 0.0,
                     "ms": stats.distribution(values)})
    rows.sort(key=lambda row: -row["total_ms"])
    return rows


def _mean(frames: Sequence[Frame], pick, name: str) -> float:
    return sum(pick(frame).get(name, 0.0) for frame in frames) / len(frames) if frames else 0.0


def _causes(frame: Frame, split: Split | None) -> list[dict[str, Any]]:
    """What a frame spent its time on: CPU zones (disjoint) and GPU self time (so a pass is not listed together with the pass it sits in)."""
    gpu = split.self_ms if split else frame.gpu
    entries = [(f"cpu:{name}", ms) for name, ms in frame.cpu.items()] + [(f"gpu:{name}", ms) for name, ms in gpu.items()]
    entries.sort(key=lambda item: -item[1])
    return [{"zone": name, "ms": round(ms, 3)} for name, ms in entries[:TOP_CAUSES]]


def find_ready(frames: Sequence[Frame]) -> tuple[int | None, str]:
    """Position of the first steady-play frame, and the rule that found it.

    Start-up is loading screens, shader and tile loading: frames of seconds, and a far-world pass that grows as tiles arrive. Mixing them into the
    shares makes the first seconds the headline. The signal, best first: the simulation ran in every frame of a run of READY_RUN frames (the world
    is playable; the first frame of that run is the boundary); else the first frame that issued a G-buffer pass (the world is being drawn); else
    there is no split.
    """
    if any(frame.cpu.get("sim", 0.0) > 0.0 for frame in frames):
        for position in range(len(frames)):
            window = frames[position: position + READY_RUN]
            if all(frame.cpu.get("sim", 0.0) > 0.0 for frame in window):
                return position, f"the first of {READY_RUN} frames in a row in which the simulation ran (sim_ms > 0)"
    for position, frame in enumerate(frames):
        if "gbuffer" in frame.gpu:
            return position, "the first frame that drew the world (a G-buffer pass has a GPU time)"
    return None, "no frame shows the simulation running or the world being drawn"


def _startup_block(startup: Sequence[Frame], steady: Sequence[Frame], rule: str, note: str | None) -> dict[str, Any]:
    block: dict[str, Any] = {"split": bool(startup), "rule": rule, "frames": len(startup)}
    if note:
        block["note"] = note
    if startup:
        worst = max(startup, key=lambda frame: frame.total_ms)
        world = next((frame for frame in startup if "gbuffer" in frame.gpu), None)
        block.update({"first_frame": startup[0].index, "last_frame": startup[-1].index,
                      "wall_ms_total": round(sum(frame.total_ms for frame in startup), 1),
                      "wall_ms": stats.distribution([frame.total_ms for frame in startup]),
                      "worst_frame": worst.index, "worst_ms": round(worst.total_ms, 3),
                      "first_world_frame": world.index if world else None})
    if steady:
        block["steady_first_frame"] = steady[0].index
    return block


def _cpu_zone_check(frames: Sequence[Frame]) -> dict[str, Any]:
    """The CPU zones are meant to be disjoint and to add up to the frame (FrameAttribution.h). Say so when they do not."""
    residuals = [frame.total_ms - sum(frame.cpu.values()) for frame in frames if frame.cpu]
    if not residuals:
        return {"checked": False}
    off = [r for r, frame in zip(residuals, [f for f in frames if f.cpu]) if abs(r) > max(RESIDUAL_MS, RESIDUAL_FRACTION * frame.total_ms)]
    return {"checked": True, "median_residual_ms": round(stats.median(residuals), 3), "max_abs_residual_ms": round(max(abs(r) for r in residuals), 3),
            "frames_off": len(off), "frames": len(residuals), "disjoint": len(off) <= RESIDUAL_FRAMES_PCT / 100.0 * len(residuals)}


def _gpu_rows(frames: Sequence[Frame], splits: dict[int, Split], top_total: float) -> list[dict[str, Any]]:
    rows = []
    for name in sorted({name for frame in frames for name in frame.gpu}):
        have = [frame for frame in frames if name in frame.gpu]
        inclusive = [frame.gpu[name] for frame in have]
        own = [splits[frame.index].self_ms[name] for frame in have]
        parents = Counter(splits[frame.index].parent.get(name) for frame in have)
        parent = parents.most_common(1)[0][0]
        excluded = parent == VARIES
        rows.append({"name": name, "parent": None if parent is None else ("varies" if excluded else parent), "frames": len(have),
                     "total_ms": round(sum(inclusive), 3), "self_total_ms": round(sum(own), 3),
                     "inclusive_share_pct": round(100.0 * sum(inclusive) / top_total, 2) if top_total else 0.0,
                     "share_pct": None if excluded else (round(100.0 * sum(own) / top_total, 2) if top_total else 0.0),
                     "ms": stats.distribution(inclusive), "self_ms": stats.distribution(own)})
    rows.sort(key=lambda row: -row["self_total_ms"])
    return rows


def _gpu_folded(rows: Sequence[dict[str, Any]]) -> list[list[Any]]:
    """Folded stacks for the GPU flame graph: the real nesting, weighted by self time (so widths add up without double counting)."""
    parent = {row["name"]: row["parent"] for row in rows}

    def path(name: str) -> list[str]:
        chain, seen = [name], {name}
        while parent.get(chain[0]) not in (None, "varies") and parent[chain[0]] in parent and parent[chain[0]] not in seen:
            seen.add(parent[chain[0]])
            chain.insert(0, parent[chain[0]])
        if parent.get(chain[0]) == "varies":
            chain.insert(0, "(parent varies)")
        return chain

    return [[";".join(["gpu"] + path(row["name"])), row["self_total_ms"]] for row in rows if row["self_total_ms"] > 0]


def _verdict(frames: Sequence[Frame], splits: dict[int, Split]) -> dict[str, Any]:
    """GPU-bound or CPU-bound, from the steady frames: GPU time of the frame against the CPU's own work (the frame minus `present`, which is
    the CPU waiting for the GPU or the display)."""
    with_gpu = [frame for frame in frames if frame.gpu or frame.gpu_frame_ms is not None]
    if not with_gpu:
        return {"bound": "unknown", "why": "no GPU times in the steady frames, so GPU and CPU cannot be compared"}
    use_frame_total = sum(1 for frame in with_gpu if frame.gpu_frame_ms is not None) * 2 >= len(with_gpu)
    gpu = [(frame.gpu_frame_ms if use_frame_total and frame.gpu_frame_ms is not None else splits[frame.index].top_level_ms) for frame in with_gpu]
    work = [frame.total_ms - frame.cpu.get("present", 0.0) for frame in with_gpu]
    present = [frame.cpu.get("present", 0.0) for frame in with_gpu]
    wall = [frame.total_ms for frame in with_gpu]
    gpu_p50, work_p50, wall_p50 = stats.median(gpu), stats.median(work), stats.median(wall)
    ratio = gpu_p50 / work_p50 if work_p50 > 0 else None
    if ratio is None or ratio >= GPU_BOUND_RATIO:
        bound = "gpu"
    elif ratio <= 1.0 / GPU_BOUND_RATIO:
        bound = "cpu"
    else:
        bound = "balanced"
    return {"bound": bound, "frames": len(with_gpu), "gpu_ms_p50": round(gpu_p50, 3), "cpu_work_ms_p50": round(work_p50, 3),
            "present_ms_p50": round(stats.median(present), 3), "frame_ms_p50": round(wall_p50, 3),
            "ratio_gpu_to_cpu": None if ratio is None else round(ratio, 2), "ratio_needed": GPU_BOUND_RATIO,
            "gpu_slower_frames_pct": round(100.0 * sum(1 for g, w in zip(gpu, work) if g > w) / len(gpu), 1),
            "unexplained_ms_p50": round(max(0.0, wall_p50 - max(gpu_p50, work_p50)), 3),
            "gpu_source": "gpu_frame_ms (whole-frame GPU timer)" if use_frame_total else "sum of the top-level pass timers"}


def _over_time(frames: Sequence[Frame], splits: dict[int, Split]) -> dict[str, Any] | None:
    """Per-pass GPU time in consecutive windows of the whole run (start-up included): shows a pass that grows while tiles load."""
    with_gpu = [frame for frame in frames if frame.gpu]
    if len(with_gpu) < OVER_TIME_MIN_FRAMES:
        return None
    count = OVER_TIME_WINDOWS
    bounds = [round(i * len(with_gpu) / count) for i in range(count + 1)]
    windows = [with_gpu[bounds[i]:bounds[i + 1]] for i in range(count)]
    names = sorted({name for frame in with_gpu for name in frame.gpu})
    series: dict[str, list[float | None]] = {}
    for name in names:
        series[name] = [stats.median([f.gpu[name] for f in window if name in f.gpu]) if any(name in f.gpu for f in window) else None
                        for window in windows]
    series_rows = [{"name": "frame (wall)", "p50_ms": [round(stats.median([f.total_ms for f in window]), 3) for window in windows]},
                   {"name": "GPU top-level total", "p50_ms": [round(stats.median([splits[f.index].top_level_ms for f in window]), 3) for window in windows]}]
    for name in names:
        values = series[name]
        if max((v for v in values if v is not None), default=0.0) >= OVER_TIME_MIN_MS:
            series_rows.append({"name": name, "p50_ms": [None if v is None else round(v, 3) for v in values]})
    for row in series_rows:
        values = [v for v in row["p50_ms"] if v is not None]
        first, last = (values[0], values[-1]) if values else (0.0, 0.0)
        row["trend"] = ("rises" if last >= 2.0 * first and last - first >= OVER_TIME_MIN_MS else
                        "falls" if first >= 2.0 * last and first - last >= OVER_TIME_MIN_MS else "flat")
    series_rows[2:] = sorted(series_rows[2:], key=lambda row: -max(v for v in row["p50_ms"] if v is not None))
    return {"windows": [{"first_frame": w[0].index, "last_frame": w[-1].index, "frames": len(w)} for w in windows if w],
            "unit": "p50 of the pass's inclusive GPU ms in the window", "series": series_rows[:OVER_TIME_ROWS]}


def _runs(indices: Sequence[int]) -> list[tuple[int, int]]:
    runs: list[tuple[int, int]] = []
    for index in sorted(indices):
        if runs and index == runs[-1][1] + 1:
            runs[-1] = (runs[-1][0], index)
        else:
            runs.append((index, index))
    return runs


def analyze(capture: Capture) -> dict[str, Any]:
    nest = Nesting()
    all_frames = capture.frames
    splits = {frame.index: nest.split(frame.gpu, frame.parent) for frame in all_frames}
    ready, rule = find_ready(all_frames)
    note = None
    if ready is None or ready == 0:
        startup, frames = [], list(all_frames)
        note = ("no start-up split: " + rule) if ready is None else f"none found: {rule} already holds in the first frame"
    elif len(all_frames) - ready < MIN_FRAMES:
        startup, frames = [], list(all_frames)
        note = (f"no start-up split: only {len(all_frames) - ready} frames follow the first ready frame ({all_frames[ready].index}), "
                f"fewer than the {MIN_FRAMES} needed, so all frames are used")
    else:
        startup, frames = list(all_frames[:ready]), list(all_frames[ready:])
    cpu_names = sorted({name for frame in frames for name in frame.cpu})
    total_ms = sum(frame.total_ms for frame in frames)
    top_total = sum(splits[frame.index].top_level_ms for frame in frames)
    steps, start = [], 0
    for frame in frames:
        end = start + int(frame.total_ms * 1e6)
        steps.append(Step(0, 0, "frame", frame.index, start, max(end, start + 1), None))
        start = end
    typical, slow_all, threshold = classify_steps(steps, "wall")
    heavy, moderate = split_tiers(slow_all, "wall")
    by_index = {frame.index: frame for frame in frames}

    def cost(steps_: Sequence[Step]) -> list[float]:
        return [step.wall_ns / 1e6 for step in steps_]

    def frames_of(steps_: Sequence[Step]) -> list[Frame]:
        return [by_index[step.index] for step in steps_]

    slow_frames, typical_frames = frames_of(heavy), frames_of(typical + moderate)
    block: dict[str, Any] = {
        "source": "frames", "count": len(frames), "wall_ms": stats.distribution([frame.total_ms for frame in frames]),
        "slow_metric": "wall", "slow_threshold_ms": round(threshold / 1e6, 3),
        "typical": {"count": len(typical), "wall_ms": stats.distribution(cost(typical)) if typical else None},
        "slow": {"count": len(heavy), "wall_ms": stats.distribution(cost(heavy)) if heavy else None},
        "slow_share_of_step_time_pct": round(100.0 * sum(cost(heavy)) / (total_ms or 1.0), 1) if heavy else 0.0,
        "slow_pattern": period_of_steps(heavy) if heavy else None,
    }
    if heavy:
        runs = _runs([step.index for step in heavy])
        longest = max(runs, key=lambda run: run[1] - run[0])
        block["slow_runs"] = {"runs": len(runs), "longest_frames": longest[1] - longest[0] + 1, "longest_first": longest[0], "longest_last": longest[1]}
    if moderate:
        block["moderate_slow"] = {"count": len(moderate), "cost_ms_p50": stats.median(cost(moderate)), "cost_ms_max": max(cost(moderate)),
                                  "share_of_step_time_pct": round(100.0 * sum(cost(moderate)) / (total_ms or 1.0), 1)}
    versus = []

    def self_gpu(frame: Frame) -> dict[str, float]:
        return splits[frame.index].self_ms

    for kind, names, pick in (("cpu", cpu_names, lambda f: f.cpu), ("gpu", sorted({n for f in frames for n in f.gpu}), self_gpu)):
        for name in names:
            in_slow, in_typical = _mean(slow_frames, pick, name), _mean(typical_frames, pick, name)
            if slow_frames and in_slow - in_typical > 0:
                versus.append({"zone": f"{kind}:{name}", "slow_ms": round(in_slow, 3), "typical_ms": round(in_typical, 3),
                               "extra_ms": round(in_slow - in_typical, 3)})
    versus.sort(key=lambda row: -row["extra_ms"])
    block["slow_vs_typical"] = versus[:10]
    worst = sorted(frames, key=lambda frame: -frame.total_ms)[:SLOWEST]
    block["slowest"] = [{"frame": frame.index, "total_ms": round(frame.total_ms, 3), "doing": _causes(frame, splits[frame.index])} for frame in worst]
    cpu_rows = _table(frames, cpu_names, lambda f: f.cpu, total_ms)
    gpu_rows = _gpu_rows(frames, splits, top_total)
    rows_self = ([{"name": f"cpu:{row['name']}", "system": "client cpu", "ms": row["total_ms"], "pct": row["share_pct"]} for row in cpu_rows] +
                 [{"name": f"gpu:{row['name']}", "system": "client gpu", "ms": row["self_total_ms"], "pct": row["share_pct"]}
                  for row in gpu_rows if row["share_pct"] is not None])
    rows_inclusive = ([{"name": f"cpu:{row['name']}", "system": "client cpu", "ms": row["total_ms"], "pct": row["share_pct"]} for row in cpu_rows] +
                      [{"name": f"gpu:{row['name']}", "system": "client gpu", "ms": row["total_ms"], "pct": row["inclusive_share_pct"]} for row in gpu_rows])
    unavailable = sorted({name for frame in frames for name in frame.gpu_unavailable})
    unknown = sorted({name for frame in frames for name in splits[frame.index].unknown})
    broken = Counter(name for frame in frames for name in splits[frame.index].violations)
    warnings = list(capture.notes)
    if unknown:
        warnings.append("GPU passes with no known parent are counted as top-level, which can make shares too high: " + ", ".join(unknown))
    if broken:
        warnings.append("in some frames a pass took longer than the pass it sits in (timer noise or wrong nesting): " +
                        ", ".join(f"{name} ({count} frames)" for name, count in broken.most_common(5)))
    zones = _cpu_zone_check(frames)
    if zones.get("checked") and not zones["disjoint"]:
        warnings.append(f"the CPU zones do not add up to the frame time in {zones['frames_off']} of {zones['frames']} frames "
                        f"(largest gap {zones['max_abs_residual_ms']} ms): a zone may overlap another or be missing")
    return {
        "samples": 0, "lost_samples": 0, "lost_fraction": 0.0, "sampled_cpu_ms": round(total_ms, 3),
        "frames": {"source": capture.source, "cpu_zones": cpu_rows, "gpu_passes": gpu_rows, "gpu_passes_unavailable": unavailable,
                   "gpu_total_ms": round(top_total, 3), "adapter": capture.adapter,
                   "gpu_frame_ms": stats.distribution([splits[f.index].top_level_ms for f in frames if f.gpu]) if any(f.gpu for f in frames) else None,
                   "pass_times_are": "inclusive: a pass's time contains the passes inside it; self = inclusive minus those; shares use top-level passes only",
                   "nesting": {"source": capture.nesting_source, "unknown_passes": unknown,
                               "children_longer_than_parent": dict(broken), "cpu_zones": zones},
                   "steady": {"frames": len(frames), "first_frame": frames[0].index if frames else None, "last_frame": frames[-1].index if frames else None},
                   "startup": _startup_block(startup, frames, rule, note),
                   "verdict": _verdict(frames, splits), "over_time": _over_time(all_frames, splits)},
        "overall": {"cpu_ms": round(total_ms, 3), "samples": 0, "functions_self": rows_self, "functions_inclusive": rows_inclusive,
                    "systems_self": [{"name": "client cpu", "system": "", "ms": round(total_ms, 3), "pct": 100.0 if total_ms else 0.0},
                                     {"name": "client gpu", "system": "", "ms": round(top_total, 3), "pct": 100.0 if top_total else 0.0}],
                    "systems_inclusive": []},
        "threads": [], "warnings": warnings, "steps": block,
        "folded": {"all": [[f"frame;cpu;{row['name']}", row["total_ms"]] for row in cpu_rows],
                   "slow": [[f"frame;cpu;{name}", round(sum(f.cpu.get(name, 0.0) for f in slow_frames), 3)] for name in cpu_names
                            if slow_frames and any(name in f.cpu for f in slow_frames)],
                   "gpu": _gpu_folded(gpu_rows), "dropped_ns": 0},
    }


def is_software(adapter: dict[str, Any]) -> bool:
    if adapter.get("software") is True:
        return True
    return bool(SOFTWARE.search(str(adapter.get("renderer") or "")))




def build_document(capture: Capture, *, name: str, commit: str | None, build_type: str | None, compiler: str | None,
                   cpu: str | None, load_busy_pct: float | None, quiet: bool | None, params: dict[str, str],
                   build_record: dict[str, Any] | None = None) -> dict[str, Any]:
    """`build_record` (from environment.find_build_record) fills commit, build type and compiler that were not given as options."""
    record = build_record or {}
    commit, build_type, compiler = commit or record.get("commit"), build_type or record.get("build_type"), compiler or record.get("compiler")
    reasons = list(capture.reasons)
    if len(capture.frames) < MIN_FRAMES:
        reasons.append(f"only {len(capture.frames)} frames; at least {MIN_FRAMES} are needed for percentiles that mean anything")
    if is_software(capture.adapter):
        reasons.append("the renderer is software (or a translation layer): frame and GPU times do not describe the graphics card")
    profile = analyze(capture) if capture.frames else None
    # Missing GPU data leaves the CPU numbers valid (the reasons say so); a software or too-short capture is not evidence at all.
    usable = len(capture.frames) >= MIN_FRAMES and not is_software(capture.adapter)
    process = {"name": "client", "argv": None, "returncode": None, "wall_s": 0.0, "rusage": None, "timed_out": False,
               "artifact": {"frames": len(capture.frames)}, "reasons": reasons}
    if profile is not None:
        process["profile"] = profile
    steady = (profile or {}).get("frames", {}).get("steady", {}).get("frames", len(capture.frames))
    return {
        "schema": DOCUMENT_SCHEMA, "tool_version": TOOL_VERSION, "kind": "frames",
        "status": "evaluated" if usable else "unevaluated", "reasons": reasons,
        "stamp": {"created_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "repo": environment.git_stamp(),
                  "binary": {"commit": commit, "build_type": build_type, "compiler": compiler, "adapter": capture.adapter,
                             "build_record": record.get("path")},
                  "scenario": {"name": name, "description": "per-frame CPU zones and GPU pass timers of the client", "params": params},
                  "machine": {"cpu": cpu or "not recorded (read on another host)"},
                  "load": {"cpus": None, "machine_busy_pct": load_busy_pct, "quiet": quiet},
                  "profiler": {"event": capture.source, "frequency_hz": None}},
        "processes": [process], "work": {"frames": len(capture.frames), "steady_frames": steady, "startup_frames": len(capture.frames) - steady},
    }


def _ms(value: float) -> str:
    return f"{value:.2f} ms"


def _gpu_tree(rows: Sequence[dict[str, Any]]) -> list[tuple[int, dict[str, Any]]]:
    """The pass rows in tree order (children under their parent, biggest first) with their depth."""
    known = {row["name"] for row in rows}
    children: dict[str | None, list[dict[str, Any]]] = {}
    for row in rows:
        parent = row["parent"] if row["parent"] in known else (None if row["parent"] != "varies" else "varies")
        children.setdefault(parent, []).append(row)
    ordered: list[tuple[int, dict[str, Any]]] = []

    def walk(parent: str | None, depth: int) -> None:
        for row in sorted(children.get(parent, []), key=lambda r: -r["total_ms"]):
            ordered.append((depth, row))
            walk(row["name"], depth + 1)

    walk(None, 0)
    walk("varies", 0)
    return ordered


def _verdict_lines(verdict: dict[str, Any]) -> list[str]:
    bound = verdict.get("bound")
    if bound == "unknown":
        return [f"  VERDICT: unknown. {verdict.get('why', '')}."]
    gpu, work, wall = verdict["gpu_ms_p50"], verdict["cpu_work_ms_p50"], verdict["frame_ms_p50"]
    head = {"gpu": "GPU-bound", "cpu": "CPU-bound", "balanced": "neither clearly (GPU and CPU are within a factor of "
                                                                 f"{verdict['ratio_needed']:g} of each other)"}[bound]
    lines = [f"  VERDICT: {head}. Steady play, median frame {_ms(wall)}: the GPU needs {_ms(gpu)} ({verdict['gpu_source']}), the CPU does "
             f"{_ms(work)} of work (frame minus present). The GPU is the slower of the two in {verdict['gpu_slower_frames_pct']:.0f} % of frames."]
    if verdict["present_ms_p50"] >= 0.2 * wall:
        lines.append(f"    `present` ({_ms(verdict['present_ms_p50'])}) is the CPU waiting for the GPU or the display, not CPU work.")
    if verdict["unexplained_ms_p50"] >= 0.1 * wall:
        lines.append(f"    About {_ms(verdict['unexplained_ms_p50'])} of each frame is neither GPU time nor CPU work: a frame cap, vsync or GPU "
                     f"idle time. This capture does not say which.")
    return lines


def _startup_lines(startup: dict[str, Any], steady: dict[str, Any]) -> list[str]:
    if not startup.get("split"):
        return [f"  Start-up: not separated; every frame is counted as steady play ({startup.get('note') or startup.get('rule', '')})."]
    line = (f"  Start-up (frames {startup['first_frame']}-{startup['last_frame']}, {startup['frames']} frames, {startup['wall_ms_total'] / 1000:.1f} s; "
            f"ended by {startup['rule']}): left out of every number below except the over-time table. Worst start-up frame {startup['worst_frame']} "
            f"took {startup['worst_ms'] / 1000:.2f} s.")
    if startup.get("first_world_frame") is not None and startup["first_world_frame"] > startup["first_frame"]:
        line += f" The world was first drawn in frame {startup['first_world_frame']}."
    return [line, f"  Steady play: frames {steady['first_frame']}-{steady['last_frame']} ({steady['frames']} frames). Everything below is steady play."]


def render_text(document: dict[str, Any]) -> str:
    stamp = document["stamp"]
    scenario, binary, load = stamp["scenario"], stamp["binary"] or {}, stamp["load"]
    adapter = binary.get("adapter") or {}
    lines = [f"Client frames of '{scenario['name']}': {document['status'].upper()}"]
    for reason in document.get("reasons", []):
        lines.append(f"  - {reason}")
    gpu = " ".join(str(adapter.get(key)) for key in ("vendor", "renderer") if adapter.get(key)) or "not recorded"
    where = f" (from {binary['build_record']})" if binary.get("build_record") else ""
    missing = "" if binary.get("compiler") else " [no build record found next to the logs; pass --build-record performance-build.json from the build directory]"
    lines.append(f"Graphics: {gpu}. Binary commit {binary.get('commit') or 'not recorded'}, build {binary.get('build_type') or 'not recorded'}, "
                 f"compiler {binary.get('compiler') or 'not recorded'}{where}.{missing}")
    if load.get("machine_busy_pct") is None:
        lines.append("Load during the run: NOT recorded. Frame times are wall-clock; trust them only if the machine was quiet and the card was booked.")
    else:
        lines.append(f"Load during the run: {load['machine_busy_pct']:.0f} % busy, {'quiet' if load.get('quiet') else 'NOT quiet: frame times are unreliable'}.")
    process = document["processes"][0]
    profile = process.get("profile")
    if not profile:
        lines.append("No frames were read.")
        return "\n".join(lines) + "\n"
    steps = profile["steps"]
    wall = steps["wall_ms"]
    frames_block = profile["frames"]
    lines += ["", f"== client ({frames_block['source']}) =="]
    lines += _verdict_lines(frames_block.get("verdict") or {"bound": "unknown", "why": "no verdict in this document"})
    lines += _startup_lines(frames_block.get("startup") or {}, frames_block.get("steady") or {"frames": steps["count"]})
    lines.append(f"  Frames: {steps['count']}. Frame time: median {_ms(wall['p50'])}, p95 {_ms(wall['p95'])}, p99 {_ms(wall['p99'])}, "
                 f"slowest {_ms(wall['max'])}.")
    slow = steps["slow"]["count"]
    if not slow:
        lines.append("  No hitches: every frame cost about the same.")
    else:
        line = (f"  HITCH: {slow} of {steps['count']} frames ({100.0 * slow / steps['count']:.1f} %) are slow (over "
                f"{_ms(steps['slow_threshold_ms'])}; a typical frame takes {_ms(steps['typical']['wall_ms']['p50'])}). "
                f"They make up {steps['slow_share_of_step_time_pct']:.0f} % of all frame time")
        pattern = steps.get("slow_pattern")
        runs = steps.get("slow_runs")
        if pattern and "every" in pattern:
            line += " and " + describe_pattern(pattern, "frames")
        elif runs and runs["longest_frames"] * 2 >= slow and runs["longest_frames"] > 1:
            line += (f"; most of them are consecutive (frames {runs['longest_first']}-{runs['longest_last']}): one slow stretch, "
                     f"not a hitch that comes back")
        else:
            line += "; no regular spacing"
        lines.append(line + ".")
    moderate = steps.get("moderate_slow")
    if moderate:
        lines.append(f"  {moderate['count']} more frames were moderately slow ({_ms(moderate['cost_ms_p50'])}, up to "
                     f"{_ms(moderate['cost_ms_max'])}; {moderate['share_of_step_time_pct']:.1f} % of all frame time).")
    lines.append("  Where the CPU time of a frame goes (share of all frame time; p50 / p95 / p99 per frame; the zones do not overlap):")
    for row in frames_block["cpu_zones"][:8]:
        d = row["ms"]
        lines.append(f"    {row['share_pct']:5.1f} %  {row['name']:<10} {d['p50']:.2f} / {d['p95']:.2f} / {d['p99']:.2f} ms")
    if frames_block["gpu_passes"]:
        total = frames_block["gpu_total_ms"]
        top = frames_block.get("gpu_frame_ms") or {}
        lines.append(f"  Where the GPU time goes. Pass times are inclusive (a pass contains the passes indented under it); shares are of the "
                     f"top-level passes only, {total:.0f} ms in all"
                     + (f", per frame p50 {top['p50']:.2f} / p95 {top['p95']:.2f} / p99 {top['p99']:.2f} ms" if top else "") + ":")
        lines.append("    in frame   own share  pass                          inclusive p50 / p95 / p99      self p50")
        shown = 0
        for depth, row in _gpu_tree(frames_block["gpu_passes"]):
            if row["inclusive_share_pct"] < MIN_ROW_SHARE_PCT or shown >= MAX_GPU_ROWS:
                continue
            shown += 1
            d, own = row["ms"], row["self_ms"]
            own_share = "    n/a" if row["share_pct"] is None else f"{row['share_pct']:5.1f} %"
            lines.append(f"    {row['inclusive_share_pct']:5.1f} %   {own_share}   {'  ' * depth + row['name']:<28} "
                         f"{d['p50']:7.2f} / {d['p95']:7.2f} / {d['p99']:7.2f} ms    {own['p50']:.2f} ms")
        hidden = len(frames_block["gpu_passes"]) - shown
        if hidden > 0:
            lines.append(f"    ... {hidden} smaller passes not shown (under {MIN_ROW_SHARE_PCT:g} % of the frame, or past the first {MAX_GPU_ROWS}); all are in the JSON.")
        if frames_block["gpu_passes_unavailable"]:
            lines.append(f"  No GPU time for some frames of: {', '.join(frames_block['gpu_passes_unavailable'])} (timers not ready, dropped or unsupported).")
    else:
        lines.append("  GPU time per pass: not available in this capture.")
    over = frames_block.get("over_time")
    if over:
        lines.append("  Over the whole run, start-up included (p50 ms per window of frames; how the cost moves as the world loads):")
        header = " ".join(f"{w['first_frame']:>6}" for w in over["windows"])
        lines.append(f"    {'first frame of window':<24} {header}")
        for row in over["series"]:
            cells = " ".join(f"{'-':>6}" if v is None else f"{v:6.1f}" for v in row["p50_ms"])
            mark = {"rises": "  <- rises", "falls": "  <- falls", "flat": ""}[row["trend"]]
            lines.append(f"    {row['name']:<24} {cells}{mark}")
    if steps["slow_vs_typical"]:
        lines.append("  Slow frames versus typical frames (extra time per frame, same zone; GPU passes by self time):")
        for row in steps["slow_vs_typical"][:5]:
            lines.append(f"    +{row['extra_ms']:.2f} ms  {row['zone']}  ({row['slow_ms']:.2f} ms in a slow frame, {row['typical_ms']:.2f} ms in a typical one)")
    lines.append("  Slowest frames:" if not (frames_block.get("startup") or {}).get("split") else "  Slowest frames (steady play only):")
    for row in steps["slowest"]:
        doing = ", ".join(f"{item['zone']} {item['ms']:.1f} ms" for item in row["doing"])
        lines.append(f"    frame {row['frame']}: {_ms(row['total_ms'])} -> {doing}")
    for warning in profile.get("warnings", []):
        lines.append(f"  Note: {warning}")
    return "\n".join(lines).rstrip() + "\n"
