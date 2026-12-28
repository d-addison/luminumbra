"""Validate a perf_lever_timing sweep and report paired off-minus-on pass costs.

The regressions object maps each lever to the clocks with a wholly negative
band. Exit 1 indicates a regression or refused attribution, and exit 2
indicates invalid input. Exit 1 still includes every attributed delta.
"""

import argparse
import json
import math
from pathlib import Path
from statistics import fmean, median
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gl_renderer import require_gl_renderer


PASSES = {
    "static_prop_spatial": "gbuffer",
    "water_caustics_skip": "water",
    "opaque_copy_prune": "opaque_snapshot",
    "sky_lut_async_readback": "sky_view_refresh",
}
COUNTERS = {
    "gbuffer": ("population", "candidates", "cells"),
    "water": ("caustics_draws",),
    "opaque_snapshot": ("copies",),
    "sky_view_refresh": ("submitted", "adopted", "synchronous"),
}
PATH = [[-90 + 30 * i, -10, (0.04, 0.10, 0.16)[i // 2]] for i in range(6)]


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def finite(value):
    return type(value) in (float, int) and abs(value) < 2**64 and math.isfinite(value)


def matches_path(path):
    # The renderer supplies float32 poses. Allow their roundoff when promoted
    # to JSON doubles, while checking every sample in playback order.
    return (isinstance(path, list) and len(path) == len(PATH)
            and all(isinstance(pose, list) and len(pose) == 3
                    and all(finite(x) and math.isclose(x, expected, rel_tol=6e-8)
                            for x, expected in zip(pose, target))
                    for pose, target in zip(path, PATH)))


def paired_runs(report):
    require(isinstance(report, dict) and report.get("schema") == "luminumbra.perf_lever_timing.v1",
            "expected luminumbra.perf_lever_timing.v1")
    eye = report.get("eye")
    tick = report.get("tick")
    require(report.get("preset") == "flat_lands" and report.get("seed") == 424242
            and type(tick) is int and 0 <= tick < 2**64
            and isinstance(eye, list) and len(eye) == 3 and all(map(finite, eye))
            and matches_path(report.get("path")), "unexpected world or camera path")
    rounds = report.get("rounds")
    require(isinstance(rounds, list) and len(rounds) == 8, "expected eight measured rounds")
    pairs = []
    for runs in rounds:
        require(isinstance(runs, list) and len(runs) == 5, "incomplete round")
        arms = {}
        for i, run in enumerate(runs):
            require(isinstance(run, dict), "invalid run")
            off, frames = run.get("off"), run.get("frames")
            require(isinstance(off, str) and (off == "" if i == 0 else off in PASSES)
                    and off not in arms, "expected baseline then one of each off arm")
            require(isinstance(frames, list) and len(frames) == len(PATH)
                    and all(isinstance(frame, dict) for frame in frames), "incomplete path")
            arms[off] = frames
        pairs.append(arms)
    return pairs


def work(frame, name):
    data = frame.get(name)
    require(isinstance(data, dict), f"missing {name}")
    values = tuple(data.get(key) for key in COUNTERS[name])
    require(all(type(x) is int and 0 <= x < 2**64 for x in values),
            f"invalid or missing {name} counters")
    return values


def prove(name, baseline, variant):
    reduced = False
    for i, (on, off) in enumerate(zip(baseline, variant)):
        before, after = work(on, name), work(off, name)
        if name == "gbuffer":
            population, candidates, cells = before
            require(0 <= candidates <= population and cells > 0
                    and after == (population, population, 0),
                    "expected indexed query vs full scan of the same population")
            reduced |= candidates < population
        elif name == "sky_view_refresh":
            update = int(i % 2 == 0)
            require(before == (update, 1 - update, 0) and after == (0, 0, update),
                    "expected deferred submission and adoption vs same-frame GPU readback")
        else:
            require(before == (0,) and after == (1,),
                    f"expected skipped vs executed {name} work")
        for other in COUNTERS:
            if other != name:
                require(work(on, other) == work(off, other), f"unrelated {other} work changed")
    if name == "gbuffer":
        require(reduced, "no candidates rejected over the path")


def mean_ms(frames, name, clock):
    values = [frame[name].get(clock) for frame in frames]
    require(all(finite(x) and x >= 0 for x in values), f"invalid {name} {clock}")
    return fmean(values)


def paired_band(deltas):
    return {"delta": median(deltas), "band": [min(deltas), max(deltas)]}


def regressed_clocks(entry, clocks):
    # A tie in even one pair keeps the upper bound at or above zero.
    return [clock for clock in clocks if entry[clock]["band"][1] < 0]


def summarize(report, *, allow_software_renderer=False):
    renderer = require_gl_renderer(report, allow_software_renderer=allow_software_renderer)
    pairs = paired_runs(report)
    result = {"schema": "luminumbra.perf_lever_deltas.v1", "rounds": len(pairs),
              "gl_renderer": renderer,
              "method": "off minus on, median and range of paired path means (ms/frame)",
              "levers": {}, "refused": {}, "regressions": {}}
    for lever, name in PASSES.items():
        try:
            for arms in pairs:
                prove(name, arms[""], arms[lever])
            entry = {"pass": name}
            clocks = ("cpu_ms", "gpu_ms")
            for clock in clocks:
                deltas = [mean_ms(arms[lever], name, clock) - mean_ms(arms[""], name, clock)
                          for arms in pairs]
                entry[clock] = paired_band(deltas)
            result["levers"][lever] = entry
            regressions = regressed_clocks(entry, clocks)
            if regressions:
                result["regressions"][lever] = regressions
        except ValueError as error:
            result["refused"][lever] = str(error)
    return result


def unique_object(items):
    obj = dict(items)
    require(len(obj) == len(items), "duplicate JSON field")
    return obj


# These switches affect allocation, program link or world lifetime. Compare
# independent v3 processes, never flip one mid-frame in the flat-lands probe.
FLIGHT = (Path(__file__).parent / "fixtures/surface-flight.traversal").read_text(encoding="utf-8")
LADDER_CLOCKS = ("cpu_far_session_ms", "cpu_far_wait_ms", "cpu_far_pump_ms",
                 "cpu_far_submit_ms", "cpu_submit_ms", "present_ms", "gpu_frame_ms", "frame_wall_ms")
LADDER_PASSES = ("gbuffer", "shadow", "lighting", "depth_blit_to_lighting", "cloud_dome",
                 "cloud_composite", "ssao", "ssao_blur")
UNIFORM = "far_mdi"
MAPPED = "far_unmapped_geometry"
REFERENCE = "far_flat_records"
PREPARATION = "draw_preparation_reuse"
SINGLES = ("far_copy_wait", REFERENCE, "far_pool_split", "far_visibility", "shadow_reuse",
           "ladder_sky_skip", "cloud_reuse", "ssao_fast_filter", "gpu_timer_poll",
           PREPARATION, UNIFORM, MAPPED)
PAIRS = {name: ("", name) for name in SINGLES}
PAIRS.update({
    "mdi/flat": ("", REFERENCE),
    "mdi/pool": ("", "far_pool_split"),
    "mdi/storage": ("", MAPPED),
    "mdi/reference-storage": (REFERENCE, REFERENCE + "," + MAPPED),
    "mdi/mapped-flat": (MAPPED, REFERENCE + "," + MAPPED),
    "mdi/reference-vs-uniform": (UNIFORM, REFERENCE),
    "uniform/flat": (UNIFORM, UNIFORM + "," + REFERENCE),
    "uniform/pool": (UNIFORM, UNIFORM + ",far_pool_split"),
    "uniform/storage": (UNIFORM, UNIFORM + "," + MAPPED),
})


def ladder_order(pairs=PAIRS):
    first = list(dict.fromkeys(arm for pair in pairs.values() for arm in pair))
    return first + first[::-1]


def distribution(values):
    ordered = sorted(values)
    return {"mean": fmean(ordered), **{
        f"p{p}": ordered[math.ceil(len(values)*p/100)-1] for p in (50, 95, 99)}}


def preparation_counts(preparation, off, ticks):
    for field in ("snapshots_reused", "snapshots_rebuilt", "water_lists_reused",
                  "water_lists_rebuilt", "water_scans_skipped"):
        require(type(preparation[field]) is int and preparation[field] >= 0,
                f"invalid preparation count {field}")
    require(preparation["water_lists_reused"] + preparation["water_lists_rebuilt"] >= ticks,
            "incomplete water preparation counts")
    if PREPARATION in off.split(","):
        require(not any(preparation[field] for field in
                        ("snapshots_reused", "water_lists_reused", "water_scans_skipped")),
                "unexpected reuse in disabled arm")
    return preparation


def ladder_run(report, off, ticks, *, allow_software_renderer=False):
    renderer = require_gl_renderer(report, allow_software_renderer=allow_software_renderer)
    require(report["schema"] == "luminumbra.render_benchmark.v3" and report["frames"] == ticks
            and report["warmup_frames"] == 400, "expected full v3 flight with 400 warmup frames")
    work = report["workload"]
    require(work["script"] == FLIGHT and len(work["camera_samples"]) == work["actual_ticks"] == ticks,
            "wrong traversal")
    require((report["width"], report["height"]) in ((3840, 1600), (3440, 1440))
            and report["profile"]["name"] == "quality", "unexpected size or profile")
    identity = {k: report[k] for k in ("width", "height", "profile", "settings",
                                       "ssao_quality", "cloud_quality")}
    identity.update(gl_renderer=renderer, camera_samples=work["camera_samples"])
    expected = {"cli:--far-ladder-diagnostics": "true"}
    if off:
        expected["env:LUMIN_PERF_LEVERS_OFF"] = off
    for key in ("active", "declared"):
        require(report["debug_overrides"][key] == expected, f"expected {key} overrides {expected}")
    samples = report["frame_samples"]
    world = report["far_world"]["frames"]
    measured = [f for f in report["far_budget"]["frames"] if f["timing_frame"] is not None]
    require(len(samples) == len(world) == len(measured) == ticks, "missing flight frames")
    clocks = {name: [] for name in LADDER_CLOCKS + LADDER_PASSES}
    signatures = []
    ordinary = []
    per_tier = {}
    target_serials = set()
    meshing_waits = []
    counters = dict(indices=0, draws=0, uploaded=0, unsettled=0, mdi_commands=0, mdi_indices=0)
    for index, (row, state, budget) in enumerate(zip(samples, world, measured)):
        require(row["frame"] == row["gpu_frame"] == state["frame"] == budget["timing_frame"]
                == index + 400, "unpaired frame")
        require(state["effective_mode"] == "ladder" and state["submission_refusal"] == "None"
                and state["refusal"] == "None", "ladder refused")
        require(not state["suppressed"] and state["source_error"] == state["capture_error"] == 0,
                "suppressed ladder or source failure")
        target_serials.add(state["target_serial"])
        counters["unsettled"] += int(not state["coverage_settled"])
        for name in LADDER_CLOCKS:
            clocks[name].append(row[name])
        for name in LADDER_PASSES:
            timing = row["passes"][name]
            require(timing["issued"] is True, f"unissued {name}")
            clocks[name].append(timing["ms"])
        require(all(finite(v[-1]) and v[-1] >= 0 for v in clocks.values()), "invalid timing")
        if state["streaming"]["meshing_outstanding"]:
            meshing_waits.append(row["cpu_far_wait_ms"])
        if row["cpu_submit_ms"] < row["gpu_frame_ms"]:
            ordinary.append(row["present_ms"])
        tiers = tuple((t["tier"], t["draws"], t["indices"], t["work"]["uploaded"])
                      for t in budget["tiers"])
        require(tiers and all(t["draw_refusals"] == 0 for t in budget["tiers"]) and
                all(type(x) is int and x >= 0 for tier in tiers for x in tier), "invalid tier work")
        require(tuple(t[0] for t in tiers) == (1, 2, 3, 4, 5), "incomplete tier set")
        signatures.append((state["target_serial"], state["serving_serial"], state["world_epoch"],
                           state["serving_committed_generation"], state["coverage_settled"], tiers))
        for tier, draws, indices, uploads in tiers:
            total = per_tier.setdefault(tier, dict(draws=0, indices=0, uploaded=0))
            total["draws"] += draws
            total["indices"] += indices
            total["uploaded"] += uploads
        for column, name in enumerate(("draws", "indices", "uploaded"), 1):
            counters[name] += sum(t[column] for t in tiers)
        commands, indices = row["far_mdi_commands"], row["far_mdi_indices"]
        require(type(commands) is int and type(indices) is int and commands >= 0
                and indices >= 3 * commands and bool(commands) == bool(indices), "bad MDI counts")
        counters["mdi_commands"] += commands
        counters["mdi_indices"] += indices
    require(counters["indices"] and bool(counters["mdi_commands"]) == (UNIFORM not in off.split(",")),
            "no submitted indices or unexpected MDI participation")
    stats = {k: distribution(v) for k, v in clocks.items()}
    averages = ["sim_tick_ms", "streaming_ms", "render_frame_wall_ms"]
    if "draw_preparation" in report:
        stats["draw_preparation"] = preparation_counts(report["draw_preparation"], off, ticks)
        averages.append("cpu_prepare_ms")
    for name in averages:
        value = report["avg"][name]
        require(finite(value) and value >= 0, f"invalid {name}")
        stats[name] = {"mean": value}
    stats.update(off=off, **counters, tiers=per_tier, target_serials=sorted(target_serials),
                 meshing_frames=len(meshing_waits),
                 wait_during_meshing_ms=distribution(meshing_waits) if meshing_waits else None,
                 cpu_shorter_frames=len(ordinary),
                 present_when_cpu_shorter_ms=distribution(ordinary) if ordinary else None)
    return identity, stats, clocks, signatures


def ladder_summary(reports, ticks=1800, *, allow_software_renderer=False):
    pairs = PAIRS
    order = ladder_order()
    runs, data = [], {}
    identity = None
    for i, report in enumerate(reports):
        # Archived sweeps predate both the extra arm and its counters.
        if i == 0 and "draw_preparation" not in report:
            pairs = {key: pair for key, pair in PAIRS.items() if key != PREPARATION}
            order = ladder_order(pairs)
        require(("draw_preparation" in report) == (PREPARATION in pairs),
                "mixed preparation reporting")
        require(i < len(order), "extra arm")
        off = order[i]
        current, stats, clocks, signatures = ladder_run(
            report, off, ticks, allow_software_renderer=allow_software_renderer)
        require(identity is None or identity == current, "different host, settings or camera path")
        identity = current
        runs.append(stats)
        data.setdefault(off, []).append((clocks, signatures))
    require(len(runs) == len(order), "incomplete mirror")
    levers = {}
    regressions = {}
    for name, (on, off) in pairs.items():
        paired = list(zip(data[on], data[off]))
        matches = [[i for i, (a, b) in enumerate(zip(left[1], right[1])) if a == b]
                   for left, right in paired]
        entry = dict(on=on, off=off, matched_frames=list(map(len, matches)))
        for key in LADDER_CLOCKS + LADDER_PASSES:
            deltas = [fmean(b[0][key]) - fmean(a[0][key]) for a, b in paired]
            matched = [fmean(b[0][key][i] - a[0][key][i] for i in indices) if indices else None
                       for (a, b), indices in zip(paired, matches)]
            entry[key] = dict(paired_band(deltas), halves=deltas, matched=matched)
        levers[name] = entry
        # Only single switches isolate a default lever. Conditional MDI arms
        # and the breakdown of frame time remain diagnostic.
        if name in SINGLES:
            losses = regressed_clocks(entry, ("cpu_submit_ms", "gpu_frame_ms"))
            if losses:
                regressions[name] = losses
    return dict(schema="luminumbra.ladder_lever_deltas.v1", gl_renderer=identity["gl_renderer"],
                width=identity["width"], height=identity["height"],
                runs=runs, levers=levers, regressions=regressions,
                method="off minus on, paired half means in ms/frame", refused={})


def read_reports(directory):
    for path in sorted(directory.glob("*/far-mdi.json")):
        with path.open(encoding="utf-8") as stream:
            yield json.load(stream, object_pairs_hook=unique_object)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path, nargs="?")
    parser.add_argument("--allow-software-renderer", action="store_true",
                        help="allow software and Mesa D3D12 renderers for structural fixtures only")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--ladder", action="store_true", help="directory of mirrored v3 arms")
    mode.add_argument("--ladder-order", action="store_true", help="print the ordered off lists")
    args = parser.parse_args(argv)
    if args.ladder_order:
        print(json.dumps(ladder_order()))
        return 0
    if args.report is None:
        parser.error("expected a report or ladder directory")
    try:
        if args.ladder:
            result = ladder_summary(read_reports(args.report),
                                    allow_software_renderer=args.allow_software_renderer)
        else:
            with args.report.open(encoding="utf-8") as source:
                result = summarize(json.load(source, object_pairs_hook=unique_object),
                                   allow_software_renderer=args.allow_software_renderer)
    except (ValueError, OSError, RecursionError, KeyError, TypeError) as error:
        print(f"Invalid timing report: {error}", file=sys.stderr)
        return 2
    print(json.dumps(result, indent=2, allow_nan=False))
    return int(bool(result["refused"] or result["regressions"]))


if __name__ == "__main__":
    sys.exit(main())
