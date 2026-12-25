"""Turn samples, step boundaries and thread times into one report document."""

from __future__ import annotations

from collections import defaultdict
from typing import Any, Sequence

from . import stats
from .names import system_of
from .perfscript import Parsed, Sample, lost_fraction
from .steps import Assigner, Step, infer_steps, main_steps, period_of_steps

TOP = 25
FOLDED_LIMIT = 1500
# A step is slow when it costs more than this many typical steps AND is an outlier of the spread.
SLOW_FACTOR = 1.5
SLOW_SPREADS = 4.0
LOST_WARNING = 0.10


def ms(ns: float) -> float:
    return round(ns / 1e6, 3)


def _rank(table: dict[str, float], total: float, systems: dict[str, str], limit: int = TOP,
          extra: dict[str, dict[str, float]] | None = None) -> list[dict[str, Any]]:
    rows = []
    for name, weight in sorted(table.items(), key=lambda item: -item[1])[:limit]:
        row = {"name": name, "system": systems.get(name, ""), "ms": ms(weight),
               "pct": round(100.0 * weight / total, 2) if total else 0.0}
        for key, other in (extra or {}).items():
            row[key] = other.get(name, 0.0)
        rows.append(row)
    return rows


def _profile(samples: Sequence[Sample], dso_systems: dict, systems_cfg: dict) -> dict[str, Any]:
    """Self and inclusive time per function and system, plus folded stacks, for some samples."""
    self_ns: dict[str, float] = defaultdict(float)
    incl_ns: dict[str, float] = defaultdict(float)
    sys_self: dict[str, float] = defaultdict(float)
    sys_incl: dict[str, float] = defaultdict(float)
    folded: dict[str, float] = defaultdict(float)
    name_system: dict[str, str] = {}
    total = 0.0
    for sample in samples:
        weight = float(sample.period_ns)
        total += weight
        if not sample.stack:
            self_ns["[no stack]"] += weight
            incl_ns["[no stack]"] += weight
            sys_self["other"] += weight
            sys_incl["other"] += weight
            folded["[no stack]"] += weight
            continue
        seen_names: set[str] = set()
        seen_systems: set[str] = set()
        for position, (name, dso) in enumerate(sample.stack):
            system = name_system.get(name)
            if system is None:
                system = system_of(name, dso, systems_cfg)
                name_system[name] = system
            if position == 0:
                self_ns[name] += weight
                sys_self[system] += weight
            if name not in seen_names:
                seen_names.add(name)
                incl_ns[name] += weight
            if system not in seen_systems:
                seen_systems.add(system)
                sys_incl[system] += weight
        folded[";".join(name for name, _ in reversed(sample.stack))] += weight
    ordered = sorted(folded.items(), key=lambda item: -item[1])
    kept = ordered[:FOLDED_LIMIT]
    return {
        "total_ns": total, "samples": len(samples),
        "self": self_ns, "incl": incl_ns, "system_self": sys_self, "system_incl": sys_incl,
        "name_system": name_system,
        "folded": [[stack, int(weight)] for stack, weight in kept],
        "folded_dropped_ns": int(sum(weight for _, weight in ordered[FOLDED_LIMIT:])),
    }


def _public(profile: dict[str, Any], limit: int = TOP) -> dict[str, Any]:
    total = profile["total_ns"]
    systems = profile["name_system"]
    return {
        "cpu_ms": ms(total), "samples": profile["samples"],
        "functions_self": _rank(profile["self"], total, systems, limit),
        "functions_inclusive": _rank(profile["incl"], total, systems, limit),
        "systems_self": _rank(profile["system_self"], total, {}, limit),
        "systems_inclusive": _rank(profile["system_incl"], total, {}, limit),
    }


def _thread_table(parsed: Parsed, threads: Sequence[dict], wall_s: float) -> list[dict[str, Any]]:
    sampled: dict[int, float] = defaultdict(float)
    count: dict[int, int] = defaultdict(int)
    comm: dict[int, str] = {}
    for sample in parsed.samples:
        sampled[sample.tid] += sample.period_ns
        count[sample.tid] += 1
        comm[sample.tid] = sample.comm
    known = {entry["tid"]: entry for entry in threads}
    rows = []
    for tid in sorted(set(sampled) | set(known), key=lambda key: -max(
            known.get(key, {}).get("cpu_s", 0.0), sampled.get(key, 0.0) / 1e9)):
        info = known.get(tid, {})
        cpu_s = info.get("cpu_s")
        row = {"tid": tid, "name": info.get("name") or comm.get(tid, ""),
               "samples": count.get(tid, 0), "sampled_cpu_s": round(sampled.get(tid, 0.0) / 1e9, 3)}
        if cpu_s is not None and wall_s > 0:
            running = min(1.0, cpu_s / wall_s)
            row.update({"cpu_s": round(cpu_s, 3), "running_pct": round(100 * running, 1),
                        "waiting_pct": round(100 * (1 - running), 1)})
        rows.append(row)
    return rows


