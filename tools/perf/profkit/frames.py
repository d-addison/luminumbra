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
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Sequence

from . import DOCUMENT_SCHEMA, TOOL_VERSION, environment, stats
from .analysis import classify_steps, split_tiers
from .steps import Step, period_of_steps

CPU_ZONES = ("sim", "stream", "render", "present", "foliage", "scatter", "rebake", "poll", "menu", "ui", "other")
MIN_FRAMES = 30
MAX_FILE_BYTES = 256 * 1024 * 1024
SOFTWARE = re.compile(r"llvmpipe|softpipe|swrast|software|d3d12 \(|microsoft basic render", re.IGNORECASE)
SLOWEST = 5
TOP_CAUSES = 3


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


@dataclass
class Capture:
    source: str
    frames: list[Frame]
    adapter: dict[str, Any] = field(default_factory=dict)
    notes: list[str] = field(default_factory=list)
    reasons: list[str] = field(default_factory=list)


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
        for row in csv.DictReader(_read_text(passes).splitlines()):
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


def _causes(frame: Frame) -> list[dict[str, Any]]:
    entries = [(f"cpu:{name}", ms) for name, ms in frame.cpu.items()] + [(f"gpu:{name}", ms) for name, ms in frame.gpu.items()]
    entries.sort(key=lambda item: -item[1])
    return [{"zone": name, "ms": round(ms, 3)} for name, ms in entries[:TOP_CAUSES]]


def analyze(capture: Capture) -> dict[str, Any]:
    frames = capture.frames
    cpu_names = sorted({name for frame in frames for name in frame.cpu})
    gpu_names = sorted({name for frame in frames for name in frame.gpu})
    total_ms = sum(frame.total_ms for frame in frames)
    gpu_sum = sum(sum(frame.gpu.values()) for frame in frames)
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
    if moderate:
        block["moderate_slow"] = {"count": len(moderate), "cost_ms_p50": stats.median(cost(moderate)), "cost_ms_max": max(cost(moderate)),
                                  "share_of_step_time_pct": round(100.0 * sum(cost(moderate)) / (total_ms or 1.0), 1)}
    versus = []
    for kind, names, pick in (("cpu", cpu_names, lambda f: f.cpu), ("gpu", gpu_names, lambda f: f.gpu)):
        for name in names:
            in_slow, in_typical = _mean(slow_frames, pick, name), _mean(typical_frames, pick, name)
            if slow_frames and in_slow - in_typical > 0:
                versus.append({"zone": f"{kind}:{name}", "slow_ms": round(in_slow, 3), "typical_ms": round(in_typical, 3),
                               "extra_ms": round(in_slow - in_typical, 3)})
    versus.sort(key=lambda row: -row["extra_ms"])
    block["slow_vs_typical"] = versus[:10]
    worst = sorted(frames, key=lambda frame: -frame.total_ms)[:SLOWEST]
    block["slowest"] = [{"frame": frame.index, "total_ms": round(frame.total_ms, 3), "doing": _causes(frame)} for frame in worst]
    cpu_rows = _table(frames, cpu_names, lambda f: f.cpu, total_ms)
    gpu_rows = _table(frames, gpu_names, lambda f: f.gpu, gpu_sum)
    rows_self = ([{"name": f"cpu:{row['name']}", "system": "client cpu", "ms": row["total_ms"], "pct": row["share_pct"]} for row in cpu_rows] +
                 [{"name": f"gpu:{row['name']}", "system": "client gpu", "ms": row["total_ms"], "pct": row["share_pct"]} for row in gpu_rows])
    unavailable = sorted({name for frame in frames for name in frame.gpu_unavailable})
    return {
        "samples": 0, "lost_samples": 0, "lost_fraction": 0.0, "sampled_cpu_ms": round(total_ms, 3),
        "frames": {"source": capture.source, "cpu_zones": cpu_rows, "gpu_passes": gpu_rows, "gpu_passes_unavailable": unavailable,
                   "gpu_total_ms": round(gpu_sum, 3), "adapter": capture.adapter},
        "overall": {"cpu_ms": round(total_ms, 3), "samples": 0, "functions_self": rows_self, "functions_inclusive": rows_self,
                    "systems_self": [{"name": "client cpu", "system": "", "ms": round(total_ms, 3), "pct": 100.0 if total_ms else 0.0},
                                     {"name": "client gpu", "system": "", "ms": round(gpu_sum, 3), "pct": 100.0 if gpu_sum else 0.0}],
                    "systems_inclusive": []},
        "threads": [], "warnings": list(capture.notes), "steps": block,
        "folded": {"all": [[f"frame;cpu;{row['name']}", row["total_ms"]] for row in cpu_rows],
                   "slow": [[f"frame;cpu;{name}", round(sum(f.cpu.get(name, 0.0) for f in slow_frames), 3)] for name in cpu_names
                            if slow_frames and any(name in f.cpu for f in slow_frames)],
                   "gpu": [[f"gpu;{row['name']}", row["total_ms"]] for row in gpu_rows], "dropped_ns": 0},
    }


def is_software(adapter: dict[str, Any]) -> bool:
    if adapter.get("software") is True:
        return True
    return bool(SOFTWARE.search(str(adapter.get("renderer") or "")))


