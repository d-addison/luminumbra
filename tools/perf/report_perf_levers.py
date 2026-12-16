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


def summarize(report):
    pairs = paired_runs(report)
    result = {"schema": "luminumbra.perf_lever_deltas.v1", "rounds": len(pairs),
              "method": "off minus on, median and range of paired path means (ms/frame)",
              "levers": {}, "refused": {}, "regressions": {}}
    for lever, name in PASSES.items():
        try:
            for arms in pairs:
                prove(name, arms[""], arms[lever])
            entry = {"pass": name}
            regressions = []
            for clock in ("cpu_ms", "gpu_ms"):
                deltas = [mean_ms(arms[lever], name, clock) - mean_ms(arms[""], name, clock)
                          for arms in pairs]
                upper = max(deltas)
                entry[clock] = {"delta": median(deltas), "band": [min(deltas), upper]}
                if upper < 0:
                    regressions.append(clock)
            result["levers"][lever] = entry
            if regressions:
                result["regressions"][lever] = regressions
        except ValueError as error:
            result["refused"][lever] = str(error)
    return result


def unique_object(items):
    obj = dict(items)
    require(len(obj) == len(items), "duplicate JSON field")
    return obj


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    args = parser.parse_args(argv)
    try:
        with args.report.open(encoding="utf-8") as source:
            result = summarize(json.load(source, object_pairs_hook=unique_object))
    except (ValueError, OSError, RecursionError) as error:
        print(f"Invalid timing report: {error}", file=sys.stderr)
        return 2
    print(json.dumps(result, indent=2, allow_nan=False))
    return int(bool(result["refused"] or result["regressions"]))


if __name__ == "__main__":
    sys.exit(main())