def _step_cost(step: Step, metric: str = "wall") -> float:
    if metric == "cpu" and step.cpu_ns:
        return float(step.cpu_ns)
    return float(step.wall_ns)


def step_metric(steps: Sequence[Step]) -> str:
    """CPU time of the step thread when every step has it: wall time also counts the moments the
    thread was not scheduled, which on a busy machine looks like a hitch and is not one."""
    return "cpu" if steps and all(step.cpu_ns for step in steps) else "wall"


def classify_steps(steps: Sequence[Step], metric: str | None = None
                   ) -> tuple[list[Step], list[Step], float]:
    """Split steps into typical and slow. Returns (typical, slow, threshold_ns)."""
    metric = metric or step_metric(steps)
    costs = [_step_cost(step, metric) for step in steps]
    if len(costs) < 4:
        return list(steps), [], 0.0
    centre = stats.median(costs)
    spread = stats.mad(costs)
    threshold = max(centre * SLOW_FACTOR, centre + SLOW_SPREADS * spread)
    slow = [step for step in steps if _step_cost(step, metric) > threshold]
    slow_ids = {id(step) for step in slow}
    typical = [step for step in steps if id(step) not in slow_ids]
    return typical, slow, threshold


TIER_RATIO = 4.0


def split_tiers(slow: Sequence[Step], metric: str) -> tuple[list[Step], list[Step]]:
    """Separate a hitch from ordinary jitter: if the slow steps' costs have a jump of 4x or more
    between two neighbours, the steps above the jump are the hitch and the others are `moderate`.

    A step that costs 600 ms every tenth tick and a step that costs 4 ms instead of 1.6 ms are
    different problems; counting them as one set hides the periodic one.
    """
    ordered = sorted(slow, key=lambda step: _step_cost(step, metric))
    best_ratio, cut = 1.0, 0
    for index in range(1, len(ordered)):
        low = _step_cost(ordered[index - 1], metric)
        high = _step_cost(ordered[index], metric)
        if low > 0 and high / low > best_ratio:
            best_ratio, cut = high / low, index
    if best_ratio < TIER_RATIO:
        return list(slow), []
    heavy = {id(step) for step in ordered[cut:]}
    return ([step for step in slow if id(step) in heavy], [step for step in slow if id(step) not in heavy])


def _step_block(steps: Sequence[Step], source: str) -> dict[str, Any]:
    walls = [step.wall_ns / 1e6 for step in steps]
    block: dict[str, Any] = {"source": source, "count": len(steps), "wall_ms": stats.distribution(walls)}
    with_cpu = [step for step in steps if step.cpu_ns]
    if len(with_cpu) == len(steps) and steps:
        cpus = [step.cpu_ns / 1e6 for step in steps]
        waits = [max(0.0, step.wall_ns - step.cpu_ns) / 1e6 for step in steps]
        block["cpu_ms"] = stats.distribution(cpus)
        block["waiting_ms"] = stats.distribution(waits)
        total_wall = sum(step.wall_ns for step in steps)
        block["waiting_pct_of_wall"] = round(100.0 * sum(waits) * 1e6 / total_wall, 1) if total_wall else 0.0
    return block