def build_document(capture: Capture, *, name: str, commit: str | None, build_type: str | None, compiler: str | None,
                   cpu: str | None, load_busy_pct: float | None, quiet: bool | None, params: dict[str, str]) -> dict[str, Any]:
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
    return {
        "schema": DOCUMENT_SCHEMA, "tool_version": TOOL_VERSION, "kind": "frames",
        "status": "evaluated" if usable else "unevaluated", "reasons": reasons,
        "stamp": {"created_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "repo": environment.git_stamp(),
                  "binary": {"commit": commit, "build_type": build_type, "compiler": compiler, "adapter": capture.adapter},
                  "scenario": {"name": name, "description": "per-frame CPU zones and GPU pass timers of the client", "params": params},
                  "machine": {"cpu": cpu or "not recorded (read on another host)"},
                  "load": {"cpus": None, "machine_busy_pct": load_busy_pct, "quiet": quiet},
                  "profiler": {"event": capture.source, "frequency_hz": None}},
        "processes": [process], "work": {"frames": len(capture.frames)},
    }


def _ms(value: float) -> str:
    return f"{value:.2f} ms"


def render_text(document: dict[str, Any]) -> str:
    stamp = document["stamp"]
    scenario, binary, load = stamp["scenario"], stamp.get("binary") or {}, stamp["load"]
    adapter = binary.get("adapter") or {}
    lines = [f"Client frames of '{scenario['name']}': {document['status'].upper()}"]
    for reason in document.get("reasons", []):
        lines.append(f"  - {reason}")
    gpu = " ".join(str(adapter.get(key)) for key in ("vendor", "renderer") if adapter.get(key)) or "not recorded"
    lines.append(f"Graphics: {gpu}. Binary commit {binary.get('commit') or 'not recorded'}, build {binary.get('build_type') or '?'}, "
                 f"compiler {binary.get('compiler') or '?'}.")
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
    lines += ["", f"== client ({profile['frames']['source']}) ==",
              f"  Frames: {steps['count']}. Frame time: median {_ms(wall['p50'])}, p95 {_ms(wall['p95'])}, p99 {_ms(wall['p99'])}, "
              f"slowest {_ms(wall['max'])}."]
    slow = steps["slow"]["count"]
    if not slow:
        lines.append("  No hitches: every frame cost about the same.")
    else:
        line = (f"  HITCH: {slow} of {steps['count']} frames ({100.0 * slow / steps['count']:.1f} %) are slow (over "
                f"{_ms(steps['slow_threshold_ms'])}; a typical frame takes {_ms(steps['typical']['wall_ms']['p50'])}). "
                f"They make up {steps['slow_share_of_step_time_pct']:.0f} % of all frame time")
        pattern = steps.get("slow_pattern")
        if pattern and "every" in pattern:
            line += f" and recur every {pattern['every']} frames ({100 * pattern['agreement']:.0f} % of gaps agree)"
        lines.append(line + ".")
    moderate = steps.get("moderate_slow")
    if moderate:
        lines.append(f"  {moderate['count']} more frames were moderately slow ({_ms(moderate['cost_ms_p50'])}, up to "
                     f"{_ms(moderate['cost_ms_max'])}; {moderate['share_of_step_time_pct']:.1f} % of all frame time).")
    frames_block = profile["frames"]
    lines.append("  Where the CPU time of a frame goes (share of all frame time; p50 / p95 / p99 per frame):")
    for row in frames_block["cpu_zones"][:8]:
        d = row["ms"]
        lines.append(f"    {row['share_pct']:5.1f} %  {row['name']:<10} {d['p50']:.2f} / {d['p95']:.2f} / {d['p99']:.2f} ms")
    if frames_block["gpu_passes"]:
        lines.append(f"  Where the GPU time goes (share of the summed pass time, {frames_block['gpu_total_ms']:.0f} ms in all):")
        for row in frames_block["gpu_passes"][:10]:
            d = row["ms"]
            lines.append(f"    {row['share_pct']:5.1f} %  {row['name']:<14} {d['p50']:.2f} / {d['p95']:.2f} / {d['p99']:.2f} ms  ({row['frames']} frames)")
        if frames_block["gpu_passes_unavailable"]:
            lines.append(f"  No GPU time for some frames of: {', '.join(frames_block['gpu_passes_unavailable'])} (timers not ready, dropped or unsupported).")
    else:
        lines.append("  GPU time per pass: not available in this capture.")
    if steps["slow_vs_typical"]:
        lines.append("  Slow frames versus typical frames (extra time per frame, same zone):")
        for row in steps["slow_vs_typical"][:5]:
            lines.append(f"    +{row['extra_ms']:.2f} ms  {row['zone']}  ({row['slow_ms']:.2f} ms in a slow frame, {row['typical_ms']:.2f} ms in a typical one)")
    lines.append("  Slowest frames:")
    for row in steps["slowest"]:
        doing = ", ".join(f"{item['zone']} {item['ms']:.1f} ms" for item in row["doing"])
        lines.append(f"    frame {row['frame']}: {_ms(row['total_ms'])} -> {doing}")
    for warning in profile.get("warnings", []):
        lines.append(f"  Note: {warning}")
    return "\n".join(lines).rstrip() + "\n"