def analyze(parsed: Parsed, steps: Sequence[Step], threads: Sequence[dict], wall_s: float,
            systems_cfg: dict, pid: int | None = None) -> dict[str, Any]:
    """The report body. Percentages are of sampled CPU time, which is on-CPU time only."""
    samples = parsed.samples
    whole = _profile(samples, {}, systems_cfg)
    document: dict[str, Any] = {
        "samples": len(samples), "lost_samples": parsed.lost,
        "lost_fraction": round(lost_fraction(parsed), 4),
        "sampled_cpu_ms": ms(whole["total_ns"]),
        "overall": _public(whole),
        "threads": _thread_table(parsed, threads, wall_s),
        "warnings": [],
    }
    if lost_fraction(parsed) > LOST_WARNING:
        document["warnings"].append(
            f"{100 * lost_fraction(parsed):.0f}% of samples were lost by the kernel buffer; "
            "shares are of the samples that were kept")
    marker_steps = main_steps(steps, pid)
    source = "markers"
    if not marker_steps:
        marker_steps = infer_steps(samples)
        source = "inferred-from-sample-gaps" if marker_steps else "none"
    document["folded"] = {"all": whole["folded"], "dropped_ns": whole["folded_dropped_ns"]}
    if not marker_steps:
        document["steps"] = {"source": "none", "count": 0}
        return document
    block = _step_block(marker_steps, source)
    if source != "markers":
        document["warnings"].append(
            "no step markers: steps are busy runs inferred from gaps between samples; a step that "
            "overruns its slot has no gap and is merged with its neighbour")
    assigner = Assigner(marker_steps)
    per_step: dict[int, list[Sample]] = defaultdict(list)
    inside = 0
    step_thread = marker_steps[0].tid
    thread_samples = 0
    for sample in samples:
        if sample.tid != step_thread:
            continue
        thread_samples += 1
        step = assigner.find(sample)
        if step is not None:
            per_step[id(step)].append(sample)
            inside += 1
    block["samples_inside_steps_pct"] = round(100.0 * inside / thread_samples, 1) if thread_samples else 0.0
    if source == "markers" and thread_samples and inside < 0.5 * thread_samples:
        document["warnings"].append(
            "fewer than half of the step thread's samples fall inside a marker step: the sample "
            "clock is probably not the monotonic clock (record with -k CLOCK_MONOTONIC)")
    metric = step_metric(marker_steps)
    typical, slow, threshold = classify_steps(marker_steps, metric)
    slow, moderate = split_tiers(slow, metric)
    block["slow_metric"] = metric
    block["slow_threshold_ms"] = ms(threshold)
    # Steps that were slow on the clock only: the thread waited, or was not scheduled.
    if metric == "cpu":
        _, wall_slow, wall_threshold = classify_steps(marker_steps, "wall")
        slow_ids = {id(step) for step in slow} | {id(step) for step in moderate}
        block["waiting_only_slow_steps"] = sum(1 for step in wall_slow if id(step) not in slow_ids)
        block["wall_slow_threshold_ms"] = ms(wall_threshold)
    block["typical"] = _step_block(typical, source)
    block["slow"] = _step_block(slow, source)
    typical_samples = [s for step in typical for s in per_step.get(id(step), [])]
    slow_samples = [s for step in slow for s in per_step.get(id(step), [])]
    total_cost = sum(_step_cost(step, metric) for step in marker_steps)
    slow_cost = sum(_step_cost(step, metric) for step in slow)
    block["slow_share_of_step_time_pct"] = round(100.0 * slow_cost / total_cost, 1) if total_cost else 0.0
    if moderate:
        moderate_cost = sum(_step_cost(step, metric) for step in moderate)
        block["moderate_slow"] = {
            "count": len(moderate), "cost_ms_p50": ms(stats.median([_step_cost(s, metric) for s in moderate])),
            "cost_ms_max": ms(max(_step_cost(s, metric) for s in moderate)),
            "share_of_step_time_pct": round(100.0 * moderate_cost / total_cost, 1) if total_cost else 0.0,
            "pattern": period_of_steps(moderate) if source == "markers" else None}
    if slow:
        block["slow_pattern"] = period_of_steps(slow) if source == "markers" else \
            _time_pattern(slow)
    typical_profile = _profile(typical_samples, {}, systems_cfg)
    slow_profile = _profile(slow_samples, {}, systems_cfg)
    block["typical"]["profile"] = _public(typical_profile, 12)
    block["slow"]["profile"] = _public(slow_profile, 12)
    if slow_samples:
        per_slow = max(1, len(slow))
        per_typical = max(1, len(typical))
        compare_rows = []
        for name, weight in sorted(slow_profile["self"].items(), key=lambda item: -item[1])[:12]:
            compare_rows.append({
                "name": name, "system": slow_profile["name_system"].get(name, ""),
                "slow_ms_per_step": ms(weight / per_slow),
                "typical_ms_per_step": ms(typical_profile["self"].get(name, 0.0) / per_typical),
                "pct_of_slow_cpu": round(100.0 * weight / slow_profile["total_ns"], 2)
                if slow_profile["total_ns"] else 0.0})
        block["slow_vs_typical"] = compare_rows
        document["folded"]["slow"] = slow_profile["folded"]
    block["slowest"] = _slowest(marker_steps, per_step, systems_cfg)
    document["steps"] = block
    return document


def _time_pattern(slow: Sequence[Step]) -> dict | None:
    starts = sorted(step.start_ns for step in slow)
    gaps = [(b - a) / 1e6 for a, b in zip(starts, starts[1:])]
    if len(gaps) < 2:
        return None
    centre = stats.median(gaps)
    close = sum(1 for gap in gaps if centre > 0 and abs(gap - centre) <= 0.25 * centre)
    if close / len(gaps) < 0.7:
        return None
    return {"every_ms": round(centre, 1), "agreement": round(close / len(gaps), 3),
            "observed_gaps": len(gaps)}


def _slowest(steps: Sequence[Step], per_step: dict[int, list[Sample]], systems_cfg: dict,
             count: int = 5) -> list[dict[str, Any]]:
    rows = []
    metric = step_metric(steps)
    for step in sorted(steps, key=lambda item: _step_cost(item, metric), reverse=True)[:count]:
        mine = per_step.get(id(step), [])
        profile = _profile(mine, {}, systems_cfg)
        rows.append({"index": step.index, "wall_ms": ms(step.wall_ns),
                     "cpu_ms": ms(step.cpu_ns) if step.cpu_ns else None, "samples": len(mine),
                     "top": _rank(profile["self"], profile["total_ns"], profile["name_system"], 3)})
    return rows
